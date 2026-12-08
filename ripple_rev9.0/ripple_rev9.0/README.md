# Ripple rev 9.0: Raspberry Pi master controller: phone app → Pi → nRF5340 → hearing device

Rev 9.0 moves the controller from the laptop (rev 8.1, Windows) to a Raspberry Pi. Same
code, same phone app, same nRF firmware; only the OS-specific parts changed.

```
Phone app ──BLE GATT──▶ Pi ──USB serial (/dev/ttyACM*)──▶ nRF5340 DK ──LE Audio──▶ aid
                        Pi: UMA-8 ──▶ beamformer ──▶ nRF USB audio (J3)
```

The Pi serves the **same Ripple Control GATT service** as the ESP32 (spec in
`app/ripple-app-CLAUDE.md`), so the phone app needs no changes.

## Files

| File | Job |
|---|---|
| `ripple_app.py` | State machine + command line. Run this. |
| `ripple_ble_server.py` | BLE GATT server (`bless` → BlueZ), payload encode/decode |
| `nrf_link.py` | Serial link to the nRF (text protocol), port auto-detect, debug console, connection diagnosis |
| `beam_stream.py` | Non-blocking `start()` / `stop()` around the beamformer |
| `ripple_beamformer_nrf.py` | DSP, imported by `beam_stream.py`; also UMA-8 / nRF sound card auto-detect |
| `ble_peripheral_test.py` | Adapter check + fake Ripple Case (`--test-ble`) |
| `99-ripple.rules` | udev rule: `/dev/ripple-nrf` symlink, keeps ModemManager off the port |
| `ripple@.service`, `ripple.default` | systemd service (run at boot) and its settings |
| `ripple_switch.py`, `ripple-switch@.service` | physical on/off switch for the service |
| `../requirements-linux.txt` | pip packages for the Pi |

## Raspberry Pi setup (once)

Raspberry Pi OS **Lite** (Bookworm or later, 64-bit) is the easiest: it has no PipeWire
holding the sound cards. Any Pi with Bluetooth works; a Pi 4 or 5 is recommended for the
DSP. Power the Pi with its official supply: the UMA-8 and the DK both draw from its USB.

```
sudo apt update
sudo apt install python3-venv python3-numpy libportaudio2 bluez
sudo usermod -aG dialout,audio,bluetooth $USER        # then log out and back in
python3 -m venv --system-site-packages ../.venv
../.venv/bin/pip install -r ../requirements-linux.txt
sudo cp 99-ripple.rules /etc/udev/rules.d/ && sudo udevadm control --reload-rules && sudo udevadm trigger
sudo rfkill unblock bluetooth && bluetoothctl power on
```

Then (with `source ../.venv/bin/activate`):

```
python ripple_app.py --test-ble       # 1. can the Pi be a BLE peripheral? (fake case, no nRF)
python ripple_app.py --list-ports     # 2. which serial port is the nRF?
python ripple_app.py --list           # 3. sound cards (UMA-8 and nRF must show as "(hw:N,M)")
python ripple_app.py --levels         # 4. all 8 UMA-8 channels alive?
python ripple_app.py --nrf-console    # 5. connect to an aid by hand (debugging)
python ripple_app.py --nrf-log nrf.log    # 6. run
```

The UMA-8 and the nRF output are auto-detected. If `--list` shows more than one candidate,
pass `--in-device-id N` / `--out-device-id N` (the number from `--list`). Use the
`(hw:N,M)` entries, not `default`, `pulse`, `pipewire` or `sysdefault`: those can remix
the UMA-8's 8 channels.

**Raspberry Pi OS Desktop:** PipeWire grabs USB sound cards and the app then fails with
"Device unavailable" / "busy". Stop it for the session that runs Ripple:
`systemctl --user stop pipewire pipewire-pulse wireplumber` (or `mask` to make it permanent).

The nRF must run the **Ripple** firmware: `ripple-usb-cdc` (one cable, recommended) or
`ripple-usb` (two cables). Stock nRF Audio has no `SCAN`/`CONNECT` commands and nothing
will answer `PING`.

## Run at boot (systemd service)

Once the steps above work by hand, install the service. `ripple@.service` is a template:
the part after `@` is the Pi user that owns the files. It expects the code in
`/home/<user>/ripple_case/ripple_rev9.0/ripple_rev9.0/` and the venv in
`/home/<user>/ripple_case/ripple_rev9.0/.venv/`;
edit `WorkingDirectory` / `ExecStart` in the unit if yours differ. The udev rule
(`99-ripple.rules`) is required: the service follows `/dev/ripple-nrf`.

```
sudo cp ripple@.service /etc/systemd/system/
sudo cp ripple.default /etc/default/ripple      # app arguments (RIPPLE_ARGS), optional
sudo systemctl daemon-reload
sudo systemctl enable --now ripple@$USER
journalctl -u ripple@$USER -f                   # live log
```

What it does:
- Starts at boot and whenever the DK is plugged in; stops when it's unplugged (or the nRF
  resets and drops off USB), and starts again when it comes back.
- Restarts every 5 s after any other exit (UMA-8 not plugged in yet, Bluetooth not ready).
- Unblocks and powers on Bluetooth first; restarts together with `bluetooth.service`.
- Stops with SIGINT, like Ctrl+C, so the app sends `DISCONNECT` to the nRF and closes the
  audio and the BLE service cleanly.
- Runs as your user (not root) with `dialout`, `audio` and `bluetooth` access, at
  `Nice=-10` for the audio callbacks.

Stop it (`sudo systemctl stop ripple@$USER`) before running `ripple_app.py` by hand: only
one program can hold the nRF's serial port. After editing the code or `/etc/default/ripple`:
`sudo systemctl restart ripple@$USER`. On Raspberry Pi OS Desktop, logging in to the desktop
starts PipeWire, which can take the sound cards away from the service (see above).

## On/off switch (optional)

A toggle switch turns the service on and off: `ripple_switch.py`, run by
`ripple-switch@.service`. Wire the switch between **GPIO17 (pin 11)** and **GND (pin 9)**;
no resistor (internal pull-up). Switch closed = Ripple on, open = off.

```
sudo apt install python3-gpiozero python3-lgpio
sudo install -m 755 ripple_switch.py /usr/local/bin/ripple-switch
sudo cp ripple-switch@.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now ripple-switch@summit
journalctl -u ripple-switch@summit -f
```

- **OFF:** stops `ripple@summit` with the same clean shutdown as Ctrl+C (earbuds
  disconnected), and stops it again if it restarts (nRF replugged, reboot).
- **ON:** starts it; it runs once the nRF is plugged in.
- Other pin, or open = on: `SWITCH_ARGS=--pin 27 --on-when open` in
  `/etc/default/ripple-switch`, then `sudo systemctl restart ripple-switch@summit`.
- Test the wiring without touching the service:
  `sudo python3 ripple_switch.py --unit ripple@summit.service --dry-run`, flip the switch.
- The script runs as root, so it's installed to `/usr/local/bin`. After a `git pull` that
  changes it, run the `install` line again.

## Finding the ports

The nRF5340 DK shows up on the Pi as two things: a **serial port** (control: SCAN,
CONNECT, STATE...) and a **sound card** (the beam audio). The UMA-8 is a second sound card.

**Serial port (nRF control link).** `python ripple_app.py --list-ports` probes every USB
serial port with `PING` and marks the one that answers `PONG`; `ripple_app.py` does the same
automatically at start. Which port it is depends on the firmware build:

| Build | Cable | VID:PID | Linux name |
|---|---|---|---|
| `ripple-usb-cdc` (one cable) | nRF USB, **J3** | `1915:530A` "nRF5340 USB Audio" | `/dev/ttyACM0` (if it's the only ACM device) |
| `ripple-usb` (two cables) | debugger USB, **J2** | `1366:xxxx` "J-Link" | VCOM0: usually the lower of the two J-Link ports, `/dev/ttyACM0` |

`ttyACM` numbers depend on plug-in order, so check by hand when unsure:

```
ls -l /dev/serial/by-id/      # stable names, e.g. usb-SEGGER_J-Link_<serial>-if00 -> ../../ttyACM0
lsusb                         # 1915:530a = nRF's own USB (J3), 1366:... = J-Link (J2)
dmesg -w                      # plug the cable in and watch which ttyACM appears
```

With `99-ripple.rules` installed, the nRF control port is always `/dev/ripple-nrf`:
`python ripple_app.py --nrf-port /dev/ripple-nrf`. With the two-cable build the J-Link also
shows a second port (VCOM1): that one never answers `PING`. In the one-cable build the
debugger port (J2) is only needed to flash and for RTT logs.

If a port is listed but can't be opened: you're not in the `dialout` group yet (log out and
in after `usermod`), or ModemManager is probing it (the udev rule stops that, or
`sudo apt remove modemmanager`).

**Sound cards.** `python ripple_app.py --list`. The nRF appears as
`nRF5340 USB Audio: USB Audio (hw:N,0)` and `... USB Audio #1 (hw:N,1)`: the firmware
offers a "headset" (in + out) and a "headphones" (out only) function, and the gateway
streams from **headphones**, the output-only one. That's what auto-detect picks (Windows
calls it "Headphones (nRF5340 USB Audio)"). `aplay -l` / `arecord -l` show the same cards.
The UMA-8 is the device with 8 input channels (RAW firmware).

## States

| State | Leaves when | Mealy action on the arrow |
|---|---|---|
| INIT | at once | ask nRF for `STATUS` |
| ADVERTISE | phone subscribes to anything, or writes a command → PHONE_CONNECTING | (drops any link the nRF made on its own: no phone, no stream) |
| PHONE_CONNECTING | subscribed to Status + Devices + Result, or sent a command → POLL_DEVICES; subscriptions gone → ADVERTISE | push current Status, refresh from nRF |
| POLL_DEVICES | CONNECT accepted → DEVICE_CONNECTING; phone lost → ADVERTISE | Status "connecting" sent to the phone right away |
| DEVICE_CONNECTING | nRF `STATE 4` → STREAM; `STATE 5`, or idle after 2/3, or 35 s → POLL_DEVICES; phone DISCONNECT → POLL_DEVICES; phone lost → ADVERTISE | → STREAM: start the beamformer audio |
| STREAM | aid drops → POLL_DEVICES; phone DISCONNECT → POLL_DEVICES; phone lost → ADVERTISE; audio device vanished → POLL_DEVICES (error) | stop: nRF `DISCONNECT` first, then the audio |

Moore actions: POLL_DEVICES forwards `DEV`/`SCANDONE` to the phone; STREAM prints FIFO
health with `--verbose`. `STATE 3` during STREAM (aid paused the stream) keeps the audio open.

**Keys out of sync (error 8, firmware rev 9.0).** If the earbuds reject the nRF's stored
keys, the nRF deletes its bond and sends `STATE 2 8`: it scans for up to 30 s and
reconnects, pairing from scratch, as soon as the earbuds show up in pairing mode. The Pi
logs "PUT IT IN PAIRING MODE NOW" and extends its own timeout to match. If they don't show
up, `STATE 5 8` ends the attempt. The phone sees the same code in Status.error; the app
change is in `../PHONE_APP_CHANGE_pairing_needed.md`. Test it without earbuds:
`--test-ble`, connect to "Fake Right Aid".

**Differences from the ESP32:** a phone disconnect stops the stream (the ESP32 keeps
playing), and there is a PHONE_CONNECTING state.

## Raspberry Pi / Linux specifics

- BlueZ tells the Pi when the phone connects or drops, so phone-lost detection doesn't rely
  on subscriptions alone as it did on Windows. Still **check with `--test-ble`** that the
  subscriptions drop to "none" within ~2 s when the phone app closes or the phone's
  Bluetooth turns off.
- `bless` sets the Pi's Bluetooth name (alias) to "Ripple". The app filters by service
  UUID anyway.
- If the audio reports xruns on the Pi (`--verbose`), raise `LATENCY` in
  `ripple_beamformer_nrf.py` from `"low"` to e.g. `0.02` (seconds); it adds that much delay.
- The filter design runs at every start and takes a few seconds on a Pi.
- Windows still works (`requirements.txt`); the Windows notes from rev 8.1 still apply there.

## Debugging connections to devices other than the Audio DK (open)

`--nrf-console` timestamps every line and, when an attempt fails, says how far it got:

| Sequence | Likely meaning |
|---|---|
| `STATE 2` → `STATE 5 4`, never 3 | Link never formed: not in pairing mode, already connected to a phone, or its random address rotated since the scan |
| `STATE 2` → `3` → `5 5` | Link up, then rejected: pairing/security, or no LC3 config it accepts (`NO_VALID_CFG`) |
| `STATE 2` → `3` → `5 4` | Link up, stream never set up within 30 s: discovery/ASE setup stalled, bonding expected, or waiting for the other ear |
| `3` then `5 6` quickly | Device dropped the link: need the nRF's own logs |

With `ripple-usb.overlay` the nRF's UART logs go to unconnected pins, so the "why" needs
RTT logging (untested here): add `CONFIG_USE_SEGGER_RTT=y`, `CONFIG_LOG_BACKEND_RTT=y` and
`CONFIG_LOG_BACKEND_UART=n` to `ripple-usb.conf` and read the logs with J-Link RTT Viewer
over the same debugger USB.