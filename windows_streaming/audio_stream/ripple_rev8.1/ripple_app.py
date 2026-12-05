"""
ripple_app.py: laptop "master controller" for the Ripple demo.

Takes over the ESP32's job (esp32-controller/src/app.c) on the laptop:

    Phone app ──BLE GATT──▶ laptop (this) ──USB serial (VCOM0)──▶ nRF5340 DK ──LE Audio──▶ aid
                            laptop: UMA-8 ─▶ beamformer ─▶ nRF USB audio (J3)

    python ripple_app.py                     # run (auto-detects the nRF's COM port)
    python ripple_app.py --list-ports        # which COM port is the nRF?
    python ripple_app.py --nrf-console       # type SCAN/CONNECT by hand (debugging)
    python ripple_app.py --test-ble          # can this laptop be a BLE peripheral?
    python ripple_app.py --list              # audio devices

States (Mealy actions happen on the arrows, Moore actions in the second match):

    INIT ─▶ ADVERTISE ─▶ PHONE_CONNECTING ─▶ POLL_DEVICES ─▶ DEVICE_CONNECTING ─▶ STREAM
              ▲  phone lost from any later state: stop audio, disconnect aid  │
              └───────────────────────────────────────────────────────────────┘
"""
import argparse
import asyncio
import sys
import time
from collections import deque
from enum import Enum

import nrf_link as nl
import ripple_ble_server as rbs
from beam_stream import BeamStream, BeamStreamError

TICK_S = 0.02                    # state machine period (the ESP32 used 20 ms too)
CONNECT_TIMEOUT_S = 35.0         # nRF gives up at 30 s; this is the backstop
PHONE_READY_WARN_S = 10.0        # warn if the phone subscribes only partly
PHONE_LOST_DEBOUNCE_S = 1.5      # ignore brief subscription gaps (app re-subscribing)
REQUIRED_SUBS = {"status", "devices", "result"}
DEVICE_FIFO_LEN = 16


class AppStates(Enum):
    INIT = 0
    ADVERTISE = 1
    PHONE_CONNECTING = 2
    POLL_DEVICES = 3
    DEVICE_CONNECTING = 4
    STREAM = 5


def log(msg):
    print(f"{time.strftime('%H:%M:%S')}  {msg}", flush=True)


class RippleApp:
    def __init__(self, ble, nrf, beam, verbose=False):
        self.ble = ble                    # RippleBleServer
        self.nrf = nrf                    # NrfLink
        self.beam = beam                  # BeamStream
        self.verbose = verbose
        self.state = AppStates.INIT
        self.status = rbs.Status()        # mirror of the nRF's STATE, as the phone sees it
        self.devices = deque(maxlen=DEVICE_FIFO_LEN)   # DEV lines waiting for the phone
        self.scan_done_pending = False
        self.pending_cmd = None           # command that arrived before POLL_DEVICES
        self.connect_deadline = 0.0
        self.saw_connecting = False       # nRF confirmed this attempt (STATE 2 or 3)
        self.phone_seen_at = 0.0
        self.phone_last_subscribed = 0.0
        self.warned_partial = False
        self.next_health_print = 0.0

    # ================================================================ inputs ==
    async def read_inputs(self):
        """Everything that happened since the last tick (like inputs_read() on the ESP32)."""
        now = time.monotonic()
        subs = await self.ble.subscriptions()
        cmd = self.pending_cmd or self.ble.take_command()
        self.pending_cmd = None
        if subs or cmd is not None:       # a write also proves the phone is there
            self.phone_last_subscribed = now
        nrf_changed = False

        while (ev := self.nrf.take_event()) is not None:
            if ev.kind == "READY":
                log("nRF: rebooted (READY)")
                self.status = rbs.Status()
                self.ble.set_status(self.status)
                nrf_changed = True
            elif ev.kind == "STATE":
                self.status = rbs.Status(ev.link_state, nl.addr_to_bytes_lsb(ev.dev.addr),
                                         ev.dev.addr_type, ev.dev.rssi, ev.error, ev.dev.name)
                self.ble.set_status(self.status)      # phone always sees the nRF's real state
                nrf_changed = True
                msg = f"nRF: {nl.LINK_STATES.get(ev.link_state, ev.link_state)}"
                if ev.dev.addr != nl.NO_ADDR:
                    msg += f"  {ev.dev.addr} {ev.dev.name}"
                if ev.error:
                    msg += f"  ({nl.ERRORS.get(ev.error, ev.error)})"
                log(msg)
            elif ev.kind == "DEV":
                self.devices.append(rbs.Device(nl.addr_to_bytes_lsb(ev.dev.addr),
                                               ev.dev.addr_type, ev.dev.rssi, ev.dev.name))
            elif ev.kind == "SCANDONE":
                self.scan_done_pending = True

        phone_lost = now - self.phone_last_subscribed > PHONE_LOST_DEBOUNCE_S
        return subs, cmd, nrf_changed, phone_lost

    # =============================================================== helpers ==
    def reply(self, cmd, code):
        self.ble.send_result(cmd.seq, cmd.opcode, code)
        if code:
            log(f"Phone: {rbs.OP_NAMES.get(cmd.opcode, cmd.opcode)} -> "
                f"{nl.ERRORS.get(code, code)}")

    def command_common(self, cmd) -> bool:
        """Commands that behave the same in every state. True if handled."""
        if cmd.parse_result != rbs.RES_OK:
            self.reply(cmd, cmd.parse_result)
            return True
        if cmd.opcode == rbs.OP_GET_STATUS:
            self.reply(cmd, rbs.RES_OK)
            self.ble.set_status(self.status)
            self.nrf.request_status()
            return True
        return False

    def set_status_local(self, link_state, error=0, addr=None, addr_type=None, name=None):
        """Change the Status the phone sees before the nRF confirms (Mealy actions)."""
        s = self.status
        self.status = rbs.Status(link_state,
                                 s.addr if addr is None else addr,
                                 s.addr_type if addr_type is None else addr_type,
                                 s.rssi, error, s.name if name is None else name)
        self.ble.set_status(self.status)

    def clear_devices(self):
        self.devices.clear()
        self.scan_done_pending = False

    def stop_stream(self):
        """nRF first (ends LE Audio), then the laptop audio. Same order as the ESP32."""
        code = self.nrf.disconnect()
        self.beam.stop()
        self.set_status_local(nl.LS_IDLE)          # the nRF's STATE line confirms it
        return code

    def drop_unwanted_link(self):
        """No phone, no stream: undo a link the nRF made on its own (bonded reconnect)."""
        if self.status.link_state in (nl.LS_CONNECTING, nl.LS_CONNECTED, nl.LS_STREAMING):
            log("nRF connected to a device with no phone attached; disconnecting it")
            self.nrf.disconnect()
            self.set_status_local(nl.LS_IDLE)

    def go_advertise(self, why):
        """Mealy action for every arrow back to ADVERTISE."""
        log(f"Phone disconnected ({why}); back to advertising")
        self.nrf.scan_stop()
        self.clear_devices()
        self.ble.clear_commands()
        self.state = AppStates.ADVERTISE

    def connect_failed(self, why):
        log(f"Hearing device connection failed: {why}")
        if self.nrf.last_diagnosis:
            log(f"  diagnosis: {self.nrf.last_diagnosis}")
            self.nrf.last_diagnosis = None
        self.state = AppStates.POLL_DEVICES

    # ========================================================= state machine ==
    async def tick(self):
        subs, cmd, nrf_changed, phone_lost = await self.read_inputs()
        now = time.monotonic()
        ls = self.status.link_state

        if cmd is not None and self.state in (AppStates.POLL_DEVICES, AppStates.DEVICE_CONNECTING,
                                              AppStates.STREAM) and self.command_common(cmd):
            cmd = None

        # ---------------------------------------------------------- Transitions --
        match self.state:
            case AppStates.INIT:
                # Mealy: ask the nRF what it's doing (ADVERTISE drops any link it made)
                self.nrf.request_status()
                self.state = AppStates.ADVERTISE
                log("Waiting for the phone app")

            case AppStates.ADVERTISE:
                if subs or cmd is not None:
                    # Mealy: a phone has started subscribing; give it time to finish
                    self.state = AppStates.PHONE_CONNECTING
                    self.phone_seen_at = now
                    self.warned_partial = False
                    self.pending_cmd = cmd
                    self.phone_last_subscribed = now
                    log("Phone connecting...")
                elif nrf_changed:
                    self.drop_unwanted_link()

            case AppStates.PHONE_CONNECTING:
                if phone_lost:
                    self.go_advertise("gave up before subscribing")
                elif REQUIRED_SUBS <= subs or cmd is not None:
                    # Mealy: phone is ready. Push the current Status and refresh it.
                    self.state = AppStates.POLL_DEVICES
                    self.pending_cmd = cmd
                    self.clear_devices()
                    self.ble.set_status(self.status)
                    self.nrf.request_status()
                    log("Phone connected")
                else:
                    if nrf_changed:
                        self.drop_unwanted_link()
                    if not self.warned_partial and now - self.phone_seen_at > PHONE_READY_WARN_S:
                        self.warned_partial = True
                        log(f"Phone subscribed to {sorted(subs)} only; waiting for "
                            f"{sorted(REQUIRED_SUBS - subs)} (or any command)")

            case AppStates.POLL_DEVICES:
                if phone_lost:
                    self.go_advertise("BLE link lost")
                elif cmd is not None and cmd.opcode == rbs.OP_START_SCAN:
                    self.clear_devices()
                    self.reply(cmd, self.nrf.scan(cmd.duration_sec))
                elif cmd is not None and cmd.opcode == rbs.OP_STOP_SCAN:
                    self.reply(cmd, self.nrf.scan_stop())
                elif cmd is not None and cmd.opcode == rbs.OP_CONNECT:
                    # Hearing device selected: nRF stops polling and connects
                    addr = nl.addr_from_bytes_lsb(cmd.addr)
                    code = self.nrf.connect(addr, cmd.addr_type)
                    self.reply(cmd, code)
                    if code == nl.OK:
                        # Mealy: show "connecting..." right away
                        name = next((d.name for d in self.devices if d.addr == cmd.addr), None)
                        self.set_status_local(nl.LS_CONNECTING, 0, cmd.addr, cmd.addr_type, name)
                        self.connect_deadline = now + CONNECT_TIMEOUT_S
                        self.saw_connecting = False
                        self.state = AppStates.DEVICE_CONNECTING
                        log(f"Connecting to {addr} ({'random' if cmd.addr_type else 'public'})")
                elif cmd is not None and cmd.opcode == rbs.OP_DISCONNECT:
                    self.reply(cmd, rbs.RES_NOT_CONNECTED)
                elif cmd is not None:
                    self.reply(cmd, rbs.RES_UNKNOWN_OPCODE)
                elif nrf_changed and ls in (nl.LS_CONNECTING, nl.LS_CONNECTED):
                    # nRF reconnected to a bonded device by itself: follow it
                    self.connect_deadline = now + CONNECT_TIMEOUT_S
                    self.saw_connecting = True
                    self.state = AppStates.DEVICE_CONNECTING
                elif nrf_changed and ls == nl.LS_STREAMING:
                    self.start_audio_or_fail()

            case AppStates.DEVICE_CONNECTING:
                if phone_lost:
                    self.nrf.disconnect()                 # cancel the attempt
                    self.go_advertise("BLE link lost while connecting")
                elif cmd is not None and cmd.opcode == rbs.OP_DISCONNECT:
                    self.reply(cmd, self.nrf.disconnect())  # user cancelled
                    self.set_status_local(nl.LS_IDLE)
                    self.state = AppStates.POLL_DEVICES
                elif cmd is not None:
                    self.reply(cmd, rbs.RES_BUSY)
                elif ls == nl.LS_STREAMING:
                    self.start_audio_or_fail()
                elif nrf_changed and ls in (nl.LS_CONNECTING, nl.LS_CONNECTED):
                    self.saw_connecting = True
                elif nrf_changed and (ls == nl.LS_ERROR or (
                        self.saw_connecting and ls in (nl.LS_IDLE, nl.LS_SCANNING))):
                    # nRF already sent the error in its STATE line (forwarded to the phone).
                    # Idle/scanning only counts after STATE 2/3, so a late line from the
                    # scan that was running when CONNECT went out isn't taken as a failure.
                    self.connect_failed(nl.ERRORS.get(self.status.error, "link dropped"))
                elif now > self.connect_deadline:
                    self.nrf.disconnect()
                    self.set_status_local(nl.LS_ERROR, nl.TIMEOUT)
                    self.connect_failed("no answer from the nRF within 35 s")

            case AppStates.STREAM:
                if phone_lost:
                    # Phone gone: stop audio and drop the hearing device
                    self.stop_stream()
                    self.go_advertise("BLE link lost while streaming")
                elif cmd is not None and cmd.opcode == rbs.OP_DISCONNECT:
                    self.reply(cmd, self.stop_stream())
                    log("Streaming stopped by the phone")
                    self.state = AppStates.POLL_DEVICES
                elif cmd is not None:
                    self.reply(cmd, rbs.RES_BUSY)
                elif nrf_changed and ls not in (nl.LS_STREAMING, nl.LS_CONNECTED):
                    # Hearing device dropped the link: nRF has already stopped
                    self.beam.stop()
                    log("Hearing device disconnected")
                    self.state = AppStates.POLL_DEVICES
                elif not self.beam.running:
                    # Sound card vanished (UMA-8 or nRF USB unplugged)
                    log("Audio stream died; disconnecting the hearing device")
                    self.stop_stream()
                    self.set_status_local(nl.LS_ERROR, nl.NRF_ERROR)
                    self.state = AppStates.POLL_DEVICES
                # STATE 3 while streaming = stream paused by the aid: keep the audio open

            case _:
                self.state = AppStates.INIT

        # -------------------------------------------------------------- Actions --
        match self.state:
            case AppStates.POLL_DEVICES:
                # Pull found devices from the buffer and send them to the phone
                while self.devices:
                    d = self.devices.popleft()
                    self.ble.send_device(d)
                    log(f"  found {nl.addr_from_bytes_lsb(d.addr)} {d.addr_type} "
                        f"rssi {d.rssi:4} {d.name}")
                if self.scan_done_pending:
                    self.ble.send_device(None, scan_done=True)
                    self.scan_done_pending = False
            case AppStates.STREAM:
                if self.verbose and now >= self.next_health_print:
                    self.next_health_print = now + 1.0
                    print(f"  {self.beam.health()}   ", end="\r", flush=True)
            case _:
                pass   # INIT, ADVERTISE, PHONE_CONNECTING, DEVICE_CONNECTING: nothing

    def start_audio_or_fail(self):
        """Mealy action for -> STREAM: the aid is streaming, start the beamformer."""
        try:
            self.beam.start()
        except BeamStreamError as e:
            log(f"{e}; disconnecting the hearing device")
            self.nrf.disconnect()
            self.set_status_local(nl.LS_ERROR, nl.NRF_ERROR)
            self.state = AppStates.POLL_DEVICES
            return
        log(f"Streaming to {nl.addr_from_bytes_lsb(self.status.addr)} {self.status.name}")
        self.nrf.last_diagnosis = None
        self.state = AppStates.STREAM

    async def run(self):
        try:
            while True:
                await self.tick()
                await asyncio.sleep(TICK_S)
        finally:
            # Leave nothing streaming behind
            if self.state in (AppStates.DEVICE_CONNECTING, AppStates.STREAM):
                self.nrf.disconnect()
            self.beam.stop()


# ==================================================================== main ==
async def run_app(args):
    # nRF link
    port = args.nrf_port
    if port is None:
        print("Looking for the nRF5340 control port:")
        port = nl.NrfLink.find_port()
        if port is None:
            sys.exit("\nNo serial port answered PING. Is the DK running the Ripple firmware "
                     "(ripple-usb.conf + ripple-usb.overlay)? Try --list-ports.")
    nrf = nl.NrfLink(port, log_path=args.nrf_log)
    if not nrf.ping():
        sys.exit(f"{port} did not answer PING.")
    log(f"nRF: control link on {port}")

    # Audio (checked now so problems show up before the phone connects)
    beam = BeamStream(args.in_device_id, args.out_device_id, args.method, args.gain_shift,
                      log=log)
    try:
        beam.check()
    except BeamStreamError as e:
        sys.exit(str(e))

    # Phone link
    ble = rbs.RippleBleServer(on_log=log)
    try:
        await ble.start()
    except RuntimeError as e:
        sys.exit(f"BLE: {e}\nRun --test-ble for details.")

    app = RippleApp(ble, nrf, beam, verbose=args.verbose)
    try:
        await app.run()
    finally:
        await ble.stop()
        nrf.close()


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    tools = p.add_argument_group("tools (run one and exit)")
    tools.add_argument("--list", action="store_true", help="list audio devices")
    tools.add_argument("--list-ports", action="store_true",
                       help="list serial ports and find the nRF (PING)")
    tools.add_argument("--nrf-console", action="store_true",
                       help="type nRF commands by hand, with timestamps and diagnosis")
    tools.add_argument("--test-ble", action="store_true",
                       help="check this laptop can be a BLE peripheral; fake Ripple Case")
    p.add_argument("--nrf-port", help="nRF control serial port, e.g. COM7 (default: auto)")
    p.add_argument("--nrf-log", metavar="FILE", help="append all nRF UART traffic to FILE")
    p.add_argument("--in-device-id", help="UMA-8 input device number or name")
    p.add_argument("--out-device-id", help="nRF output device (default: 'Headphones (nRF5340')")
    p.add_argument("--method", choices=["superdirective", "das"], default="superdirective")
    p.add_argument("--gain-shift", type=int, default=1, help="+6 dB per step (default 1)")
    p.add_argument("--verbose", action="store_true", help="show audio FIFO health while streaming")
    args = p.parse_args()

    if args.list:
        import sounddevice as sd
        print(sd.query_devices())
        return
    if args.list_ports:
        nl.list_serial_ports()
        return
    if args.nrf_console:
        port = args.nrf_port or nl.list_serial_ports()
        if port:
            nl.console(port, args.nrf_log)
        return
    try:
        if args.test_ble:
            import ble_peripheral_test
            asyncio.run(ble_peripheral_test.main())
        else:
            asyncio.run(run_app(args))
    except KeyboardInterrupt:
        print("\nStopped.")


if __name__ == "__main__":
    main()