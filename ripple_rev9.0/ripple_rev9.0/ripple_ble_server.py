"""
ripple_ble_server.py: the laptop's side of the phone link.

Serves the same "Ripple Control" GATT service as the ESP32 (esp32-controller/src/ripple_ble.c,
spec in app/ripple-app-CLAUDE.md), so the phone app works unchanged. Uses `bless`
(pip install bless), which drives BlueZ over D-Bus on Linux / Raspberry Pi OS and the
WinRT GattServiceProvider on Windows.

Linux (BlueZ) notes:
  * bluetoothd must be running and the adapter powered (`bluetoothctl show`). The
    built-in Bluetooth of every Raspberry Pi with Bluetooth supports the peripheral role.
  * bless renames the adapter to "Ripple" (its Alias), so the phone sees that name.
  * The phone counts as connected while BlueZ reports a connected device AND it has
    notifications on at least one of our characteristics; ready when it has Status,
    Devices and Result. Checking "connected" too means a phone that vanishes without
    unsubscribing (out of range, Bluetooth off) is noticed.

Windows notes:
  * The adapter must support the BLE peripheral role (ble_peripheral_test.py checks).
  * Windows has no "phone connected" event for a GATT server. A phone counts as connected
    when it has subscribed to at least one of our characteristics, and as ready when it
    has subscribed to Status, Devices and Result (the app subscribes to all three).
  * The advertised name is the PC's Bluetooth name, not "Ripple". The app finds the case
    by service UUID, so that's fine.
"""
import asyncio
import importlib
import queue
import sys
import threading
import time
from dataclasses import dataclass

from bless import BlessServer, GATTAttributePermissions, GATTCharacteristicProperties

VERSION = 0x01
NAME_MAX = 20
BLUEZ_POLL_S = 0.5             # how often to ask BlueZ whether the phone is still connected


def _uuid(x):
    return f"35d5000{x}-4882-4464-bc0e-3bc4654aacb1"


SERVICE_UUID = _uuid(1)
STATUS_UUID = _uuid(2)
DEVICES_UUID = _uuid(3)
COMMAND_UUID = _uuid(4)
RESULT_UUID = _uuid(5)
NOTIFY_CHARS = {"status": STATUS_UUID, "devices": DEVICES_UUID, "result": RESULT_UUID}

# Command opcodes
OP_START_SCAN, OP_STOP_SCAN, OP_CONNECT, OP_DISCONNECT, OP_GET_STATUS = 1, 2, 3, 4, 5
OP_NAMES = {1: "START_SCAN", 2: "STOP_SCAN", 3: "CONNECT", 4: "DISCONNECT", 5: "GET_STATUS"}
# Result codes (0-6 same as the nRF's) + 7
RES_OK, RES_UNKNOWN_OPCODE, RES_BAD_ARGS, RES_BUSY = 0, 1, 2, 3
RES_TIMEOUT, RES_NRF_ERROR, RES_NOT_CONNECTED, RES_BAD_VERSION = 4, 5, 6, 7
RES_PAIRING_NEEDED = 8         # Status.error only: device must be put in pairing mode


@dataclass
class Status:
    link_state: int = 0
    addr: bytes = bytes(6)         # LSB first, as on the air
    addr_type: int = 0
    rssi: int = 127
    error: int = 0
    name: str = ""


@dataclass
class Device:
    addr: bytes                    # LSB first
    addr_type: int
    rssi: int
    name: str


@dataclass
class Command:
    seq: int
    opcode: int
    parse_result: int = RES_OK
    duration_sec: int = 0          # START_SCAN
    addr: bytes = bytes(6)         # CONNECT, LSB first
    addr_type: int = 0


# ------------------------------------------------------------------- encoding --
def _name_bytes(name: str) -> bytes:
    b = name.encode("utf-8")[:NAME_MAX]
    return b.decode("utf-8", "ignore").encode("utf-8")   # don't cut a character in half


def encode_status(s: Status) -> bytes:
    n = _name_bytes(s.name)
    return (bytes([VERSION, s.link_state]) + bytes(s.addr[:6]) +
            bytes([s.addr_type, s.rssi & 0xFF, s.error, len(n)]) + n)


def encode_device(d: Device = None, scan_done: bool = False) -> bytes:
    if d is None:
        return bytes([VERSION, 1 if scan_done else 0]) + bytes(6) + bytes([0, 127, 0])
    n = _name_bytes(d.name)
    return (bytes([VERSION, 1 if scan_done else 0]) + bytes(d.addr[:6]) +
            bytes([d.addr_type, d.rssi & 0xFF, len(n)]) + n)


def encode_result(seq: int, opcode: int, code: int) -> bytes:
    return bytes([VERSION, seq & 0xFF, opcode & 0xFF, code & 0xFF])


def decode_command(raw: bytes):
    """Same checks as ripple_ble_take_command() on the ESP32. None if too short."""
    if len(raw) < 3 or len(raw) > 32:
        return None
    cmd = Command(seq=raw[1], opcode=raw[2])
    if raw[0] != VERSION:
        cmd.parse_result = RES_BAD_VERSION
    elif cmd.opcode == OP_START_SCAN:
        cmd.duration_sec = raw[3] if len(raw) >= 4 else 0
    elif cmd.opcode == OP_CONNECT:
        if len(raw) < 10 or raw[9] > 1:
            cmd.parse_result = RES_BAD_ARGS
        else:
            cmd.addr, cmd.addr_type = bytes(raw[3:9]), raw[9]
    elif cmd.opcode not in (OP_STOP_SCAN, OP_DISCONNECT, OP_GET_STATUS):
        cmd.parse_result = RES_UNKNOWN_OPCODE
    return cmd


# ---------------------------------------------------------------------- server --
class RippleBleServer:
    def __init__(self, name: str = "Ripple", on_log=print):
        self.name = name
        self.log = on_log
        self.server = None
        self._cmds: "queue.Queue[Command]" = queue.Queue()
        self._status = encode_status(Status())
        self._fallback_connected = False          # other backends
        self._bluez_checked_at = -1e9             # BlueZ "is a device connected" cache
        self._bluez_connected_cache = None
        self._bluez_warned = False

    async def start(self, timeout: float = 10.0):
        """Create the service and start advertising. Raises RuntimeError on failure."""
        loop = asyncio.get_running_loop()
        self.server = BlessServer(name=self.name, loop=loop)
        self.server.read_request_func = self._on_read
        self.server.write_request_func = self._on_write

        await self.server.add_new_service(SERVICE_UUID)
        P, A = GATTCharacteristicProperties, GATTAttributePermissions
        await self.server.add_new_characteristic(
            SERVICE_UUID, STATUS_UUID, P.read | P.notify, bytearray(self._status), A.readable)
        await self.server.add_new_characteristic(
            SERVICE_UUID, DEVICES_UUID, P.notify, None, A.readable)
        await self.server.add_new_characteristic(
            SERVICE_UUID, COMMAND_UUID, P.write, None, A.writeable)
        await self.server.add_new_characteristic(
            SERVICE_UUID, RESULT_UUID, P.notify, None, A.readable)

        if sys.platform == "win32":
            # bless's WinRT start() blocks until Windows reports "advertising" and never
            # returns if the adapter can't be a peripheral. Run it on a side thread with
            # a timeout instead of hanging.
            done, err = threading.Event(), []

            def run():
                try:
                    asyncio.run(self.server.start())
                except Exception as e:             # noqa: BLE001
                    err.append(e)
                finally:
                    done.set()

            threading.Thread(target=run, name="bless-start", daemon=True).start()
            if not await asyncio.to_thread(done.wait, timeout):
                raise RuntimeError("Windows never started advertising. The Bluetooth adapter "
                                   "probably doesn't support the peripheral role.")
            if err:
                raise RuntimeError(f"Advertising failed: {err[0]}")
        else:
            try:
                await asyncio.wait_for(self.server.start(), timeout)
            except asyncio.TimeoutError:
                raise RuntimeError("BlueZ did not start advertising within "
                                   f"{timeout:.0f} s.") from None
            except Exception as e:                 # noqa: BLE001  (D-Bus / BlueZ errors)
                raise RuntimeError(
                    f"{e}. Is bluetoothd running and the adapter on? Try: "
                    "sudo systemctl start bluetooth; sudo rfkill unblock bluetooth; "
                    "bluetoothctl power on") from e
        self.log(f"BLE: advertising Ripple Control service {SERVICE_UUID}")

    async def stop(self):
        if self.server is not None:
            try:
                await self.server.stop()
            except Exception:                      # noqa: BLE001
                pass

    # ----------------------------------------------------------- callbacks --
    # Both run on a Bluetooth thread, not the asyncio loop: keep them short.
    def _on_read(self, characteristic, **kwargs):
        if str(characteristic.uuid).lower() == STATUS_UUID:
            return bytearray(self._status)
        return characteristic.value

    def _on_write(self, characteristic, value, **kwargs):
        if str(characteristic.uuid).lower() != COMMAND_UUID:
            return
        cmd = decode_command(bytes(value))
        if cmd is not None:
            self._cmds.put(cmd)

    # ---------------------------------------------------- phone connection --
    async def subscriptions(self) -> set:
        """Names of the characteristics the phone has notifications on.

        WinRT: read each characteristic's SubscribedClients directly (bless only remembers
        the last one that changed). BlueZ: bless's list of subscribed characteristics,
        but only while BlueZ says a device is connected. Other backends: is_connected().
        """
        if self.server is None:
            return set()
        if sys.platform == "win32":
            subs = set()
            for name, uuid in NOTIFY_CHARS.items():
                ch = self.server.get_characteristic(uuid)
                clients = getattr(getattr(ch, "obj", None), "subscribed_clients", None)
                if clients is not None and len(list(clients)) > 0:
                    subs.add(name)
            return subs
        bluez_subs = getattr(getattr(self.server, "app", None), "subscribed_characteristics", None)
        if bluez_subs is not None:
            if not bluez_subs:
                return set()
            connected, fresh = await self._bluez_connected()
            if connected is False:
                if fresh:
                    # The phone left without StopNotify (link loss). Forget its stale
                    # subscriptions so they don't count again when it comes back.
                    bluez_subs.clear()
                return set()
            uuids = {str(u).lower() for u in bluez_subs}
            return {name for name, uuid in NOTIFY_CHARS.items() if uuid in uuids}
        try:
            self._fallback_connected = await self.server.is_connected()
        except Exception:                          # noqa: BLE001
            pass
        return set(NOTIFY_CHARS) if self._fallback_connected else set()

    async def _bluez_connected(self):
        """(connected, fresh): is any device connected to our adapter, per BlueZ?

        Asks bluetoothd (ObjectManager.GetManagedObjects) at most every
        BLUEZ_POLL_S; in between the last answer is reused (fresh=False).
        connected is None if BlueZ couldn't be asked (then trust the subscriptions).
        """
        now = time.monotonic()
        if now - self._bluez_checked_at < BLUEZ_POLL_S:
            return self._bluez_connected_cache, False
        self._bluez_checked_at = now
        bus = getattr(self.server, "bus", None)
        adapter_path = getattr(getattr(self.server, "adapter", None), "path", "")
        result = None
        if bus is not None:
            try:
                # Use the D-Bus library bless itself uses (dbus_next or dbus_fast)
                dbus = importlib.import_module(type(bus).__module__.split(".")[0])
                reply = await bus.call(dbus.Message(
                    destination="org.bluez", path="/", member="GetManagedObjects",
                    interface="org.freedesktop.DBus.ObjectManager"))
                if reply.message_type == dbus.MessageType.METHOD_RETURN:
                    result = False
                    for path, ifaces in reply.body[0].items():
                        dev = ifaces.get("org.bluez.Device1")
                        if (dev is not None and path.startswith(adapter_path + "/")
                                and "Connected" in dev and dev["Connected"].value):
                            result = True
                            break
            except Exception as e:                 # noqa: BLE001
                if not self._bluez_warned:
                    self._bluez_warned = True
                    self.log(f"BLE: can't ask BlueZ for connected devices ({e}); "
                             "using subscriptions only")
        self._bluez_connected_cache = result
        return result, True

    def take_command(self):
        try:
            return self._cmds.get_nowait()
        except queue.Empty:
            return None

    def clear_commands(self):
        while self.take_command() is not None:
            pass

    # ------------------------------------------------------------- notify --
    def _notify(self, uuid: str, data: bytes):
        ch = self.server.get_characteristic(uuid) if self.server else None
        if ch is None:
            return
        ch.value = bytearray(data)
        try:
            self.server.update_value(SERVICE_UUID, uuid)
        except Exception as e:                     # noqa: BLE001
            self.log(f"BLE: notify failed: {e}")

    def set_status(self, s: Status):
        self._status = encode_status(s)
        self._notify(STATUS_UUID, self._status)

    def send_device(self, d: Device = None, scan_done: bool = False):
        self._notify(DEVICES_UUID, encode_device(d, scan_done))

    def send_result(self, seq: int, opcode: int, code: int):
        self._notify(RESULT_UUID, encode_result(seq, opcode, code))