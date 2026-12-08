"""
ripple_app.py: Raspberry Pi (or laptop) "master controller" for the Ripple demo.

Takes over the ESP32's job (esp32-controller/src/app.c) on the Pi:

    Phone app ──BLE GATT──▶ Pi (this) ──USB serial (ttyACM)──▶ nRF5340 DK ──LE Audio──▶ aid
                        Pi: UMA-8 ─▶ beamformer ─▶ nRF USB audio (J3)

    python ripple_app.py                     # run (auto-detects the nRF's serial port)
    python ripple_app.py --list-ports        # which serial port (/dev/ttyACM*) is the nRF?
    python ripple_app.py --nrf-console       # type SCAN/CONNECT by hand (debugging)
    python ripple_app.py --test-ble          # can this Pi be a BLE peripheral?
    python ripple_app.py --list              # audio devices
    python ripple_app.py --calibrate 20      # once per array: match the 7 mic levels
    python ripple_app.py --levels            # live per-channel levels (wiring check)
    python ripple_app.py --pattern           # print the beam pattern

States (Mealy actions happen on the arrows, Moore actions in the second match):

    INIT ─▶ ADVERTISE ─▶ PHONE_CONNECTING ─▶ POLL_DEVICES ─▶ DEVICE_CONNECTING ─▶ STREAM
              ▲  phone lost from any later state: stop audio, disconnect aid  │
              └───────────────────────────────────────────────────────────────┘

Earbud / hearing-aid pairs: each ear advertises with its own address. The phone gets one
entry per name; the Pi remembers the other ear as its partner and sends both addresses
in CONNECT, so the nRF connects both ears itself instead of relying on coordinated-set
discovery (CSIP), which sometimes fails. Only fixed addresses (public or random static) are
grouped; a device seen only under a changing private address (RPA) is shown at the end of
the scan, alone, and the nRF falls back to CSIP for it. --show-both-ears lists every ear.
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
CONNECT_TIMEOUT_S = 65.0         # nRF gives up at 60 s (both ears); this is the backstop
PAIRING_WAIT_S = 30.0            # nRF waits this long for a device to enter pairing mode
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
    def __init__(self, ble, nrf, beam, verbose=False, group_ears=True):
        self.ble = ble                    # RippleBleServer
        self.nrf = nrf                    # NrfLink
        self.beam = beam                  # BeamStream
        self.verbose = verbose
        self.group_ears = group_ears      # one phone entry per earbud/hearing-aid pair
        self.state = AppStates.INIT
        self.status = rbs.Status()        # mirror of the nRF's STATE, as the phone sees it
        self.devices = deque(maxlen=DEVICE_FIFO_LEN)   # DEV lines waiting for the phone
        self.shown_names = {}             # name -> address of the entry the phone shows
        self.partners = {}                # shown address -> Device of the other ear
        self.unnamed = {}                 # address -> Device found without a name (yet)
        self.held_private = {}            # address -> named Device seen only under an RPA
        self.known_names = {}             # address -> name, for the "connecting" Status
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
        self.shown_names.clear()
        self.partners.clear()
        self.unnamed.clear()
        self.held_private.clear()
        self.scan_done_pending = False

    def send_device(self, d):
        self.ble.send_device(d)
        log(f"  found {nl.addr_from_bytes_lsb(d.addr)} {d.addr_type} "
            f"rssi {d.rssi:4} {d.name}")

    @staticmethod
    def fixed_address(d) -> bool:
        """Public, or random static (top two bits 11). RPAs (01) and non-resolvable
        addresses (00) change over time, so they can't be remembered as a partner."""
        return d.addr_type == 0 or (d.addr[5] & 0xC0) == 0xC0   # addr is LSB first

    def forward_device(self, d):
        """Send a found device to the phone, one entry per earbud/hearing-aid pair.

        Both ears of a pair advertise the same name from different fixed addresses. The
        first ear with a given name is shown; the second is remembered as its partner and
        both go to the nRF on CONNECT. A device found without a name is held back until
        its name arrives (the nRF re-reports it then) or the scan ends; so is a named
        device seen only under a private address (shown at the end if no fixed address
        with that name turned up).
        """
        if d.name:
            self.known_names[d.addr] = d.name
        if not self.group_ears:
            self.send_device(d)
            return
        if not d.name:
            if d.addr not in self.shown_names.values():
                self.unnamed[d.addr] = d
            return
        self.unnamed.pop(d.addr, None)
        if not self.fixed_address(d):
            if self.shown_names.get(d.name) is None:
                self.held_private[d.addr] = d
            return
        owner = self.shown_names.get(d.name)
        if owner is None:
            self.shown_names[d.name] = d.addr
            self.send_device(d)
        elif owner == d.addr:
            self.send_device(d)                    # same entry again (RSSI update)
        elif owner not in self.partners or self.partners[owner].addr == d.addr:
            self.partners[owner] = d
            log(f"  other ear {nl.addr_from_bytes_lsb(d.addr)} {d.name} "
                f"(hidden; partner of {nl.addr_from_bytes_lsb(owner)})")
        else:
            log(f"  third device named {d.name} at {nl.addr_from_bytes_lsb(d.addr)}: ignored")

    def flush_unnamed(self):
        """Scan over: show what couldn't be grouped. Devices that never sent a name, and
        named devices seen only under a private address whose name no fixed address had
        (one entry per name, no partner: the nRF finds the other ear itself via CSIP)."""
        for d in self.unnamed.values():
            self.send_device(d)
        self.unnamed.clear()
        for d in self.held_private.values():
            if d.name not in self.shown_names:
                self.shown_names[d.name] = d.addr
                self.send_device(d)
        self.held_private.clear()

    def stop_stream(self):
        """nRF first (ends LE Audio), then the Pi audio. Same order as the ESP32."""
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
                    # Hearing device selected: nRF stops polling and connects to it,
                    # and to the other ear of a pair when the scan saw one
                    addr = nl.addr_from_bytes_lsb(cmd.addr)
                    mate = self.partners.get(cmd.addr) if self.group_ears else None
                    partner = (nl.addr_from_bytes_lsb(mate.addr), mate.addr_type) if mate else None
                    code = self.nrf.connect(addr, cmd.addr_type, partner)
                    self.reply(cmd, code)
                    if code == nl.OK:
                        # Mealy: show "connecting..." right away
                        name = self.known_names.get(cmd.addr)
                        self.set_status_local(nl.LS_CONNECTING, 0, cmd.addr, cmd.addr_type, name)
                        self.connect_deadline = now + CONNECT_TIMEOUT_S
                        self.saw_connecting = False
                        self.state = AppStates.DEVICE_CONNECTING
                        log(f"Connecting to {addr} ({'random' if cmd.addr_type else 'public'})"
                            + (f" + other ear {partner[0]}" if partner else ""))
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
                elif nrf_changed and ls == nl.LS_CONNECTING and \
                        self.status.error == nl.PAIRING_NEEDED:
                    # Keys out of sync: the nRF waits for the device in pairing mode,
                    # then starts a fresh 60 s attempt. Wait as long as it does.
                    self.saw_connecting = True
                    self.connect_deadline = now + PAIRING_WAIT_S + CONNECT_TIMEOUT_S
                    log("The hearing device lost its pairing: PUT IT IN PAIRING MODE NOW "
                        f"(the nRF waits {PAIRING_WAIT_S:.0f} s)")
                elif nrf_changed and ls in (nl.LS_CONNECTING, nl.LS_CONNECTED):
                    self.saw_connecting = True
                    if ls == nl.LS_CONNECTING:     # nRF (re)started its own 60 s attempt
                        self.connect_deadline = max(self.connect_deadline,
                                                    now + CONNECT_TIMEOUT_S)
                elif nrf_changed and (ls == nl.LS_ERROR or (
                        self.saw_connecting and ls in (nl.LS_IDLE, nl.LS_SCANNING))):
                    # nRF already sent the error in its STATE line (forwarded to the phone).
                    # Idle/scanning only counts after STATE 2/3, so a late line from the
                    # scan that was running when CONNECT went out isn't taken as a failure.
                    self.connect_failed(nl.ERRORS.get(self.status.error, "link dropped"))
                elif now > self.connect_deadline:
                    self.nrf.disconnect()
                    self.set_status_local(nl.LS_ERROR, nl.TIMEOUT)
                    self.connect_failed(f"no answer from the nRF within {CONNECT_TIMEOUT_S:.0f} s")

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
                    # A sound card stream stopped (often the OS resetting the nRF USB
                    # device). Reopen the audio first; the LE Audio link is still up.
                    log(f"Audio stream died ({self.beam.dead_stream() or 'unknown'})")
                    try:
                        if self.beam.restarts >= 3:
                            raise BeamStreamError("audio keeps dying (3 restarts)")
                        self.beam.restart()
                    except BeamStreamError as e:
                        log(f"{e}; disconnecting the hearing device")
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
                    self.forward_device(self.devices.popleft())
                if self.scan_done_pending:
                    self.flush_unnamed()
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
            while not self.nrf.lost:
                await self.tick()
                await asyncio.sleep(TICK_S)
            log(f"nRF: serial port {self.nrf.port} is gone (unplugged or USB reset)")
        finally:
            # Leave nothing streaming behind (the port may already be gone)
            if self.state in (AppStates.DEVICE_CONNECTING, AppStates.STREAM) and not self.nrf.lost:
                try:
                    self.nrf.disconnect()
                except Exception as e:             # noqa: BLE001
                    log(f"nRF: DISCONNECT on exit failed: {e}")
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
                     "(ripple-usb-cdc or ripple-usb build)? Try --list-ports.")
    nrf = nl.NrfLink(port, log_path=args.nrf_log)
    if not nrf.ping():
        sys.exit(f"{port} did not answer PING.")
    log(f"nRF: control link on {port}")

    # Audio (checked now so problems show up before the phone connects)
    beam = BeamStream(args.in_device_id, args.out_device_id, args.method, args.gain_shift,
                      log=log, wng_min_db=args.wng)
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

    app = RippleApp(ble, nrf, beam, verbose=args.verbose, group_ears=not args.show_both_ears)
    try:
        await app.run()
    finally:
        await ble.stop()
        nrf.close()
    if nrf.lost:
        sys.exit(1)        # non-zero, so systemd (Restart=always) starts it again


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
                       help="check this computer can be a BLE peripheral; fake Ripple Case")
    tools.add_argument("--calibrate", type=float, metavar="SEC",
                       help="record SEC s of steady room sound, save per-mic gain trims "
                            "(uma8_mic_gains.json, used automatically afterwards)")
    tools.add_argument("--levels", action="store_true",
                       help="live per-channel input levels; tap each mic to check the mapping")
    tools.add_argument("--pattern", action="store_true",
                       help="print the beam pattern for --method / --wng")
    p.add_argument("--nrf-port", help="nRF control serial port, e.g. /dev/ttyACM0 (default: auto)")
    p.add_argument("--nrf-log", metavar="FILE", help="append all nRF UART traffic to FILE")
    p.add_argument("--in-device-id", help="UMA-8 input device number or name (default: auto-detect)")
    p.add_argument("--out-device-id", help="nRF output device (default: auto-detect)")
    p.add_argument("--method", choices=["superdirective", "das", "omni"], default="superdirective",
                   help="beam design (default superdirective); omni = centre mic only, "
                        "for A/B listening through the same LE Audio chain")
    p.add_argument("--wng", type=float, metavar="DB",
                   help="superdirective white-noise-gain floor in dB (default -6); "
                        "higher = less hiss, wider low-frequency beam")
    p.add_argument("--gain-shift", type=int, default=1, help="+6 dB per step (default 1)")
    p.add_argument("--verbose", action="store_true",
                   help="show audio health while streaming (FIFO, overflows, limiting, mic checks)")
    p.add_argument("--show-both-ears", action="store_true",
                   help="list each ear of a pair separately (default: one entry per name)")
    args = p.parse_args()

    if args.list:
        import sounddevice as sd
        print(sd.query_devices())
        return
    if args.calibrate or args.levels or args.pattern:
        import ripple_beamformer_nrf as rb
        if args.wng is not None:
            rb.WNG_MIN_DB = args.wng
        if args.calibrate or args.levels:
            dev = rb.resolve_input(args.in_device_id)
            if dev is None:
                sys.exit("Could not auto-detect the UMA-8. Run --list and pass --in-device-id.")
            if args.calibrate:
                rb.calibrate(dev, args.calibrate)
            else:
                rb.show_levels(dev)
        else:
            rb.print_beampattern(args.method)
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