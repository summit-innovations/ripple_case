"""
beam_stream.py: start/stop wrapper around the UMA-8 beamformer.

The DSP (array geometry, superdirective FIR design, overlap-save beamformer, limiter,
drift FIFO) lives in ripple_beamformer_nrf.py. What this adds is that streaming doesn't
block:

    beam = BeamStream(in_device=22, out_device=None)   # None = auto-detect the nRF5340 output
    beam.check()        # validate the sound cards once, at startup
    beam.start()        # opens the UMA-8 input and nRF output streams, returns at once
    ...
    beam.stop()         # closes them

The audio runs on sounddevice's own threads; the state machine only calls start()/stop().

health() (printed with --verbose and at stop) also reports problems that quietly ruin a
beam: input overflows (dropped mic audio), output limiting, and mic channels that are
silent or identical (wrong channel format on the UMA-8).

When a stream dies on its own (device reset by the OS, USB glitch), dead_stream() says
which one and why, and restart() reopens both so the LE Audio link can stay up.
Exceptions inside the audio callbacks are caught and counted instead of killing the
stream; the first traceback of each kind is kept and printed at stop().
"""
import time
import traceback

import numpy as np
import sounddevice as sd

import ripple_beamformer_nrf as rb


class BeamStreamError(RuntimeError):
    pass


class _InputMonitor:
    """Cheap per-channel statistics, updated in the input callback."""

    def __init__(self, n_ch):
        self.energy = np.zeros(n_ch)
        self.diff = np.zeros(n_ch)            # energy of (channel - centre mic)
        self.blocks = 0
        self.overflows = 0

    def update(self, mics):
        x = mics.astype(np.float64)
        self.energy += np.sum(x * x, axis=0)
        self.diff += np.sum((x - x[:, :1]) ** 2, axis=0)
        self.blocks += 1

    def problems(self):
        if self.blocks < 50:
            return ""
        e = self.energy
        ref = np.median(e[e > 0]) if np.any(e > 0) else 0.0
        out = []
        silent = [i for i, v in enumerate(e) if v < ref * 1e-4]
        if silent:
            out.append(f"silent mic(s) {silent}")
        same = [i for i in range(1, len(e)) if self.diff[i] < 1e-6 * max(e[i], 1e-30)]
        if same:
            out.append(f"mic(s) {same} identical to the centre mic (check the UMA-8's "
                       "channel format: 8 channels, 48 kHz)")
        if ref > 0 and not silent:
            lv = 10 * np.log10(e / ref)
            if lv.max() - lv.min() > 6:
                out.append(f"mic levels spread {lv.max() - lv.min():.1f} dB (run --calibrate)")
        return "; ".join(out)


class _CallbackErrors:
    """Exceptions caught in the audio callbacks. Counted on the audio thread; the first
    traceback per stream is kept and logged later from the state machine's thread."""

    def __init__(self):
        self.count = {"in": 0, "out": 0}
        self.first = {"in": None, "out": None}

    def record(self, which):
        self.count[which] += 1
        if self.first[which] is None:
            self.first[which] = traceback.format_exc()

    def summary(self):
        return ", ".join(f"{k} {v}" for k, v in self.count.items() if v)


class BeamStream:
    IN_NAME = "UMA-8 input"
    OUT_NAME = "nRF output"

    def __init__(self, in_device=None, out_device=None, method="superdirective",
                 gain_shift=rb.GAIN_SHIFT_BITS, log=print, wng_min_db=None):
        self.in_device = rb.device_arg(in_device) if isinstance(in_device, str) else in_device
        self.out_device = rb.device_arg(out_device) if isinstance(out_device, str) else out_device
        self.method = method
        self.gain = np.float32(rb.OUTPUT_GAIN * 2.0 ** gain_shift)
        self.log = log
        self.wng_min_db = rb.WNG_MIN_DB if wng_min_db is None else wng_min_db
        self.channels, positions = rb.mic_layout()
        self.mic_gains = rb.load_mic_gains(quiet=True)
        self.filters = rb.design_filters(positions, rb.LOOK_AZIMUTH_DEG, method, self.mic_gains,
                                         wng_min_db=self.wng_min_db)
        self._in = self._out = None
        self.fifo = None
        self.limiter = None
        self.monitor = None
        self.errors = None
        self.statuses = []
        self._stopping = False             # True while stop() closes the streams on purpose
        self._ended = []                   # (stream name, monotonic time) of unexpected ends
        self._started_at = 0.0
        self.restarts = 0                  # restart() calls since the last start()

    # ------------------------------------------------------------------ setup --
    @staticmethod
    def _busy_hint(e) -> str:
        """Linux: a sound server (PipeWire/PulseAudio) holding the card is the usual cause."""
        msg = str(e).lower()
        if not rb.IS_WINDOWS and ("busy" in msg or "unavailable" in msg):
            return (" The card is in use by another program, usually PipeWire on Raspberry Pi "
                    "OS Desktop: see README (Raspberry Pi) or use Raspberry Pi OS Lite.")
        return ""

    def check(self):
        """Find and validate both sound cards. Raises BeamStreamError with a hint."""
        if self.in_device is None:
            self.in_device = rb.find_uma8_input()
            if self.in_device is None:
                raise BeamStreamError(
                    "Could not auto-detect the UMA-8 (8-channel input). Is it plugged in and "
                    "running the RAW firmware? Pass --in-device-id (see --list).")
        if self.out_device is None:
            self.out_device = rb.find_nrf_output(self.in_device)
            if self.out_device is None:
                raise BeamStreamError(
                    "No nRF5340 USB audio output found. Plug in the nRF5340 DK's J3 (nRF USB) "
                    "port, or pass --out-device-id (see --list).")
        try:
            sd.check_input_settings(device=self.in_device, channels=rb.IN_CHANNELS,
                                    dtype=rb.DTYPE, samplerate=rb.SAMPLE_RATE)
        except Exception as e:
            raise BeamStreamError(f"UMA-8 input: {e}. Is it running the RAW firmware?"
                                  + self._busy_hint(e)) from e
        try:
            sd.check_output_settings(device=self.out_device, channels=rb.OUT_CHANNELS,
                                     dtype=rb.DTYPE, samplerate=rb.SAMPLE_RATE)
        except Exception as e:
            raise BeamStreamError(f"nRF output: {e}. It accepts only 48 kHz stereo."
                                  + self._busy_hint(e)) from e
        in_info = sd.query_devices(self.in_device, 'input')
        api = sd.query_hostapis(in_info["hostapi"])["name"]
        self.log(f"Audio: in = {in_info['name']} ({api}), "
                 f"out = {sd.query_devices(self.out_device)['name']}")
        if rb.IS_WINDOWS and "wasapi" not in api.lower():
            self.log("Audio: warning: the UMA-8 is not opened through WASAPI. MME/DirectSound "
                     "can remix its 8 channels; pass the WASAPI device number (see --list).")
        if not rb.IS_WINDOWS and "(hw:" not in in_info["name"]:
            self.log("Audio: warning: the UMA-8 is not opened as a raw ALSA (hw:) device. "
                     "default/pulse/pipewire can remix its 8 channels; pass the hw device "
                     "number (see --list).")
        cal = "calibrated" if np.any(self.mic_gains != 1.0) else "NOT calibrated (--calibrate)"
        self.log(f"Audio: {self.method}, {rb.FIR_TAPS}-tap FIRs, WNG floor {self.wng_min_db:g} dB, "
                 f"mic gains {cal}")

    # -------------------------------------------------------------- streaming --
    @property
    def running(self) -> bool:
        """True while both streams are open and active (False if a device vanished)."""
        return (self._in is not None and self._out is not None and
                self._in.active and self._out.active)

    def dead_stream(self) -> str:
        """Which stream stopped on its own, and how long after start. '' if none."""
        dead = []
        if self._in is not None and not self._in.active:
            dead.append(self.IN_NAME)
        if self._out is not None and not self._out.active:
            dead.append(self.OUT_NAME)
        if not dead and self._ended:
            dead = [name for name, _ in self._ended]
        if not dead:
            return ""
        s = " + ".join(dead)
        if self._ended:
            s += f" ended {self._ended[0][1] - self._started_at:.1f} s after start"
        if self.errors is not None and self.errors.summary():
            s += f"; callback errors: {self.errors.summary()}"
        return s

    def _on_finished(self, name):
        """finished_callback: runs on PortAudio's thread when a stream stops."""
        def cb():
            if not self._stopping:           # stop() closing it is expected; anything else isn't
                self._ended.append((name, time.monotonic()))
        return cb

    def start(self):
        if self._in is not None:
            return
        self.restarts = 0
        self._open()

    def restart(self):
        """Close and reopen both streams (after one died). Raises BeamStreamError."""
        why = self.dead_stream() or "unknown"
        self.stop()
        self.restarts += 1
        self.log(f"Audio: restarting ({why}), attempt {self.restarts}")
        self._open()

    def _open(self):
        bf = rb.StreamingBeamformer(self.filters, rb.BLOCK_SIZE)
        fifo = rb.DriftFifo(rb.ms(rb.FIFO_TARGET_MS), rb.ms(rb.FIFO_TOLERANCE_MS),
                            rb.ms(rb.FIFO_CAPACITY_MS))
        limiter = rb.Limiter()
        monitor = _InputMonitor(len(self.channels))
        errors = _CallbackErrors()
        channels, gain, statuses = self.channels, self.gain, self.statuses

        def in_cb(indata, frames, time_info, status):
            if status:
                statuses.append(status)
                if status.input_overflow:
                    monitor.overflows += 1
            try:
                mics = indata[:, channels]
                monitor.update(mics)
                beam = bf.process(mics) * gain            # any frame count is fine
                fifo.write(limiter.process(beam))
            except Exception:                              # noqa: BLE001
                errors.record("in")                        # drop this block, keep streaming

        def out_cb(outdata, frames, time_info, status):
            if status:
                statuses.append(status)
            try:
                outdata[:] = fifo.read(frames)[:, None]
            except Exception:                              # noqa: BLE001
                errors.record("out")
                outdata.fill(0)                            # silence, keep streaming

        self._ended = []
        self._stopping = False
        try:
            self._in = sd.InputStream(device=self.in_device, samplerate=rb.SAMPLE_RATE,
                                      blocksize=rb.BLOCK_SIZE, channels=rb.IN_CHANNELS,
                                      dtype=rb.DTYPE, latency=rb.LATENCY, callback=in_cb,
                                      finished_callback=self._on_finished(self.IN_NAME))
            self._out = sd.OutputStream(device=self.out_device, samplerate=rb.SAMPLE_RATE,
                                        channels=rb.OUT_CHANNELS, dtype=rb.DTYPE,
                                        latency=rb.LATENCY, callback=out_cb,
                                        finished_callback=self._on_finished(self.OUT_NAME))
            self.fifo, self.limiter, self.monitor, self.errors = fifo, limiter, monitor, errors
            self._out.start()          # output first: it plays silence until the FIFO fills
            self._in.start()
        except Exception as e:
            self.stop()
            raise BeamStreamError(f"Could not start audio: {e}") from e
        self._started_at = time.monotonic()
        self.log(f"Audio: {self.method} beamformer streaming "
                 f"(gain x{float(self.gain):g}, {20 * np.log10(self.gain):.1f} dB)")

    def stop(self):
        was_running = self._in is not None or self._out is not None
        self._stopping = True
        for s in (self._in, self._out):
            if s is not None:
                try:
                    s.stop()
                    s.close()
                except Exception:      # noqa: BLE001  (device may already be gone)
                    pass
        self._in = self._out = None
        if was_running:
            self.log("Audio: stopped" + (f" ({self.health()})" if self.fifo else ""))
        if self.statuses:
            self.log(f"Audio: {len(self.statuses)} xrun/status flags, last: {self.statuses[-1]}")
            self.statuses.clear()
        if self.errors is not None and self.errors.summary():
            self.log(f"Audio: callback exceptions ({self.errors.summary()})")
            for which, tb in self.errors.first.items():
                if tb:
                    self.log(f"Audio: first {which} callback exception:\n{tb}")
            self.errors = _CallbackErrors()

    def health(self) -> str:
        f = self.fifo
        if f is None:
            return ""
        s = (f"fifo {f.fill_ms():5.1f} ms (avg {f.avg_ms():4.1f}), "
             f"drift +{f.squeezed}/-{f.stretched}, "
             f"under {f.underruns}, over {f.overruns}")
        if self.monitor is not None:
            s += f", in-overflow {self.monitor.overflows}"
            p = self.monitor.problems()
            if p:
                s += f", PROBLEM: {p}"
        if self.limiter is not None and self.monitor is not None and self.monitor.blocks:
            pct = 100.0 * self.limiter.active_blocks / self.monitor.blocks
            s += f", limiting {pct:.1f}%"
        if self.errors is not None and self.errors.summary():
            s += f", cb-errors {self.errors.summary()}"
        return s