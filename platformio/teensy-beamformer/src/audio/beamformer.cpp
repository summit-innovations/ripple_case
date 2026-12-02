#include "beamformer.h"
#include <math.h>
#include <string.h>

Beamformer::Beamformer() : AudioStream(NUM_MICS, inputQueue_) {
    memset(hist_, 0, sizeof(hist_));
    // Reverse the taps so y[n] = sum_k coef[k] * x[n + k] walks forward in memory.
    for (int m = 0; m < NUM_MICS; m++)
        for (int k = 0; k < BEAM_TAPS; k++)
            coef_[m][k] = beam_fir[m][BEAM_TAPS - 1 - k] * MIC_GAIN[m];
}

void Beamformer::setGainDb(float db) {
    gainDb_ = db;
    gain_ = powf(10.0f, db / 20.0f);
}

void Beamformer::readAndResetPeaks(float out[NUM_MICS]) {
    for (int m = 0; m < NUM_MICS; m++) { out[m] = peak_[m]; peak_[m] = 0.0f; }
}

void Beamformer::update() {
    audio_block_t *in[NUM_MICS];
    for (int m = 0; m < NUM_MICS; m++) in[m] = receiveReadOnly(m);

    // Load each mic's new block into the end of its history (silence if missing).
    constexpr float SCALE = 1.0f / 32768.0f;
    for (int m = 0; m < NUM_MICS; m++) {
        float *dst = &hist_[m][BEAM_TAPS - 1];
        float pk = peak_[m];
        if (in[m]) {
            for (int n = 0; n < AUDIO_BLOCK_SAMPLES; n++) {
                float s = in[m]->data[n] * SCALE;
                dst[n] = s;
                float a = fabsf(s);
                if (a > pk) pk = a;
            }
        } else {
            memset(dst, 0, AUDIO_BLOCK_SAMPLES * sizeof(float));
        }
        peak_[m] = pk;
    }

    if (!streaming_) {
        // Keep the history current so start() has no blip, then output nothing.
        for (int m = 0; m < NUM_MICS; m++)
            memmove(hist_[m], &hist_[m][AUDIO_BLOCK_SAMPLES], (BEAM_TAPS - 1) * sizeof(float));
        for (int m = 0; m < NUM_MICS; m++) if (in[m]) release(in[m]);
        return;
    }

    const Mode mode = mode_;
    float y[AUDIO_BLOCK_SAMPLES];

    if (mode == BEAM) {
        memset(y, 0, sizeof(y));
        for (int m = 0; m < NUM_MICS; m++) {
            const float *c = coef_[m];
            const float *x = hist_[m];
            for (int n = 0; n < AUDIO_BLOCK_SAMPLES; n++) {
                const float *xn = x + n;
                float acc0 = 0.f, acc1 = 0.f, acc2 = 0.f, acc3 = 0.f;
                for (int k = 0; k < BEAM_TAPS; k += 4) {   // TAPS is a multiple of 4
                    acc0 += c[k]     * xn[k];
                    acc1 += c[k + 1] * xn[k + 1];
                    acc2 += c[k + 2] * xn[k + 2];
                    acc3 += c[k + 3] * xn[k + 3];
                }
                y[n] += (acc0 + acc1) + (acc2 + acc3);
            }
        }
    } else if (mode == OMNI) {
        // Delay the omni mic by TAPS/2 so switching modes keeps the same latency.
        const float *x = &hist_[OMNI_MIC][BEAM_TAPS / 2];
        for (int n = 0; n < AUDIO_BLOCK_SAMPLES; n++) y[n] = x[n] * MIC_GAIN[OMNI_MIC];
    } else {
        memset(y, 0, sizeof(y));
    }

    // Slide history: keep the last TAPS-1 samples for the next block.
    for (int m = 0; m < NUM_MICS; m++)
        memmove(hist_[m], &hist_[m][AUDIO_BLOCK_SAMPLES], (BEAM_TAPS - 1) * sizeof(float));

    for (int m = 0; m < NUM_MICS; m++) if (in[m]) release(in[m]);

    audio_block_t *out = allocate();
    if (!out) return;
    const float g = gain_ * 32767.0f;
    for (int n = 0; n < AUDIO_BLOCK_SAMPLES; n++) {
        float v = y[n] * g;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        out->data[n] = (int16_t)lrintf(v);
    }
    transmit(out, 0);
    release(out);
}
