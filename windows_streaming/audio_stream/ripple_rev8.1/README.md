# Laptop master controller: phone app → laptop → nRF5340 → hearing device

Added 2026-12-04. The laptop takes over the ESP32's job from `esp32-controller/src/app.c`:

```
Phone app ──BLE GATT──▶ Laptop ──USB serial (DK debugger, VCOM0)──▶ nRF5340 DK ──LE Audio──▶ aid
                        Laptop: UMA-8 ──▶ beamformer ──▶ nRF USB audio (J3)
```

The laptop serves the **same Ripple Control GATT service** as the ESP32 (spec in
`app/ripple-app-CLAUDE.md`), so the phone app needs no changes.

## Files (`python-demo/`)

| File | Job |
|---|---|
| `ripple_app.py` | State machine + command line. Run this. |
| `ripple_ble_server.py` | BLE GATT server (`bless`), payload encode/decode |
| `nrf_link.py` | Serial link to the nRF (text protocol), COM-port auto-detect, debug console, connection diagnosis |
| `beam_stream.py` | Non-blocking `start()` / `stop()` around the beamformer |
| `ripple_beamformer_nrf.py` | Unchanged DSP, imported by `beam_stream.py` |
| `ble_peripheral_test.py` | Peripheral check + fake Ripple Case (`--test-ble`) |

```
pip install bless pyserial sounddevice numpy
python ripple_app.py --test-ble       # 1. can the laptop be a BLE peripheral?
python ripple_app.py --list-ports     # 2. which COM port is the nRF?
python ripple_app.py --nrf-console    # 3. connect to an aid by hand (debugging)
python ripple_app.py --in-device-id 22 --nrf-log nrf.log    # 4. run
```

The nRF must run the **Ripple** firmware with `ripple-usb.conf` + `ripple-usb.overlay`.
Stock nRF Audio has no `SCAN`/`CONNECT` commands and nothing will answer `PING`.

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

**Differences from the ESP32:** a phone disconnect stops the stream (the ESP32 keeps
playing), and there is a PHONE_CONNECTING state.

## Windows specifics

- Windows has no "central connected" event for a GATT server. The phone counts as
  connected while it has notifications on at least one characteristic. A gap of 1.5 s
  with none counts as disconnected. **Check with `--test-ble`** that the subscriptions
  drop to "none" when the phone app closes or the phone's Bluetooth turns off.
- `bless`'s WinRT `start()` hangs forever if the adapter can't be a peripheral;
  `ripple_ble_server.py` gives up after 10 s instead.
- The advertised name is the PC's Bluetooth name, not "Ripple". The app filters by service
  UUID, so this is fine.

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