"""
Ripple demo: miniDSP UMA-8 (RAW firmware) -> Python beamformer -> nRF5340 (USB audio)
-> Bluetooth LE Audio -> earbuds / hearing aids.

The nRF5340 runs the Ripple build of Nordic's nRF Audio app with
CONFIG_AUDIO_SOURCE_USB=y, so the host (Raspberry Pi / Linux, or Windows) sees it as a
48 kHz, 16-bit stereo sound card. This script plays the beam into that sound card.

Typical use:
    python ripple_beamformer_nrf.py --list
    python ripple_beamformer_nrf.py --calibrate 20                      # once per array
    python ripple_beamformer_nrf.py --pattern                           # check the design
    python ripple_beamformer_nrf.py --nrf-port /dev/ttyACM0 --scan 10  # find hearing devices
    python ripple_beamformer_nrf.py --nrf-port /dev/ttyACM0 --connect C0:11:22:33:44:5F 1
    python ripple_beamformer_nrf.py                                     # nRF already streaming

--nrf-port is the nRF's Ripple control serial port (Linux /dev/ttyACM*, Windows COMx;
`python nrf_link.py` finds it), speaking the text protocol in
firmware/ripple-control-protocol.md. It's optional: ripple_app.py normally does the
connecting.

The UMA-8 input is auto-detected (8 input channels; the ALSA hw device on Linux, the WASAPI
device on Windows). Pass --in-device-id if --list shows more than one candidate.

Beamformer (rev 2026-12-07)
---------------------------
Filter-and-sum with one FIR per mic, run by exact overlap-save FFT convolution.
The previous version multiplied 512-point STFT frames by per-bin weights (circular
convolution, 94 Hz bins) with one fixed diagonal loading. In simulation it reached
most of its design; this version adds ~1 dB of diffuse-noise rejection at 250 Hz-2 kHz
and ~3 dB better side rejection at 250-500 Hz, at the same latency. Now:
  * Weights are designed on a fine grid (DESIGN_NFFT) and truncated to FIR_TAPS taps.
  * Diagonal loading is chosen per frequency to hold the white-noise gain at
    WNG_MIN_DB (instead of one fixed loading value for every frequency).
  * Per-mic gain trims from --calibrate are folded into the filters.
  * A high-pass at HPF_HZ removes rumble the superdirective beam would amplify.
  * A peak limiter replaces hard clipping after the +24 dB output gain.
Latency is unchanged: FIR_TAPS/2 = 256 samples (5.3 ms) of group delay, against the
256-sample framing delay of the old 512-point STFT.
"""
import argparse
import json
import os
import sys
import threading
import time

import numpy as np
import sounddevice as sd

SAMPLE_RATE = 48000           # UMA-8 RAW and nRF USB audio both run at 48 kHz only
IN_CHANNELS = 8               # UMA-8 RAW mode: 7 MEMS mics + 1 spare PDM input
OUT_CHANNELS = 2              # nRF USB audio is stereo; same mono beam on L and R
BLOCK_SIZE = 256              # hop size (samples per audio callback)
DTYPE = "float32"
LATENCY = "low"               # PortAudio latency; try 0.02 (seconds) if a Pi reports xruns
IS_WINDOWS = sys.platform == "win32"
NRF_NAME = "headphones (nrf5340"  # Windows: the nRF output that feeds LE Audio (not "Headset")
NRF_LINUX_NAME = "nrf5340"        # Linux/ALSA: "nRF5340 USB Audio: USB Audio (hw:N,M)"
UMA8_NAMES = ("uma", "minidsp", "micarray", "mic array")   # auto-detect the UMA-8 by name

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

# --- Beamformer design ---------------------------------------------------------
WNG_MIN_DB = -6.0        # robustness floor. Lower = narrower low-frequency beam but more
                         # hiss and more sensitivity to mic mismatch. Delay-and-sum = +8.5 dB.
FIR_TAPS = 512           # per-mic filter length; group delay FIR_TAPS/2 samples (5.3 ms)
OLS_NFFT = 1024          # overlap-save FFT size; needs FIR_TAPS <= OLS_NFFT - BLOCK_SIZE + 1
DESIGN_NFFT = 4096       # design grid (11.7 Hz), windowed down to FIR_TAPS
HPF_HZ = 120.0           # high-pass corner: raised-cosine ramp from HPF_HZ/2 to HPF_HZ
MIC_GAINS_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "uma8_mic_gains.json")

# --- Output level ----------------------------------------------------------------
OUTPUT_GAIN = 8.0                    # RAW mode has no digital gain, so boost here
GAIN_SHIFT_BITS = 1                  # extra boost: each bit doubles the level (+6 dB)
LIMITER_CEILING = 0.89               # -1 dBFS
LIMITER_RELEASE_MS = 150.0

# --- Clock-drift buffer (UMA-8 and nRF are two USB devices with two clocks) ---
FIFO_TARGET_MS = 30.0                # how much beam audio to keep queued for the nRF
                                     # (the OS delivers audio in bursts; the fill swings
                                     # +-15 ms around its average, so 20 ms ran dry)
FIFO_TOLERANCE_MS = 4.0              # start correcting once the averaged fill is this far off
FIFO_SMOOTHING_S = 1.0               # corrections act on the fill averaged over ~this long
FIFO_MAX_CORRECTION_PPM = 500.0      # at most this much speed-up/slow-down; real clock
                                     # mismatch between two USB devices is < ~100 ppm
FIFO_CAPACITY_MS = 500.0

statuses = []
beamformer = None


def device_arg(value):
    if value is None:                 # the option wasn't given at all
        return None                   # None tells sounddevice: use the default device
    return int(value) if value.isdigit() else value


# --- Array model -------------------------------------------------------------------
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
    return np.exp(2j * np.pi * np.atleast_1d(freqs)[:, None] * advance[None, :])


def diffuse_coherence(positions, f):
    """Spherically isotropic noise: Gamma_ij = sinc(2 f d_ij / c)."""
    dist = np.linalg.norm(positions[:, None] - positions[None, :], axis=-1)
    return np.sinc(2.0 * f * dist / SPEED_OF_SOUND)


def _mvdr(gamma, d, mu):
    a = np.linalg.solve(gamma + mu * np.eye(len(d)), d)
    return a / (d.conj() @ a)


def _wng_db(w, d):
    return 10 * np.log10(abs(w.conj() @ d) ** 2 / np.real(w.conj() @ w))


def design_weights(positions, azimuth_deg, method, n_fft=DESIGN_NFFT, wng_min_db=None):
    """Per-frequency weights w, shape (F, M), on an n_fft grid. Beam output is Y = w^H X.

    superdirective: MVDR against diffuse noise, with the diagonal loading raised per
    frequency (bisection) just enough to keep the white-noise gain >= wng_min_db.
    """
    wng_min_db = WNG_MIN_DB if wng_min_db is None else wng_min_db
    freqs = np.fft.rfftfreq(n_fft, 1 / SAMPLE_RATE)
    d = steering_vectors(positions, azimuth_deg, freqs)
    m = len(positions)
    if method == "das":                       # delay-and-sum
        return d / m
    if method == "omni":                      # centre mic only: A/B reference, same latency
        w = np.zeros_like(d)
        w[:, 0] = 1.0
        return w

    w = np.empty_like(d)
    for k, f in enumerate(freqs):
        dk = d[k]
        if f == 0.0:
            w[k] = dk / m
            continue
        gamma = diffuse_coherence(positions, f)
        wk = _mvdr(gamma, dk, 1e-8)
        if _wng_db(wk, dk) < wng_min_db:
            lo, hi = 1e-8, 1e3                # WNG rises monotonically with loading
            for _ in range(50):
                mid = np.sqrt(lo * hi)
                if _wng_db(_mvdr(gamma, dk, mid), dk) < wng_min_db:
                    lo = mid
                else:
                    hi = mid
            wk = _mvdr(gamma, dk, hi)
        w[k] = wk
    return w


def _highpass_response(freqs):
    lo = HPF_HZ / 2
    t = np.clip((freqs - lo) / (HPF_HZ - lo), 0.0, 1.0)
    return 0.5 - 0.5 * np.cos(np.pi * t)


def load_mic_gains(path=MIC_GAINS_FILE, quiet=False):
    """Per-mic linear gain trims (7,), in mic_layout() order. 1.0 if not calibrated."""
    try:
        with open(path) as fh:
            g = np.asarray(json.load(fh)["gains"], dtype=float)
        if g.shape != (len(RING_MIC_ANGLES_DEG) + 1,):
            raise ValueError("wrong number of gains")
        return g
    except FileNotFoundError:
        if not quiet:
            print("Mic gains: not calibrated (run --calibrate for a sharper beam)")
    except Exception as e:                    # noqa: BLE001
        print(f"Mic gains: ignoring {path}: {e}")
    return np.ones(len(RING_MIC_ANGLES_DEG) + 1)


def design_filters(positions, azimuth_deg, method, mic_gains=None, taps=FIR_TAPS,
                   wng_min_db=None):
    """One causal FIR per mic, shape (M, taps), with gain trims and high-pass folded in."""
    w = design_weights(positions, azimuth_deg, method, DESIGN_NFFT, wng_min_db)
    freqs = np.fft.rfftfreq(DESIGN_NFFT, 1 / SAMPLE_RATE)
    delay = taps // 2
    H = (w.conj() * _highpass_response(freqs)[:, None]
         * np.exp(-2j * np.pi * freqs * delay / SAMPLE_RATE)[:, None])
    h_long = np.fft.irfft(H, n=DESIGN_NFFT, axis=0)           # (DESIGN_NFFT, M)
    win = np.hanning(taps + 2)[1:-1]                          # no zero end taps
    h = (h_long[:taps] * win[:, None]).T                      # (M, taps)
    if mic_gains is not None:
        h = h * np.asarray(mic_gains)[:, None]
    return h.astype(np.float32)


def filter_response(filters, freqs):
    """Frequency response of each FIR, shape (F, M). Beam = sum_m Hm(f) Xm(f)."""
    n = np.arange(filters.shape[1])
    return np.exp(-2j * np.pi * np.asarray(freqs)[:, None] * n[None, :] / SAMPLE_RATE) @ filters.T


# --- Streaming ---------------------------------------------------------------------
class StreamingBeamformer:
    """Filter-and-sum by overlap-save FFT convolution: 7 mic channels in, 1 beam out.

    Exact linear convolution with the FIRs (no circular wrap, no analysis/synthesis
    windows). Any input length is accepted: samples are buffered internally and
    output comes out in hop-sized pieces, so the output may be shorter or longer than
    the input on a given call but the totals match.
    """

    def __init__(self, filters, hop=BLOCK_SIZE, n_fft=OLS_NFFT):
        m, taps = filters.shape
        if taps > n_fft - hop + 1:
            raise ValueError(f"FIR_TAPS {taps} too long for n_fft {n_fft} and hop {hop}")
        self.hop = hop
        self.n_fft = n_fft
        self.H = np.fft.rfft(filters, n=n_fft, axis=1).T.astype(np.complex64)   # (F, M)
        self.in_buf = np.zeros((n_fft, m), np.float32)
        self.pending = np.zeros((0, m), np.float32)

    def _hop(self, block):
        h = self.hop
        self.in_buf[:-h] = self.in_buf[h:]
        self.in_buf[-h:] = block
        X = np.fft.rfft(self.in_buf, axis=0)
        Y = np.einsum("fm,fm->f", self.H, X)
        return np.fft.irfft(Y, n=self.n_fft)[-h:].astype(np.float32)

    def process(self, block):
        block = np.asarray(block, np.float32)
        if len(block) == self.hop and len(self.pending) == 0:
            return self._hop(block)                  # the normal case: no copies
        self.pending = np.concatenate([self.pending, block])
        out = []
        while len(self.pending) >= self.hop:
            out.append(self._hop(self.pending[:self.hop]))
            self.pending = self.pending[self.hop:]
        return np.concatenate(out) if out else np.zeros(0, np.float32)


class Limiter:
    """Block peak limiter: instant attack, exponential release, gain ramped within a block."""

    def __init__(self, ceiling=LIMITER_CEILING, release_ms=LIMITER_RELEASE_MS,
                 fs=SAMPLE_RATE, hop=BLOCK_SIZE):
        self.ceiling = ceiling
        self.release = np.exp(-hop / (release_ms * 1e-3 * fs))
        self.g = 1.0
        self.active_blocks = 0

    def process(self, x):
        if len(x) == 0:
            return x
        peak = float(np.max(np.abs(x)))
        target = 1.0 if peak <= self.ceiling else self.ceiling / peak
        if target < self.g:
            new = target                             # attack: reach it within this block
            self.active_blocks += 1
        else:
            new = target + (self.g - target) * self.release
        ramp = np.linspace(self.g, new, len(x), dtype=np.float32)
        self.g = new
        y = x * np.minimum(ramp, np.float32(max(target, new)))
        np.clip(y, -1.0, 1.0, out=y)
        return y


def make_beamformer(method="superdirective", quiet=False):
    """Channels, filters and a ready StreamingBeamformer for the configured array."""
    channels, positions = mic_layout()
    gains = load_mic_gains(quiet=quiet)
    filters = design_filters(positions, LOOK_AZIMUTH_DEG, method, gains)
    return channels, filters, StreamingBeamformer(filters, BLOCK_SIZE)


def print_beampattern(method):
    """Print the realised FIR beam's response (dB) vs azimuth, DI and WNG."""
    _, positions = mic_layout()
    filters = design_filters(positions, LOOK_AZIMUTH_DEG, method)
    azimuths = np.arange(0, 181, 15)
    freqs = [125, 250, 500, 1000, 2000, 4000, 8000]
    Hf = filter_response(filters, freqs)                      # (F, M)

    print(f"{method}: realised {FIR_TAPS}-tap filters, WNG floor {WNG_MIN_DB:g} dB\n")
    print("  freq  " + "".join(f"{a:>6}" for a in azimuths) + "     DI    WNG")
    for i, f in enumerate(freqs):
        w = Hf[i].conj()                                      # back to w^H x form
        d0 = steering_vectors(positions, LOOK_AZIMUTH_DEG, [f])[0]
        on = abs(w.conj() @ d0)
        row = []
        for az in azimuths:
            d = steering_vectors(positions, LOOK_AZIMUTH_DEG + az, [f])[0]
            row.append(20 * np.log10(abs(w.conj() @ d) / on + 1e-12))
        gam = diffuse_coherence(positions, f)
        di = 10 * np.log10(on ** 2 / np.real(w.conj() @ gam @ w))
        wng = 10 * np.log10(on ** 2 / np.real(w.conj() @ w))
        print(f"{f:6.0f}  " + "".join(f"{r:6.1f}" for r in row) + f"  {di:5.1f}  {wng:5.1f}")
    print("\nColumns are relative to the look direction. DI = directivity index against "
          "diffuse noise;\nWNG below 0 dB means mic self-noise is boosted. Raise WNG_MIN_DB "
          "(--wng) if the output hisses.")


# --- Mic gain calibration -------------------------------------------------------------
def calibrate(in_device_id, seconds, path=MIC_GAINS_FILE):
    """Measure each mic's level in ambient room sound and save gain trims.

    In a roughly diffuse sound field (room tone, HVAC, or pink noise played from a
    speaker a few metres away and NOT pointed at the array) every mic should read the
    same level, so the trims are median_rms / rms per mic, measured 250 Hz - 4 kHz.
    """
    channels, _ = mic_layout()
    print(f"Calibrating for {seconds} s. Keep the room's sound steady, don't touch or "
          "talk near the array.")
    rec = sd.rec(int(seconds * SAMPLE_RATE), samplerate=SAMPLE_RATE, channels=IN_CHANNELS,
                 dtype=DTYPE, device=in_device_id)
    sd.wait()
    x = rec[SAMPLE_RATE // 2:, channels].astype(np.float64)   # skip the first 0.5 s
    X = np.fft.rfft(x - x.mean(axis=0), axis=0)
    f = np.fft.rfftfreq(len(x), 1 / SAMPLE_RATE)
    band = (f >= 250) & (f <= 4000)
    rms = np.sqrt(np.sum(abs(X[band]) ** 2, axis=0))
    if np.any(rms <= 0):
        print("A mic channel is silent; check --levels. Nothing saved.")
        return
    level_db = 20 * np.log10(rms / np.median(rms))
    gains = np.median(rms) / rms
    for ch, lv, g in zip(channels, level_db, gains):
        flag = "   <-- check this mic" if abs(lv) > 3 else ""
        print(f"  ch{ch}: {lv:+5.2f} dB  trim x{g:.3f}{flag}")
    spread = level_db.max() - level_db.min()
    if spread < 0.05:
        print("All channels identical; is the sound card reporting one mic copied 7 times?")
    with open(path, "w") as fh:
        json.dump({"gains": gains.round(4).tolist(), "channels": channels,
                   "measured": time.strftime("%Y-%m-%d %H:%M"), "band_hz": [250, 4000]},
                  fh, indent=2)
    print(f"Saved {path} (spread {spread:.2f} dB). Used automatically from now on.")


# --- Drift-tolerant FIFO between the two sound cards ------------------------------
class DriftFifo:
    """Mono sample FIFO from the input callback to the output callback.

    The UMA-8 and the nRF run on independent clocks, so over minutes one side
    delivers slightly more samples than the other takes. Instead of letting the
    FIFO overflow or run dry (a click each time), the reader reads one sample more
    or less than it was asked for and stretches it to fit with linear
    interpolation: a ~0.2% pitch change for one block, which is inaudible.

    The fill seen by one read is noisy: the OS hands audio over in bursts, so it
    swings by 10-15 ms whatever the clocks do. Corrections therefore act on the fill
    averaged over ~1 s (measured mid-read, so the output block size doesn't bias it),
    and are spaced out to at most max_ppm. Reacting to the raw fill instead trimmed
    samples ~20x faster than any real drift until the FIFO ran dry (an underrun
    every 5-10 s).
    """

    def __init__(self, target, tolerance, capacity, smoothing_s=FIFO_SMOOTHING_S,
                 max_ppm=FIFO_MAX_CORRECTION_PPM):
        self.buf = np.zeros(capacity, np.float32)
        self.cap = capacity
        self.target = target
        self.tol = tolerance
        self.tau = smoothing_s * SAMPLE_RATE          # averaging time constant, samples
        self.spacing = int(round(1e6 / max_ppm))      # min samples between corrections
        self.r = 0                 # read index
        self.n = 0                 # samples queued
        self.avg = 0.0             # averaged fill, samples
        self.since_corr = 0        # samples read since the last correction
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
                self.avg = float(self.n)
                self.since_corr = 0

            if self.n < frames + 1:             # ran dry: silence, then re-prime
                self.primed = False
                self.underruns += 1
                return np.zeros(frames, np.float32)

            level = self.n - frames / 2.0       # fill halfway through this read
            self.avg += min(1.0, frames / self.tau) * (level - self.avg)
            self.since_corr += frames

            take = frames
            if self.since_corr >= self.spacing:
                if self.avg > self.target + self.tol:
                    take = frames + 1           # input clock fast: consume a bit more
                    self.squeezed += 1
                    self.since_corr = 0
                elif self.avg < self.target - self.tol:
                    take = frames - 1           # input clock slow: consume a bit less
                    self.stretched += 1
                    self.since_corr = 0

            chunk = self._take(take)
            if take == frames:
                return chunk
            pos = np.linspace(0.0, take - 1, frames)
            return np.interp(pos, np.arange(take), chunk).astype(np.float32)

    def fill_ms(self):
        return 1000.0 * self.n / SAMPLE_RATE

    def avg_ms(self):
        """Averaged fill, the value the corrections act on."""
        return 1000.0 * self.avg / SAMPLE_RATE


def ms(value):
    return int(round(value * SAMPLE_RATE / 1000.0))


# --- Audio callbacks -------------------------------------------------------------
def beam_block(indata):
    beam = beamformer.process(indata[:, beamformer.channels]) * beamformer.gain
    return beamformer.limiter.process(beam)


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


def _is_alsa_hw(dev) -> bool:
    """Linux: a raw ALSA hardware device ("... (hw:2,0)"), not default/pulse/pipewire/dmix.
    Only hw devices pass the UMA-8's 8 channels through untouched."""
    return "(hw:" in dev["name"]


def find_nrf_output(in_device_id):
    """Find the nRF5340's USB sound card output that feeds LE Audio.

    The firmware registers two USB audio functions on the one device: "headset" (in + out)
    and "headphones" (out only). The gateway build streams from the headphones one.
    Windows names it "Headphones (nRF5340 USB Audio)". Linux (ALSA) names both
    "nRF5340 USB Audio: USB Audio (hw:N,M)", so there the output-only one is picked.
    """
    devices = sd.query_devices()
    if IS_WINDOWS:
        matches = [i for i, d in enumerate(devices)
                   if NRF_NAME in d["name"].lower() and d["max_output_channels"] >= OUT_CHANNELS]
        try:
            in_api = sd.query_devices(in_device_id, kind="input")["hostapi"]
        except Exception:
            in_api = None
        same_api = [i for i in matches if devices[i]["hostapi"] == in_api]
        return (same_api or matches or [None])[0]

    matches = [i for i, d in enumerate(devices)
               if NRF_LINUX_NAME in d["name"].lower() and _is_alsa_hw(d)
               and d["max_output_channels"] >= OUT_CHANNELS]
    out_only = [i for i in matches if devices[i]["max_input_channels"] == 0]
    return (out_only or matches or [None])[0]


def find_uma8_input():
    """Find the UMA-8 (8 input channels). Windows: the WASAPI device; Linux: the ALSA hw
    device. None if there's no unambiguous candidate (then pass --in-device-id)."""
    devices = sd.query_devices()
    apis = sd.query_hostapis()

    def usable(d):
        if d["max_input_channels"] < IN_CHANNELS or NRF_LINUX_NAME in d["name"].lower():
            return False
        if IS_WINDOWS:
            return "wasapi" in apis[d["hostapi"]]["name"].lower()
        return _is_alsa_hw(d)

    cands = [i for i, d in enumerate(devices) if usable(d)]
    named = [i for i in cands if any(k in devices[i]["name"].lower() for k in UMA8_NAMES)]
    if len(named) == 1:
        return named[0]
    if not named and len(cands) == 1:
        return cands[0]
    return None


def resolve_input(value):
    """--in-device-id if given, else the auto-detected UMA-8 (None if not found)."""
    dev = device_arg(value)
    return find_uma8_input() if dev is None else dev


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
    in_device_id = resolve_input(args.in_device_id)
    out_device_id = device_arg(args.out_device_id)
    if in_device_id is None:
        print("\nCould not auto-detect the UMA-8. Run --list and pass --in-device-id.")
        return

    if out_device_id is None:
        out_device_id = find_nrf_output(in_device_id)
        if out_device_id is None:
            print("\nNo nRF5340 USB audio output found. Is the nRF's own USB "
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

    channels, _, beamformer = make_beamformer(args.method)
    beamformer.channels = channels
    beamformer.gain = np.float32(OUTPUT_GAIN * 2.0 ** args.gain_shift)
    beamformer.limiter = Limiter()

    print(f"\nStarting {args.method} beamformer (7 mics -> nRF5340 -> LE Audio).")
    print(f"Output gain: x{beamformer.gain:g} ({20 * np.log10(beamformer.gain):.1f} dB)")
    print("Audio plays once the nRF reports STREAMING. Press Ctrl+C to stop.\n")

    fifo = None
    try:
        if args.duplex:
            with sd.Stream(device=(in_device_id, out_device_id), samplerate=SAMPLE_RATE,
                           blocksize=BLOCK_SIZE, channels=(IN_CHANNELS, OUT_CHANNELS),
                           dtype=DTYPE, latency=LATENCY, callback=duplex_callback):
                while True:
                    sd.sleep(1000)
        else:
            fifo = DriftFifo(ms(FIFO_TARGET_MS), ms(FIFO_TOLERANCE_MS), ms(FIFO_CAPACITY_MS))
            in_cb, out_cb = make_split_callbacks(fifo)
            with sd.InputStream(device=in_device_id, samplerate=SAMPLE_RATE,
                                blocksize=BLOCK_SIZE, channels=IN_CHANNELS, dtype=DTYPE,
                                latency=LATENCY, callback=in_cb), \
                 sd.OutputStream(device=out_device_id, samplerate=SAMPLE_RATE,
                                 channels=OUT_CHANNELS, dtype=DTYPE, latency=LATENCY,
                                 callback=out_cb):
                while True:
                    sd.sleep(1000)
                    if args.verbose:
                        print(f"fifo {fifo.fill_ms():5.1f} ms  "
                              f"+{fifo.squeezed} -{fifo.stretched}  "
                              f"under {fifo.underruns}  over {fifo.overruns}  "
                              f"limiting {beamformer.limiter.active_blocks}   ",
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


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--list", action="store_true", help="list audio devices and exit")
    p.add_argument("--in-device-id", help="UMA-8 input device number or name")
    p.add_argument("--out-device-id",
                   help="output device number or name (default: the nRF5340 headphones output)")
    p.add_argument("--method", choices=["superdirective", "das", "omni"], default="superdirective",
                   help="beamformer design (default: superdirective); omni = centre mic "
                        "only, for A/B listening through the same chain")
    p.add_argument("--wng", type=float, metavar="DB",
                   help=f"white-noise-gain floor in dB (default {WNG_MIN_DB:g}); "
                        "higher = less hiss, wider low-frequency beam")
    p.add_argument("--gain-shift", type=int, default=GAIN_SHIFT_BITS,
                   help=f"boost by N bits, +6 dB each; negative is quieter (default: {GAIN_SHIFT_BITS})")
    p.add_argument("--levels", action="store_true",
                   help="show live per-channel input levels and exit")
    p.add_argument("--calibrate", type=float, metavar="SEC",
                   help="measure per-mic gain trims in steady room sound for SEC s, save, exit")
    p.add_argument("--pattern", action="store_true",
                   help="print the beam pattern for this array and exit")
    p.add_argument("--duplex", action="store_true",
                   help="old single-stream path (no drift handling); for testing only")
    p.add_argument("--verbose", action="store_true", help="show FIFO fill and drift corrections")
    p.add_argument("--nrf-port", help="serial port of the nRF control link, e.g. /dev/ttyACM0")
    p.add_argument("--scan", type=int, metavar="SEC",
                   help="with --nrf-port: scan for LE Audio devices, print them and exit")
    p.add_argument("--connect", nargs=2, metavar=("ADDR", "TYPE"),
                   help="with --nrf-port: connect to ADDR (AA:BB:..) type 0=public 1=random")
    p.add_argument("--disconnect-on-exit", action="store_true",
                   help="with --connect: send DISCONNECT when the script stops")
    args = p.parse_args()

    if args.wng is not None:
        WNG_MIN_DB = args.wng

    if (args.scan is not None or args.connect) and not args.nrf_port:
        p.error("--scan and --connect need --nrf-port")

    if args.list:
        print(sd.query_devices())
        sys.exit()

    if args.pattern:
        print_beampattern(args.method)
        sys.exit()

    if args.levels:
        show_levels(resolve_input(args.in_device_id))
        sys.exit()

    if args.calibrate:
        calibrate(resolve_input(args.in_device_id), args.calibrate)
        sys.exit()

    main(args)