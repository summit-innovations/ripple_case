"""
ble_peripheral_test.py: can this computer (Raspberry Pi or laptop) act as the Ripple Case?

    python ripple_app.py --test-ble        (or: python ble_peripheral_test.py)

1. Checks the Bluetooth adapter: present and powered (Linux, via bluetoothctl), or
   supports the BLE peripheral role (Windows).
2. Advertises the real Ripple Control service (same code as ripple_app.py).
3. Acts as a FAKE Ripple Case, with no nRF or audio needed: START_SCAN reports two
   made-up hearing devices, CONNECT to the left aid goes connecting -> connected -> streaming;
   CONNECT to the right aid acts out "keys out of sync" (Status error 8: waiting for
   pairing mode, then giving up after 10 s), to test the phone app's message;
   DISCONNECT goes back to idle.
4. Prints every subscription change and command, so you can confirm Windows notices
   when the phone connects AND when it disconnects (close the app / turn off its
   Bluetooth: the subscriptions should drop to none within a few seconds).

Use the Ripple app, or nRF Connect (filter by service 35d50001-...) to poke at it.
"""
import asyncio
import subprocess
import sys
import time

import ripple_ble_server as rbs

FAKE_DEVICES = [
    rbs.Device(bytes.fromhex("5F44332211C0"), 1, -58, "Fake Left Aid"),
    rbs.Device(bytes.fromhex("6044332211C0"), 1, -63, "Fake Right Aid"),
]


def log(msg):
    print(f"{time.strftime('%H:%M:%S')}  {msg}", flush=True)


def check_adapter_linux() -> bool:
    """BlueZ: is there an adapter, and is it powered? Uses bluetoothctl."""
    try:
        out = subprocess.run(["bluetoothctl", "show"], capture_output=True, text=True,
                             timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired) as e:
        log(f"Could not run bluetoothctl ({e}); trying anyway. (sudo apt install bluez)")
        return True
    if "Controller" not in out:
        log("No Bluetooth adapter found. Is bluetoothd running? "
            "(sudo systemctl enable --now bluetooth)")
        return False
    first = out.splitlines()[0]
    powered = "Powered: yes" in out
    log(f"Adapter {first.split()[1] if len(first.split()) > 1 else '?'}: "
        f"powered {'yes' if powered else 'NO'}")
    if not powered:
        log("Turn it on: sudo rfkill unblock bluetooth; bluetoothctl power on")
        return False
    return True


async def check_adapter() -> bool:
    if sys.platform.startswith("linux"):
        return check_adapter_linux()
    if sys.platform != "win32":
        log(f"Adapter check skipped on {sys.platform}")
        return True
    try:
        if sys.version_info >= (3, 12):
            from winrt.windows.devices.bluetooth import BluetoothAdapter
        else:
            from bleak_winrt.windows.devices.bluetooth import BluetoothAdapter
        a = await BluetoothAdapter.get_default_async()
    except Exception as e:                       # noqa: BLE001
        log(f"Could not query the Bluetooth adapter: {e}")
        return True                              # try anyway
    if a is None:
        log("No Bluetooth adapter found (is Bluetooth turned on?)")
        return False
    addr = ":".join(f"{(a.bluetooth_address >> (8 * i)) & 0xFF:02X}" for i in reversed(range(6)))
    log(f"Adapter {addr}: LE {a.is_low_energy_supported}, "
        f"peripheral role {a.is_peripheral_role_supported}")
    if not a.is_peripheral_role_supported:
        log("This adapter can't be a BLE peripheral. A USB Bluetooth dongle that supports "
            "it (most recent Intel/Realtek chips do) is the usual fix.")
        return False
    return True


async def fake_case(ble: rbs.RippleBleServer):
    status = rbs.Status()
    last_subs = None
    plan = []                                    # (time, Status) scripted state changes

    while True:
        subs = await ble.subscriptions()
        if subs != last_subs:
            log(f"Phone subscriptions: {sorted(subs) or 'none'}"
                + ("   <- phone ready" if rbs.NOTIFY_CHARS.keys() <= subs else ""))
            last_subs = subs

        cmd = ble.take_command()
        if cmd is not None:
            name = rbs.OP_NAMES.get(cmd.opcode, f"0x{cmd.opcode:02X}")
            log(f"Command seq {cmd.seq}: {name}"
                + (f" {cmd.addr[::-1].hex(':').upper()} type {cmd.addr_type}"
                   if cmd.opcode == rbs.OP_CONNECT else ""))
            code = cmd.parse_result
            now = time.monotonic()
            if code:
                pass
            elif cmd.opcode == rbs.OP_START_SCAN:
                status = rbs.Status(1)
                plan = [(now + 1.0, "dev0"), (now + 2.0, "dev1"),
                        (now + (cmd.duration_sec or 10), "done")]
            elif cmd.opcode == rbs.OP_STOP_SCAN:
                plan = [(now, "done")]
            elif cmd.opcode == rbs.OP_CONNECT:
                d = next((d for d in FAKE_DEVICES if d.addr == cmd.addr), None)
                nm = d.name if d else ""
                st = lambda ls, err=0: rbs.Status(ls, cmd.addr, cmd.addr_type, -60, err, nm)
                status = st(2)
                if d is FAKE_DEVICES[1]:
                    # Keys out of sync: link up, dropped, nRF waits for pairing mode
                    # (STATE 2 + error 8), then gives up (STATE 5 + error 8).
                    plan = [(now + 1.5, st(3)),
                            (now + 4.0, st(2, rbs.RES_PAIRING_NEEDED)),
                            (now + 14.0, st(5, rbs.RES_PAIRING_NEEDED)),
                            (now + 14.5, rbs.Status(0))]
                else:
                    plan = [(now + 1.5, st(3)), (now + 3.0, st(4))]
            elif cmd.opcode == rbs.OP_DISCONNECT:
                if status.link_state in (2, 3, 4):
                    status, plan = rbs.Status(0), []
                else:
                    code = rbs.RES_NOT_CONNECTED
            ble.send_result(cmd.seq, cmd.opcode, code)
            log(f"  -> result {code}")
            ble.set_status(status)

        now = time.monotonic()
        while plan and plan[0][0] <= now:
            _, step = plan.pop(0)
            if step == "dev0" or step == "dev1":
                d = FAKE_DEVICES[int(step[-1])]
                ble.send_device(d)
                log(f"  Devices: {d.name}")
            elif step == "done":
                plan = [p for p in plan if p[1] != "done"]
                ble.send_device(None, scan_done=True)
                status = rbs.Status(0)
                ble.set_status(status)
                log("  Devices: scan done")
            else:
                status = step
                ble.set_status(status)
                log(f"  Status: link_state {status.link_state}, error {status.error}")
        await asyncio.sleep(0.05)


async def main():
    if not await check_adapter():
        return
    ble = rbs.RippleBleServer(on_log=log)
    try:
        await ble.start()
    except RuntimeError as e:
        log(f"FAILED: {e}")
        return
    log("OK: advertising. Open the Ripple app (or nRF Connect) and connect. Ctrl+C quits.")
    try:
        await fake_case(ble)
    finally:
        await ble.stop()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\nStopped.")