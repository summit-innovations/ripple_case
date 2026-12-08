"""
nrf_link.py: laptop <-> nRF5340 DK control link (Ripple text protocol).

The nRF runs the Ripple build of nRF Audio. With ripple-usb-cdc.conf/.overlay the control
link is a USB serial port on the nRF's own USB (J3, next to the audio, one cable); with
ripple-usb.conf/.overlay it's the DK's debugger port (J2, VCOM0, "JLink CDC UART Port").
Protocol: firmware/ripple-control-protocol.md. This file replaces the ESP32's nrf_link.c.

Port names: Linux / Raspberry Pi /dev/ttyACM0, /dev/ttyACM1, ... (stable names under
/dev/serial/by-id/); Windows COMx. Only USB serial ports are probed, never the Pi's own
UARTs (/dev/ttyAMA*, /dev/ttyS*). Linux needs the user in the "dialout" group.

    link = NrfLink(NrfLink.find_port())
    link.scan(10)              -> 0 (OK) or an error code
    link.connect(a, 0, partner=(b, 0))   -> connect both ears of a pair
    ev = link.take_event()     -> NrfEvent or None (DEV / SCANDONE / STATE / READY)

It can also be used on its own as a debug console:  python nrf_link.py --console
"""
import argparse
import queue
import sys
import threading
import time
from dataclasses import dataclass, field

import serial                                  # pip install pyserial
from serial.tools import list_ports

BAUD = 115200
REPLY_TIMEOUT_S = 0.3                          # same as the ESP32
LOST_AFTER_ERRORS = 3                          # consecutive read errors (~1.5 s) = port gone
SEGGER_VID = 0x1366                            # J-Link OB on the nRF5340 DK (J2)
NORDIC_VID = 0x1915                            # nRF5340's own USB (J3), ripple-usb-cdc build

# link_state numbers (same as the phone app's Status characteristic)
LS_IDLE, LS_SCANNING, LS_CONNECTING, LS_CONNECTED, LS_STREAMING, LS_ERROR = range(6)
LINK_STATES = {0: "idle", 1: "scanning", 2: "connecting", 3: "connected",
               4: "streaming", 5: "error"}

# result / error codes (shared with the phone app)
OK, UNKNOWN, BAD_ARGS, BUSY, TIMEOUT, NRF_ERROR, NOT_CONNECTED = range(7)
PAIRING_NEEDED = 8             # 7 is the phone link's "bad version"
ERRORS = {0: "OK", 1: "unknown command", 2: "bad arguments", 3: "busy",
          4: "timeout", 5: "nRF / Bluetooth error", 6: "not connected / link lost",
          8: "put the device in pairing mode"}

NO_ADDR = "00:00:00:00:00:00"


@dataclass
class NrfDevice:
    addr: str = NO_ADDR            # "C0:11:22:33:44:5F", most significant byte first
    addr_type: int = 0             # 0 public, 1 random
    rssi: int = 127                # 127 = unknown
    name: str = ""


@dataclass
class NrfEvent:
    kind: str                      # "READY" | "DEV" | "SCANDONE" | "STATE"
    link_state: int = LS_IDLE      # STATE only
    error: int = OK                # STATE only
    dev: NrfDevice = field(default_factory=NrfDevice)


def _open_serial(port: str, timeout: float) -> serial.Serial:
    """Open the port. On Linux it's opened exclusively, so a second copy of the app (or a
    --list-ports probe while the app runs) fails cleanly instead of stealing replies."""
    if sys.platform == "win32":                # Windows ports are always exclusive
        return serial.Serial(port, BAUD, timeout=timeout)
    return serial.Serial(port, BAUD, timeout=timeout, exclusive=True)


def addr_to_bytes_lsb(addr: str) -> bytes:
    """'C0:11:22:33:44:5F' -> 6 bytes least significant first (the app's byte order)."""
    return bytes(int(b, 16) for b in reversed(addr.split(":")))


def addr_from_bytes_lsb(b: bytes) -> str:
    return ":".join(f"{x:02X}" for x in reversed(b[:6]))


def parse_line(line: str):
    """Return an NrfEvent, ('REPLY', cmd, code), ('PONG',) or None."""
    parts = line.split(" ")
    kind = parts[0].upper()
    try:
        if kind == "READY":
            return NrfEvent("READY")
        if kind == "SCANDONE":
            return NrfEvent("SCANDONE")
        if kind == "DEV" and len(parts) >= 4:
            name = line.split(" ", 4)[4] if len(parts) >= 5 else ""
            return NrfEvent("DEV", dev=NrfDevice(parts[1].upper(), int(parts[2]),
                                                 int(parts[3]), name))
        if kind == "STATE" and len(parts) >= 6:
            name = line.split(" ", 6)[6] if len(parts) >= 7 else ""
            return NrfEvent("STATE", int(parts[1]), int(parts[2]),
                            NrfDevice(parts[3].upper(), int(parts[4]), int(parts[5]), name))
        if kind == "OK" and len(parts) >= 2:
            return ("REPLY", parts[1].upper(), OK)
        if kind == "ERR" and len(parts) >= 3:
            return ("REPLY", parts[1].upper(), int(parts[2]))
        if kind == "PONG":
            return ("PONG",)
    except ValueError:
        pass
    return None


class ConnectDiagnosis:
    """Watches one connection attempt and explains how far it got when it fails.

    With ripple-usb.overlay the nRF's UART logs go to unconnected pins, so the STATE
    sequence is the only clue over this link. This turns it into a likely cause.
    """

    def __init__(self):
        self.t0 = None
        self.acl_at = None

    def on_connect_sent(self):
        self.t0 = time.monotonic()
        self.acl_at = None

    def on_state(self, ev: NrfEvent):
        """Return a diagnosis string when an attempt ends, else None."""
        if self.t0 is None:
            return None
        t = time.monotonic() - self.t0
        if ev.link_state == LS_CONNECTED and self.acl_at is None:
            self.acl_at = t
            return None
        if ev.link_state == LS_STREAMING:
            self.t0 = None
            return f"streaming after {t:.1f} s (link up at {self.acl_at or 0:.1f} s)"
        if ev.link_state == LS_CONNECTING and ev.error == PAIRING_NEEDED:
            self.acl_at = None             # the retry starts from scratch
            return (f"at {t:.1f} s: the device lost its pairing with the nRF (keys out of "
                    "sync). PUT IT IN PAIRING MODE NOW; the nRF waits 30 s for it.")
        if ev.link_state != LS_ERROR:
            return None
        self.t0 = None
        acl = self.acl_at is not None
        if ev.error == PAIRING_NEEDED:
            return (f"FAILED at {t:.1f} s: the device lost its pairing with the nRF and "
                    "never showed up in pairing mode. Put it in pairing mode, scan again "
                    "and connect.")
        if not acl and ev.error == TIMEOUT:
            return (f"FAILED at {t:.1f} s: the Bluetooth link never came up. The device "
                    "isn't accepting connections: not in pairing mode, already connected "
                    "to a phone, or its random address changed since the scan (scan again "
                    "and connect right away).")
        if not acl:
            return (f"FAILED at {t:.1f} s before the link came up (error {ev.error}): "
                    "connection could not be created. Check the address type (0/1).")
        if ev.error == TIMEOUT:
            return (f"FAILED at {t:.1f} s: link up at {self.acl_at:.1f} s but not every ear "
                    "was streaming within 60 s. Pairing, service discovery or stream setup "
                    "stalled, or the second ear never connected (RTT log shows which).")
        if ev.error == NRF_ERROR:
            return (f"FAILED at {t:.1f} s: link up at {self.acl_at:.1f} s, then rejected: "
                    "pairing/security failed or no codec config the device accepts "
                    "(hearing aids want 16 or 24 kHz LC3).")
        return (f"FAILED at {t:.1f} s: link up at {self.acl_at:.1f} s, then the device "
                f"dropped it (error {ev.error}). Need the nRF's own logs (RTT) to see why.")


class NrfLink:
    def __init__(self, port: str, log_path: str = None, echo=None):
        """echo: optional function(direction, line) called for every line (debugging)."""
        self.port = port
        self.ser = _open_serial(port, timeout=0.05)
        self._events: "queue.Queue[NrfEvent]" = queue.Queue()
        self._replies: "queue.Queue[tuple]" = queue.Queue()
        self._cmd_lock = threading.Lock()
        self._log = open(log_path, "a", encoding="utf-8") if log_path else None
        self._echo = echo
        self.diag = ConnectDiagnosis()
        self.last_diagnosis = None
        self.lost = False                          # True once the port is gone for good
        self._stop = False
        self._thread = threading.Thread(target=self._reader, name="nrf-reader", daemon=True)
        self._thread.start()

    # ------------------------------------------------------------- discovery --
    @staticmethod
    def candidate_ports():
        """nRF's own USB serial (one-cable build) first, then the DK debugger, then any
        other USB serial port. Non-USB ports (the Pi's UARTs, Bluetooth COM ports on
        Windows) are never probed: writing PING to them can upset whatever is attached."""
        ports = sorted((p for p in list_ports.comports() if p.vid is not None),
                       key=lambda p: p.device)
        nordic = [p for p in ports if p.vid == NORDIC_VID]
        segger = [p for p in ports if p.vid == SEGGER_VID or "jlink" in
                  (p.description or "").lower().replace("-", "")]
        preferred = nordic + [p for p in segger if p not in nordic]
        return preferred or ports

    @staticmethod
    def probe(port: str, tries: int = 3) -> bool:
        """True if something on `port` answers PING with PONG."""
        try:
            with _open_serial(port, timeout=0.3) as s:
                s.reset_input_buffer()
                for _ in range(tries):
                    s.write(b"PING\n")
                    deadline = time.monotonic() + 0.4
                    buf = b""
                    while time.monotonic() < deadline:
                        buf += s.read(64)
                        if b"PONG" in buf:
                            return True
        except (serial.SerialException, OSError):
            pass
        return False

    @classmethod
    def find_port(cls, verbose=True):
        """Return the first port that answers PING, or None."""
        for p in cls.candidate_ports():
            ok = cls.probe(p.device)
            if verbose:
                print(f"  {p.device:14} {(p.description or '')[:45]:45} "
                      f"{p.vid or 0:04X}:{p.pid or 0:04X} {'<- Ripple nRF' if ok else ''}")
            if ok:
                return p.device
        return None

    # ----------------------------------------------------------------- I/O ---
    def close(self):
        self._stop = True
        self._thread.join(timeout=1)
        self.ser.close()
        if self._log:
            self._log.close()

    def _trace(self, direction, line):
        if self._log:
            self._log.write(f"{time.strftime('%H:%M:%S')}.{int(time.time() * 1000) % 1000:03d}"
                            f" {direction} {line}\n")
            self._log.flush()
        if self._echo:
            self._echo(direction, line)

    def send_raw(self, line: str):
        self._trace("->", line)
        try:
            self.ser.write((line + "\n").encode("ascii"))
        except (serial.SerialException, OSError) as e:
            self._trace("!!", f"serial write error: {e}")   # the reader notices a dead port

    def _reader(self):
        pending = b""
        errors = 0
        while not self._stop:
            try:
                pending += self.ser.read(256)
                errors = 0
            except (serial.SerialException, OSError) as e:
                self._trace("!!", f"serial error: {e}")
                errors += 1
                if errors >= LOST_AFTER_ERRORS:   # unplugged / USB reset: it won't come back
                    self.lost = True
                    return
                time.sleep(0.5)
                continue
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                line = raw.decode("ascii", "replace").strip()
                if not line:
                    continue
                self._trace("<-", line)
                msg = parse_line(line)
                if isinstance(msg, NrfEvent):
                    if msg.kind == "STATE":
                        d = self.diag.on_state(msg)
                        if d:
                            self.last_diagnosis = d
                            self._trace("##", d)
                    self._events.put(msg)
                elif isinstance(msg, tuple):
                    self._replies.put(msg)

    def take_event(self):
        try:
            return self._events.get_nowait()
        except queue.Empty:
            return None

    # ------------------------------------------------------------ commands ---
    def command(self, line: str) -> int:
        """Send a command and wait for its OK/ERR. Returns the code (0 = OK)."""
        name = line.split(" ")[0].upper()
        with self._cmd_lock:
            while not self._replies.empty():          # drop stale replies
                self._replies.get_nowait()
            self.send_raw(line)
            deadline = time.monotonic() + REPLY_TIMEOUT_S
            while (left := deadline - time.monotonic()) > 0:
                try:
                    reply = self._replies.get(timeout=left)
                except queue.Empty:
                    break
                if reply[0] == "REPLY" and reply[1] == name:
                    return reply[2]
            self._trace("!!", f"no reply to {name}")
            return NRF_ERROR

    def ping(self) -> bool:
        with self._cmd_lock:
            self.send_raw("PING")
            try:
                return self._replies.get(timeout=REPLY_TIMEOUT_S) == ("PONG",)
            except queue.Empty:
                return False

    def request_status(self):
        self.send_raw("STATUS")                    # answered with a STATE event

    def scan(self, seconds: int = 0) -> int:
        return self.command(f"SCAN {int(seconds)}")

    def scan_stop(self) -> int:
        return self.command("SCANSTOP")

    def connect(self, addr: str, addr_type: int, partner=None) -> int:
        """partner: (addr, addr_type) of the other ear of a pair, or None."""
        self.diag.on_connect_sent()
        line = f"CONNECT {addr} {int(addr_type)}"
        if partner is not None:
            line += f" {partner[0]} {int(partner[1])}"
        return self.command(line)

    def disconnect(self) -> int:
        return self.command("DISCONNECT")


# ---------------------------------------------------------------- debug console --
def console(port: str, log_path: str = None):
    """Type protocol commands, see every line with a timestamp and a decoded meaning."""
    t0 = time.monotonic()

    def echo(direction, line):
        msg = parse_line(line) if direction == "<-" else None
        note = ""
        if isinstance(msg, NrfEvent) and msg.kind == "STATE":
            note = f"   [{LINK_STATES.get(msg.link_state)}"
            note += f", {ERRORS.get(msg.error)}]" if msg.error else "]"
        elif isinstance(msg, tuple) and msg[0] == "REPLY" and msg[2]:
            note = f"   [{ERRORS.get(msg[2])}]"
        print(f"\r{time.monotonic() - t0:8.2f}  {direction} {line}{note}")

    link = NrfLink(port, log_path, echo=echo)
    print(f"nRF console on {port}. Commands: PING, STATUS, SCAN <s>, SCANSTOP, "
          "CONNECT <addr> <0|1> [<addr2> <0|1>], DISCONNECT. Empty line or Ctrl+C quits.\n")
    link.request_status()
    try:
        while True:
            line = input().strip()
            if not line:
                break
            if line.upper().startswith("CONNECT"):
                link.diag.on_connect_sent()
            link.send_raw(line)
    except (KeyboardInterrupt, EOFError):
        pass
    finally:
        link.close()


def list_serial_ports():
    print("USB serial ports (probing each with PING):")
    port = NrfLink.find_port(verbose=True)
    if not port:
        print("\nNo port answered PING. Is the DK running the Ripple firmware? One-cable build "
              "(ripple-usb-cdc): plug in J3. Two-cable build (ripple-usb): plug in the "
              "debugger port.")
        if sys.platform != "win32":
            print("Linux: if a port is listed but can't be opened, add yourself to the "
                  "'dialout' group (sudo usermod -aG dialout $USER, then log out and in). "
                  "If ModemManager is installed it may be holding the port; see README.")
    return port


if __name__ == "__main__":
    p = argparse.ArgumentParser(description="Ripple nRF5340 control link tools")
    p.add_argument("--port", help="serial port (default: auto-detect with PING)")
    p.add_argument("--console", action="store_true", help="interactive debug console")
    p.add_argument("--log", help="append all UART traffic to this file")
    a = p.parse_args()
    found = a.port or list_serial_ports()
    if a.console and found:
        console(found, a.log)
    sys.exit(0 if found else 1)