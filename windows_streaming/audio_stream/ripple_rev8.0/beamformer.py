"""
Ripple demo: miniDSP UMA-8 (RAW firmware) -> Python beamformer -> nRF5340 (USB audio)
-> Bluetooth LE Audio -> earbuds / hearing aids.

The nRF5340 runs the Ripple build of Nordic's nRF Audio app with
CONFIG_AUDIO_SOURCE_USB=y, so Windows sees it as a 48 kHz, 16-bit stereo sound card.
This script plays the beam into that sound card instead of Bluetooth headphones.

Typical use:
    python ripple_beamformer_nrf.py --list
    python ripple_beamformer_nrf.py --nrf-port COM7 --scan 10          # find hearing devices
    python ripple_beamformer_nrf.py --nrf-port COM7 --connect C0:11:22:33:44:5F 1
    python ripple_beamformer_nrf.py                                     # nRF already streaming

--nrf-port is a 3.3 V USB-serial adapter on the DK's P1.10 (nRF TX) / P1.11 (nRF RX),
speaking the text protocol in firmware/ripple-control-protocol.md. It's optional: the
ESP32 + phone app can do the connecting instead.
"""
import argparse
import sys
import threading
import time

import numpy as np
import sounddevice as sd

SAMPLE_RATE = 48000           # UMA-8 RAW and nRF USB audio both run at 48 kHz only
IN_CHANNELS = 8               # UMA-8 RAW mode: 7 MEMS mics + 1 spare PDM input
OUT_CHANNELS = 2              # nRF USB audio is stereo; same mono beam on L and R
BLOCK_SIZE = 256              # hop size; the FFT is twice this
DTYPE = "float32"
NRF_NAME = "nrf"              # part of the nRF's sound-card name (case-insensitive)

# --- UMA-8 array geometry ---------------------------------------------------
# 1 centre mic + 6 mics on a 43 mm ring (hexagon), looking down from the top.
# Front = away from the USB cable = 12 o'clock = the beam direction.
# Axes: x = front, y = left. Angles are degrees from front, positive to the left.
# Mic 1 is directly right; going clockwise in 60-degree steps gives mics 2-6,
# so the beam sits halfway between mic 5 (30 deg left) and mic 6 (30 deg right).
# Mic N is assumed to arrive on USB channel N; verify with --levels.
CENTER_CHANNEL = 0                   # mic 0, centre of the array
RING_MIC_ANGLES_DEG = {              # USB channel: angle of that mic
    1: -90.0,                        # 3 o'clock, directly right
    2: -150.0,                       # 5 o'clock, back right
    3: 150.0,                        # 7 o'clock, back left
    4: 90.0,                         # 9 o'clock, directly left
    5: 30.0,                         # 11 o'clock, front left
    6: -30.0,                        # 1 o'clock, front right
}
SPARE_CHANNEL = 7                    # spare PDM input, ignored
RING_RADIUS = 0.043                  # metres

LOOK_AZIMUTH_DEG = 0.0               # beam direction; 0 = front (+x)
SPEED_OF_SOUND = 343.0               # m/s
DIAGONAL_LOADING = 0.05              # higher = less hiss, wider beam
OUTPUT_GAIN = 8.0                    # RAW mode has no digital gain, so boost here
GAIN_SHIFT_BITS = 1                  # extra boost: each bit doubles the level (+6 dB)

# --- Clock-drift buffer (UMA-8 and nRF are two USB devices with two clocks) ---
FIFO_TARGET_MS = 20.0                # how much beam audio to keep queued for the nRF
FIFO_TOLERANCE_MS = 4.0              # start correcting once the fill drifts this far
FIFO_CAPACITY_MS = 500.0

statuses = []
beamformer = None


def device_arg(value):
    if value is None:                 # the option wasn't given at all
        return None                   # None tells sounddevice: use the default device
    return int(value) if value.isdigit() else value


# --- Beamformer ----------------------------------------------------------------
def mic_layout():
    """Return (channel indices, mic xy positions in metres) for the 7 mics."""
    ring_channels = list(RING_MIC_ANGLES_DEG)
    angles = np.radians(list(RING_MIC_ANGLES_DEG.values()))
    ring = RING_RADIUS * np.stack([np.cos(angles), np.sin(angles)], axis=1)
    positions = np.vstack([[0.0, 0.0], ring])
    channels = [CENTER_CHANNEL] + ring_channels
    return channels, positions


def steering_vectors(positions, azimuth_deg, freqs):
    """Phase of a plane wave from azimuth_deg at each mic, shape (F, M)."""
    az = np.radians(azimuth_deg)
    direction = np.array([np.cos(az), np.sin(az)])
    advance = positions @ direction / SPEED_OF_SOUND
    return np.exp(2j * np.pi * freqs[:, None] * advance[None, :])


def design_weights(positions, azimuth_deg, method, n_fft):
    """Per-frequency weights w, shape (F, M). Beam output is Y = w^H X."""
    freqs = np.fft.rfftfreq(n_fft, 1 / SAMPLE_RATE)
    d = steering_vectors(positions, azimuth_deg, freqs)
    m = len(positions)

    if method == "das":                       # delay-and-sum
        return d / m

    # Superdirective (MVDR against diffuse noise): narrower beam at low frequencies
    dist = np.linalg.norm(positions[:, None] - positions[None, :], axis=-1)
    w = np.empty_like(d)
    for k, f in enumerate(freqs):
        gamma = np.sinc(2 * f * dist / SPEED_OF_SOUND) + DIAGONAL_LOADING * np.eye(m)
        g_inv_d = np.linalg.solve(gamma, d[k])
        w[k] = g_inv_d / (d[k].conj() @ g_inv_d)
    return w


class StreamingBeamformer:
    """Overlap-add STFT beamformer: 7 mic channels in, 1 beam out."""

    def __init__(self, weights, hop):
        self.hop = hop
        self.n_fft = 2 * hop
        self.window = np.sqrt(np.hanning(self.n_fft + 1)[:-1]).astype(np.float32)
        self.w_h = weights.conj().astype(np.complex64)
        self.in_buf = np.zeros((self.n_fft, weights.shape[1]), np.float32)
        self.out_buf = np.zeros(self.n_fft, np.float32)

    def process(self, block):
        h = self.hop
        self.in_buf[:-h] = self.in_buf[h:]
        self.in_buf[-h:] = block

        spec = np.fft.rfft(self.in_buf * self.window[:, None], axis=0)
        beam = np.einsum("fm,fm->f", self.w_h, spec)
        frame = np.fft.irfft(beam, n=self.n_fft).astype(np.float32) * self.window

        self.out_buf += frame
        out = self.out_buf[:h].copy()
        self.out_buf[:-h] = self.out_buf[h:]
        self.out_buf[-h:] = 0.0
        return out


def print_beampattern(method):
    """Print the beam's response (dB) vs azimuth so you can see the cone width."""
    _, positions = mic_layout()
    n_fft = 2 * BLOCK_SIZE
    w = design_weights(positions, LOOK_AZIMUTH_DEG, method, n_fft)
    freqs = np.fft.rfftfreq(n_fft, 1 / SAMPLE_RATE)
    azimuths = np.arange(0, 181, 15)

    print(f"{method}: response in dB vs azimuth (degrees from front)\n")
    print("  freq  " + "".join(f"{a:>6}" for a in azimuths) + "   white-noise gain")
    for f in (250, 500, 1000, 2000, 4000, 8000):
        k = int(np.argmin(np.abs(freqs - f)))
        row = []
        for az in azimuths:
            d = steering_vectors(positions, LOOK_AZIMUTH_DEG + az, freqs[k:k + 1])[0]
            row.append(20 * np.log10(abs(w[k].conj() @ d) + 1e-12))
        wng = 10 * np.log10(1 / np.sum(abs(w[k]) ** 2))
        print(f"{freqs[k]:6.0f}  " + "".join(f"{r:6.1f}" for r in row) + f"   {wng:6.1f} dB")
    print("\nWhite-noise gain below 0 dB means mic self-noise is boosted;"
          "\nraise DIAGONAL_LOADING if the output hisses.")


# --- Drift-tolerant FIFO between the two sound cards ------------------------------
class DriftFifo:
    """Mono sample FIFO from the input callback to the output callback.

    The UMA-8 and the nRF run on independent clocks, so over minutes one side
    delivers slightly more samples than the other takes. Instead of letting the
    FIFO overflow or run dry (a click each time), the reader reads one sample more
    or less than it was asked for and stretches it to fit with linear
    interpolation: a ~0.4% pitch change for one block, which is inaudible.
    """

    def __init__(self, target, tolerance, capacity):
        self.buf = np.zeros(capacity, np.float32)
        self.cap = capacity
        self.target = target
        self.tol = tolerance
        self.r = 0                 # read index
        self.n = 0                 # samples queued
        self.primed = False
        self.lock = threading.Lock()
        self.overruns = 0
        self.underruns = 0
        self.stretched = 0         # blocks read with one sample fewer
        self.squeezed = 0          # blocks read with one sample more

    def write(self, x):
        with self.lock:
            k = len(x)
            if self.n + k > self.cap:           # reader stalled: drop the oldest audio
                drop = self.n + k - self.cap
                self.r = (self.r + drop) % self.cap
                self.n -= drop
                self.overruns += 1
            w = (self.r + self.n) % self.cap
            first = min(k, self.cap - w)
            self.buf[w:w + first] = x[:first]
            self.buf[:k - first] = x[first:]
            self.n += k

    def _take(self, k):
        idx = (self.r + np.arange(k)) % self.cap
        out = self.buf[idx]
        self.r = (self.r + k) % self.cap
        self.n -= k
        return out

    def read(self, frames):
        with self.lock:
            if not self.primed:
                if self.n < self.target:
                    return np.zeros(frames, np.float32)
                self.primed = True

            if self.n < frames + 1:             # ran dry: silence, then re-prime
                self.primed = False
                self.underruns += 1
                return np.zeros(frames, np.float32)

            take = frames
            if self.n > self.target + self.tol:
                take = frames + 1               # input clock fast: consume a bit more
                self.squeezed += 1
            elif self.n < self.target - self.tol:
                take = frames - 1               # input clock slow: consume a bit less
                self.stretched += 1

            chunk = self._take(take)
            if take == frames:
                return chunk
            pos = np.linspace(0.0, take - 1, frames)
            return np.interp(pos, np.arange(take), chunk).astype(np.float32)

    def fill_ms(self):
        return 1000.0 * self.n / SAMPLE_RATE


def ms(value):
    return int(round(value * SAMPLE_RATE / 1000.0))


# --- Audio callbacks -------------------------------------------------------------
def beam_block(indata):
    mics = indata[:, beamformer.channels]
    beam = beamformer.process(mics) * beamformer.gain
    np.clip(beam, -1.0, 1.0, out=beam)
    return beam


def duplex_callback(indata, outdata, frames, time_info, status):
    """Single-stream path, only for input and output on the same clock."""
    if status:
        statuses.append(status)
    if frames != BLOCK_SIZE:
        outdata.fill(0)
        return
    outdata[:] = beam_block(indata)[:, None]


def make_split_callbacks(fifo):
    def in_callback(indata, frames, time_info, status):
        if status:
            statuses.append(status)
        if frames != BLOCK_SIZE:
            return
        fifo.write(beam_block(indata))

    def out_callback(outdata, frames, time_info, status):
        if status:
            statuses.append(status)
        outdata[:] = fifo.read(frames)[:, None]

    return in_callback, out_callback


def show_levels(in_device_id):
    """Print live per-channel levels, to find the spare channel and map the mics."""
    print("\nPer-channel level in dBFS. Tap each mic to see which channel it is.")
    print("The spare channel stays silent. Press Ctrl+C to stop.\n")
    print("  ".join(f"ch{c:<5}" for c in range(IN_CHANNELS)))

    def callback(indata, frames, time_info, status):
        rms = np.sqrt(np.mean(indata ** 2, axis=0)) + 1e-12
        print("  ".join(f"{20 * np.log10(r):6.1f} " for r in rms), end="\r", flush=True)

    try:
        with sd.InputStream(device=in_device_id, samplerate=SAMPLE_RATE,
                            channels=IN_CHANNELS, dtype=DTYPE,
                            blocksize=SAMPLE_RATE // 10, callback=callback):
            while True:
                sd.sleep(1000)
    except KeyboardInterrupt:
        print("\nStopped.")


def find_nrf_output(in_device_id):
    """Find the nRF5340's USB sound card, preferring the input device's host API."""
    try:
        in_api = sd.query_devices(in_device_id, kind="input")["hostapi"]
    except Exception:
        in_api = None
    matches = [i for i, d in enumerate(sd.query_devices())
               if NRF_NAME in d["name"].lower() and d["max_output_channels"] >= OUT_CHANNELS]
    if not matches:
        return None
    same_api = [i for i in matches if sd.query_devices(i)["hostapi"] == in_api]
    return (same_api or matches)[0]


# --- nRF5340 control over serial (optional) ---------------------------------------
LINK_STATES = {0: "idle", 1: "scanning", 2: "connecting", 3: "connected",
               4: "STREAMING", 5: "error"}
ERRORS = {0: "", 1: "unknown command", 2: "bad arguments", 3: "busy",
          4: "timeout", 5: "Bluetooth error", 6: "not connected / link lost"}


class NrfLink:
    """Text-line link to the Ripple nRF firmware (see ripple-control-protocol.md)."""

    def __init__(self, port):
        import serial                      # pip install pyserial
        self.ser = serial.Serial(port, 115200, timeout=0.1)
        self.link_state = None
        self.scan_done = threading.Event()
        self.streaming = threading.Event()
        self.devices = {}
        self._stop = False
        self._thread = threading.Thread(target=self._reader, daemon=True)
        self._thread.start()

    def send(self, line):
        self.ser.write((line + "\n").encode("ascii"))

    def close(self):
        self._stop = True
        self._thread.join(timeout=1)
        self.ser.close()

    def _reader(self):
        pending = b""
        while not self._stop:
            pending += self.ser.read(256)
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                self._handle(raw.decode("ascii", "replace").strip())

    def _handle(self, line):
        if not line:
            return
        parts = line.split(" ", 6)
        kind = parts[0].upper()
        if kind == "DEV" and len(parts) >= 4:
            addr, typ, rssi = parts[1], parts[2], parts[3]
            name = line.split(" ", 4)[4] if len(parts) >= 5 else ""
            self.devices[(addr, typ)] = (rssi, name)
            print(f"  found  {addr} {typ}  rssi {rssi:>4}  {name}")
        elif kind == "SCANDONE":
            self.scan_done.set()
        elif kind == "STATE" and len(parts) >= 3:
            state, err = int(parts[1]), int(parts[2])
            name = line.split(" ", 6)[6] if len(parts) >= 7 else ""
            self.link_state = state
            msg = f"nRF: {LINK_STATES.get(state, state)}"
            if state >= 2 and len(parts) >= 4:
                msg += f"  {parts[3]} {name}"
            if err:
                msg += f"  ({ERRORS.get(err, err)})"
            print(msg)
            if state == 4:
                self.streaming.set()
            else:
                self.streaming.clear()
        elif kind == "READY":
            print("nRF: rebooted (READY)")
        elif kind.startswith("ERR"):
            print(f"nRF: {line}")
        # OK / PONG lines need no output


def run_scan(link, seconds):
    print(f"Scanning {seconds} s for LE Audio devices (put the aids in pairing mode)...")
    link.send(f"SCAN {seconds}")
    link.scan_done.wait(timeout=seconds + 5)
    if not link.devices:
        print("\nNothing found.")
        return
    print("\nConnect with one of:")
    for (addr, typ), (rssi, name) in link.devices.items():
        print(f"  --connect {addr} {typ}     # {name or '(no name)'}, rssi {rssi}")


# --- Main --------------------------------------------------------------------------
def main(args):
    global beamformer
    in_device_id = device_arg(args.in_device_id)
    out_device_id = device_arg(args.out_device_id)

    if out_device_id is None:
        out_device_id = find_nrf_output(in_device_id)
        if out_device_id is None:
            print(f"\nNo output device with '{NRF_NAME}' in its name. Is the nRF's own USB "
                  "port (not the debugger port) plugged in and running USB-audio firmware?"
                  "\nRun --list and pass --out-device-id.")
            return
    print(f"Output: {sd.query_devices(out_device_id)['name']}")

    try:
        sd.check_input_settings(device=in_device_id, channels=IN_CHANNELS,
                                dtype=DTYPE, samplerate=SAMPLE_RATE)
    except Exception as e:
        print(f"\nAudio error: {e}")
        print("Is the UMA-8 running the RAW firmware (micArray_vf_raw)?")
        return
    try:
        sd.check_output_settings(device=out_device_id, channels=OUT_CHANNELS,
                                 dtype=DTYPE, samplerate=SAMPLE_RATE)
    except Exception as e:
        print(f"\nAudio error: {e}")
        print("The nRF's USB audio accepts only 48 kHz stereo.")
        return

    link = None
    if args.nrf_port:
        link = NrfLink(args.nrf_port)
        link.send("STATUS")
        if args.scan is not None:
            try:
                run_scan(link, args.scan)
            finally:
                link.close()
            return
        if args.connect:
            addr, typ = args.connect
            print(f"Connecting to {addr} ({'random' if typ == '1' else 'public'})...")
            link.send(f"CONNECT {addr} {typ}")

    channels, positions = mic_layout()
    weights = design_weights(positions, LOOK_AZIMUTH_DEG, args.method, 2 * BLOCK_SIZE)
    beamformer = StreamingBeamformer(weights, BLOCK_SIZE)
    beamformer.channels = channels
    beamformer.gain = np.float32(OUTPUT_GAIN * 2.0 ** args.gain_shift)

    print(f"\nStarting {args.method} beamformer (7 mics -> nRF5340 -> LE Audio).")
    print(f"Output gain: x{beamformer.gain:g} ({20 * np.log10(beamformer.gain):.1f} dB)")
    print("Audio plays once the nRF reports STREAMING. Press Ctrl+C to stop.\n")

    fifo = None
    try:
        if args.duplex:
            with sd.Stream(device=(in_device_id, out_device_id), samplerate=SAMPLE_RATE,
                           blocksize=BLOCK_SIZE, channels=(IN_CHANNELS, OUT_CHANNELS),
                           dtype=DTYPE, latency="low", callback=duplex_callback):
                while True:
                    sd.sleep(1000)
        else:
            fifo = DriftFifo(ms(FIFO_TARGET_MS), ms(FIFO_TOLERANCE_MS), ms(FIFO_CAPACITY_MS))
            in_cb, out_cb = make_split_callbacks(fifo)
            with sd.InputStream(device=in_device_id, samplerate=SAMPLE_RATE,
                                blocksize=BLOCK_SIZE, channels=IN_CHANNELS, dtype=DTYPE,
                                latency="low", callback=in_cb), \
                 sd.OutputStream(device=out_device_id, samplerate=SAMPLE_RATE,
                                 channels=OUT_CHANNELS, dtype=DTYPE, latency="low",
                                 callback=out_cb):
                while True:
                    sd.sleep(1000)
                    if args.verbose:
                        print(f"fifo {fifo.fill_ms():5.1f} ms  "
                              f"+{fifo.squeezed} -{fifo.stretched}  "
                              f"under {fifo.underruns}  over {fifo.overruns}   ",
                              end="\r", flush=True)

    except KeyboardInterrupt:
        print("\nStopped.")
    except Exception as e:
        print(f"\nAudio error: {e}")
        if args.duplex:
            print("Two different sound cards often can't share one stream; drop --duplex.")
    finally:
        if fifo is not None:
            print(f"Drift corrections: {fifo.squeezed} faster, {fifo.stretched} slower; "
                  f"underruns {fifo.underruns}, overruns {fifo.overruns}")
        if statuses:
            print("\nAccumulated Audio Statuses")
            for status in statuses:
                print(f"Audio Status: {status}")
        if link:
            if args.connect and args.disconnect_on_exit:
                link.send("DISCONNECT")
                time.sleep(0.3)
            link.close()

def arg_parse():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--list", action="store_true", help="list audio devices and exit")
    p.add_argument("--in-device-id", help="UMA-8 input device number or name")
    p.add_argument("--out-device-id",
                   help=f"output device number or name (default: first device named '{NRF_NAME}')")
    p.add_argument("--method", choices=["superdirective", "das"], default="superdirective",
                   help="beamformer design (default: superdirective)")
    p.add_argument("--gain-shift", type=int, default=GAIN_SHIFT_BITS,
                   help=f"boost by N bits, +6 dB each; negative is quieter (default: {GAIN_SHIFT_BITS})")
    p.add_argument("--levels", action="store_true",
                   help="show live per-channel input levels and exit")
    p.add_argument("--pattern", action="store_true",
                   help="print the beam pattern for this array and exit")
    p.add_argument("--duplex", action="store_true",
                   help="old single-stream path (no drift handling); for testing only")
    p.add_argument("--verbose", action="store_true", help="show FIFO fill and drift corrections")
    p.add_argument("--nrf-port", help="serial port of the nRF control UART, e.g. COM7")
    p.add_argument("--scan", type=int, metavar="SEC",
                   help="with --nrf-port: scan for LE Audio devices, print them and exit")
    p.add_argument("--connect", nargs=2, metavar=("ADDR", "TYPE"),
                   help="with --nrf-port: connect to ADDR (AA:BB:..) type 0=public 1=random")
    p.add_argument("--disconnect-on-exit", action="store_true",
                   help="with --connect: send DISCONNECT when the script stops")
    args = p.parse_args()

    if (args.scan is not None or args.connect) and not args.nrf_port:
        p.error("--scan and --connect need --nrf-port")

    if args.list:
        print(sd.query_devices())
        sys.exit()

    if args.pattern:
        print_beampattern(args.method)
        sys.exit()

    if args.levels:
        show_levels(device_arg(args.in_device_id))
        sys.exit()

    return args



if __name__ == "__main__":
    main(arg_parse())