# Ripple Teensy 4.1 beamformer

Firmware for the Teensy 4.1 in the Ripple breadboard prototype. It reads 7 INMP441 mics over I2S1, runs a
superdirective filter-and-sum beamformer aimed at +y (the case lying flat on a table), and streams the
result as 48 kHz, 16-bit audio over I2S2 to the nRF5340 DK. The same mono beam goes on the left and right channels.

## Flash it

1. Install VS Code + the PlatformIO extension, or just the `pio` CLI.
2. Linux only: install PJRC's udev rules (`00-teensy.rules`) into `/etc/udev/rules.d/`.
3. Plug in the Teensy with a data USB cable and run:

   ```
   pio run -t upload
   pio device monitor
   ```

   If the first upload waits forever, press the white program button on the Teensy once.

## State machine (`src/app/state_machine.*`)

```
power on -> INIT -> IDLE --START--> STREAMING
                     ^                  |
                     +------STOP--------+
```

- **INIT** (automatic at power-on): audio buffers, I2S clocks on both ports, mic pull-downs.
- **IDLE**: waits for `START` from the ESP32. I2S clocks keep running so the nRF5340 stays locked, and it receives silence.
- **STREAMING**: mics → beamformer → I2S2 → nRF5340, until `STOP`.

`START` while streaming or `STOP` while idle does nothing and replies `(unchanged)`.

## Commands (USB serial monitor or ESP32 over Serial1, 1 Mbaud, newline-terminated)

| Command | Effect |
|---|---|
| `START` / `STOP` | IDLE → STREAMING / STREAMING → IDLE. Replies `OK STATE STREAMING` or `OK STATE IDLE`. |
| `STATUS` | State, mode, gain, CPU %, audio memory, Teensy latency |
| `PEAKS` | Peak level per mic (1..7) since the last `PEAKS`; tap each mic to check wiring |
| `MODE BEAM` / `OMNI` / `MUTE` | Beamformed / mic 7 only / silence |
| `GAIN <dB>` | Output gain, −40 to +20 dB |
| `PING` | Replies `PONG` |

## Wiring

| Signal | Teensy pin |
|---|---|
| All mics SCK | 21 (BCLK1) |
| All mics WS | 20 (LRCLK1) |
| Mics 3 (L/R→GND), 4 (L/R→3.3 V) SD | 8 (RX_DATA0) |
| Mics 1 (L/R→GND), 2 (L/R→3.3 V) SD | 6 (RX_DATA1) |
| Mics 5 (L/R→GND), 6 (L/R→3.3 V) SD | 9 (RX_DATA2) |
| Mic 7 (L/R→GND) SD | 32 (RX_DATA3) |
| To nRF5340 DK: BCLK / LRCLK / DATA | 4 (BCLK2) / 3 (LRCLK2) / 2 (OUT2) |
| ESP32-S3 UART RX / TX | 0 (RX1) / 1 (TX1) |

The SD lines use the Teensy's internal 100 kΩ pull-downs, so no resistors are needed. The Teensy is the I2S clock
master on both ports, so set the nRF5340's I2S to **slave**, 48 kHz, 16-bit samples in 32-bit stereo slots
(standard I2S framing).

## Changing the beam

The FIR weights in `include/beam_weights.h` are generated from the mic coordinates. Edit the CONFIG block in
`tools/design_weights.py` (mic positions, look direction, WNG floor, taps), then run:

```
python tools/design_weights.py --plot beam_patterns.png
```

and re-flash. Needs Python 3 with numpy (and matplotlib for `--plot`).

## Files

```
platformio.ini              build settings (48 kHz, 32-sample blocks, -O3)
include/config.h            pins, mic → channel map, gain trims
include/beam_weights.h      generated FIR weights (7 mics × 256 taps)
src/main.cpp                setup/loop, USB console
src/app/state_machine.*     INIT -> IDLE <-> STREAMING
src/audio/audio_pipeline.*  mics → beamformer → I2S2; begin/start/stop
src/audio/beamformer.*      filter-and-sum beamformer (AudioStream object)
src/comms/esp32_link.*      text command protocol
tools/design_weights.py     superdirective weight design
```
