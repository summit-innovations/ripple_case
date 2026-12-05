"""
beam_stream.py: start/stop wrapper around the UMA-8 beamformer.

The DSP (array geometry, superdirective weights, STFT beamformer, drift FIFO) is reused
from ripple_beamformer_nrf.py unchanged. What's new is that streaming no longer blocks:

    beam = BeamStream(in_device=22, out_device=None)   # None = find "Headphones (nRF5340"
    beam.check()        # validate the sound cards once, at startup
    beam.start()        # opens the UMA-8 input and nRF output streams, returns at once
    ...
    beam.stop()         # closes them

The audio runs on sounddevice's own threads; the state machine only calls start()/stop().
"""
import numpy as np
import sounddevice as sd

import ripple_beamformer_nrf as rb


class BeamStreamError(RuntimeError):
    pass


class BeamStream:
    def __init__(self, in_device=None, out_device=None, method="superdirective",
                 gain_shift=rb.GAIN_SHIFT_BITS, log=print):
        self.in_device = rb.device_arg(in_device) if isinstance(in_device, str) else in_device
        self.out_device = rb.device_arg(out_device) if isinstance(out_device, str) else out_device
        self.method = method
        self.gain = np.float32(rb.OUTPUT_GAIN * 2.0 ** gain_shift)
        self.log = log
        self.channels, positions = rb.mic_layout()
        self.weights = rb.design_weights(positions, rb.LOOK_AZIMUTH_DEG, method,
                                         2 * rb.BLOCK_SIZE)
        self._in = self._out = None
        self.fifo = None
        self.statuses = []

    # ------------------------------------------------------------------ setup --
    def check(self):
        """Find and validate both sound cards. Raises BeamStreamError with a hint."""
        if self.out_device is None:
            self.out_device = rb.find_nrf_output(self.in_device)
            if self.out_device is None:
                raise BeamStreamError(
                    f"No output named '{rb.NRF_NAME}'. Plug in the nRF5340 DK's J3 (nRF USB) "
                    "port, or pass --out-device-id (see --list).")
        try:
            sd.check_input_settings(device=self.in_device, channels=rb.IN_CHANNELS,
                                    dtype=rb.DTYPE, samplerate=rb.SAMPLE_RATE)
        except Exception as e:
            raise BeamStreamError(f"UMA-8 input: {e}. Is it running the RAW firmware?") from e
        try:
            sd.check_output_settings(device=self.out_device, channels=rb.OUT_CHANNELS,
                                     dtype=rb.DTYPE, samplerate=rb.SAMPLE_RATE)
        except Exception as e:
            raise BeamStreamError(f"nRF output: {e}. It accepts only 48 kHz stereo.") from e
        self.log(f"Audio: in = {sd.query_devices(self.in_device, 'input')['name']}, "
                 f"out = {sd.query_devices(self.out_device)['name']}")

    # -------------------------------------------------------------- streaming --
    @property
    def running(self) -> bool:
        """True while both streams are open and active (False if a device vanished)."""
        return (self._in is not None and self._out is not None and
                self._in.active and self._out.active)

    def start(self):
        if self._in is not None:
            return
        bf = rb.StreamingBeamformer(self.weights, rb.BLOCK_SIZE)
        fifo = rb.DriftFifo(rb.ms(rb.FIFO_TARGET_MS), rb.ms(rb.FIFO_TOLERANCE_MS),
                            rb.ms(rb.FIFO_CAPACITY_MS))
        channels, gain, statuses = self.channels, self.gain, self.statuses

        def in_cb(indata, frames, time_info, status):
            if status:
                statuses.append(status)
            if frames != rb.BLOCK_SIZE:
                return
            beam = bf.process(indata[:, channels]) * gain
            np.clip(beam, -1.0, 1.0, out=beam)
            fifo.write(beam)

        def out_cb(outdata, frames, time_info, status):
            if status:
                statuses.append(status)
            outdata[:] = fifo.read(frames)[:, None]

        try:
            self._in = sd.InputStream(device=self.in_device, samplerate=rb.SAMPLE_RATE,
                                      blocksize=rb.BLOCK_SIZE, channels=rb.IN_CHANNELS,
                                      dtype=rb.DTYPE, latency="low", callback=in_cb)
            self._out = sd.OutputStream(device=self.out_device, samplerate=rb.SAMPLE_RATE,
                                        channels=rb.OUT_CHANNELS, dtype=rb.DTYPE,
                                        latency="low", callback=out_cb)
            self.fifo = fifo
            self._out.start()          # output first: it plays silence until the FIFO fills
            self._in.start()
        except Exception as e:
            self.stop()
            raise BeamStreamError(f"Could not start audio: {e}") from e
        self.log(f"Audio: {self.method} beamformer streaming "
                 f"(gain x{float(self.gain):g}, {20 * np.log10(self.gain):.1f} dB)")

    def stop(self):
        was_running = self._in is not None or self._out is not None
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

    def health(self) -> str:
        f = self.fifo
        if f is None:
            return ""
        return (f"fifo {f.fill_ms():5.1f} ms, drift +{f.squeezed}/-{f.stretched}, "
                f"under {f.underruns}, over {f.overruns}")