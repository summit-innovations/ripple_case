#!/usr/bin/env python3
"""
ripple_switch.py: a physical on/off switch for the Ripple service (ripple@<user>).

The service follows the switch position:
  OFF  -> stops ripple@<user> (SIGINT: the app disconnects the earbuds cleanly) and keeps
          it stopped, even if the nRF is replugged or the Pi reboots.
  ON   -> starts it again. It runs once the nRF (/dev/ripple-nrf) is plugged in.

Wiring (default): a toggle switch between GPIO17 (physical pin 11) and GND (pin 9).
No resistor needed: the Pi's internal pull-up is used. By default the switch CLOSED
(contacts connected) = Ripple ON; use --on-when open to swap.

Runs as root (it calls systemctl), normally from ripple-switch@.service:
    sudo install -m 755 ripple_switch.py /usr/local/bin/ripple-switch
    sudo cp ripple-switch@.service /etc/systemd/system/
    sudo systemctl daemon-reload && sudo systemctl enable --now ripple-switch@summit

Test by hand (Ctrl+C quits):
    sudo python3 ripple_switch.py --unit ripple@summit.service --dry-run

Needs gpiozero: sudo apt install python3-gpiozero python3-lgpio
"""
import argparse
import subprocess
import sys
import time

POLL_S = 0.05           # how often the switch is read
DEBOUNCE_S = 0.3        # a new position must hold this long to count
ENFORCE_S = 2.0         # while OFF: how often to check the service hasn't been restarted


def log(msg):
    print(f"{time.strftime('%H:%M:%S')}  {msg}", flush=True)


def systemctl(*args, dry_run=False):
    """Run systemctl. Returns (returncode, stdout)."""
    if dry_run and args[0] in ("start", "stop"):
        log(f"(dry run) systemctl {' '.join(args)}")
        return 0, ""
    r = subprocess.run(["systemctl", *args], capture_output=True, text=True)
    return r.returncode, (r.stdout.strip() or r.stderr.strip())


def service_state(unit, run=systemctl):
    """'active', 'activating', 'inactive', 'failed', ... (systemctl is-active)."""
    return run("is-active", unit)[1] or "unknown"


class SwitchController:
    """Keeps `unit` in step with a debounced switch. read_on() -> True if switch says ON."""

    def __init__(self, read_on, unit, run=systemctl, clock=time.monotonic):
        self.read_on = read_on
        self.unit = unit
        self.run = run
        self.clock = clock
        self.position = None          # debounced: True = ON, False = OFF
        self._candidate = None
        self._since = 0.0
        self._next_enforce = 0.0

    def turn_on(self):
        state = service_state(self.unit, self.run)
        if state in ("active", "activating", "reloading"):
            log(f"Switch ON: {self.unit} already {state}")
            return
        # --no-block: if the nRF isn't plugged in, the start waits for it (BindsTo)
        code, out = self.run("start", "--no-block", self.unit)
        log(f"Switch ON: starting {self.unit}" + (f" (failed: {out})" if code else ""))

    def turn_off(self, reason="Switch OFF"):
        state = service_state(self.unit, self.run)
        if state in ("inactive", "failed", "unknown"):
            if reason == "Switch OFF":
                log(f"Switch OFF: {self.unit} already {state}")
            return
        log(f"{reason}: stopping {self.unit} (was {state})")
        code, out = self.run("stop", self.unit)  # waits for the app's clean shutdown
        if code:
            log(f"  stop failed: {out}")

    def step(self):
        """Read the switch once; act on a debounced change. Call every POLL_S."""
        now = self.clock()
        on = bool(self.read_on())
        if on != self._candidate:
            self._candidate, self._since = on, now
        stable = now - self._since >= DEBOUNCE_S or self.position is None
        if stable and on != self.position:
            self.position = on
            self.turn_on() if on else self.turn_off()
            self._next_enforce = now + ENFORCE_S
        elif self.position is False and now >= self._next_enforce:
            # OFF: undo any restart (nRF replugged, boot, Restart=always)
            self._next_enforce = now + ENFORCE_S
            self.turn_off(reason="Switch is OFF but the service started")


def main():
    p = argparse.ArgumentParser(description="Turn the Ripple service on/off with a switch")
    p.add_argument("--unit", required=True, help="service to control, e.g. ripple@summit.service")
    p.add_argument("--pin", type=int, default=17, help="BCM GPIO number (default 17 = pin 11)")
    p.add_argument("--on-when", choices=["closed", "open"], default="closed",
                   help="switch position that means Ripple ON (default: closed)")
    p.add_argument("--dry-run", action="store_true",
                   help="print what it would do instead of starting/stopping the service")
    a = p.parse_args()

    try:
        from gpiozero import DigitalInputDevice
    except ImportError:
        sys.exit("gpiozero missing: sudo apt install python3-gpiozero python3-lgpio")

    # pull_up: open switch reads 1, closed (to GND) reads 0; is_active is True when closed
    pin = DigitalInputDevice(a.pin, pull_up=True)
    on_when_closed = a.on_when == "closed"
    run = (lambda *args: systemctl(*args, dry_run=True)) if a.dry_run else systemctl
    ctl = SwitchController(lambda: pin.is_active == on_when_closed, a.unit, run)

    log(f"Watching GPIO{a.pin} (Ripple ON when the switch is {a.on_when}) for {a.unit}")
    try:
        while True:
            ctl.step()
            time.sleep(POLL_S)
    except KeyboardInterrupt:
        pass
    finally:
        pin.close()


if __name__ == "__main__":
    main()
