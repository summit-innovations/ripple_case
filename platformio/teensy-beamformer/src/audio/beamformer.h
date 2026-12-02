#pragma once
#include <Arduino.h>
#include <AudioStream.h>
#include "config.h"
#include "beam_weights.h"

static_assert(BEAM_NUM_MICS == NUM_MICS, "beam_weights.h was designed for a different mic count");

// Filter-and-sum superdirective beamformer.
// Input i = mic i+1 (main.cpp wires channels through MIC_CHANNEL), output 0 = beam.
// Each mic goes through its own FIR from beam_weights.h; the outputs are summed.
class Beamformer : public AudioStream {
public:
    enum Mode : uint8_t { BEAM = 0, OMNI = 1, MUTE = 2 };

    Beamformer();
    void update() override;          // audio interrupt, every AUDIO_BLOCK_SAMPLES

    // Safe to call from loop(): single-word writes.
    // Streaming off: mics are still read (peaks keep updating) but no FIR
    // work is done and no block is sent, so the I2S output carries zeros.
    void setStreaming(bool on)    { streaming_ = on; }
    bool streaming() const        { return streaming_; }
    void setMode(Mode m)          { mode_ = m; }
    Mode mode() const             { return mode_; }
    void setGainDb(float db);
    float gainDb() const          { return gainDb_; }

    // Peak input level per mic (0..1) since the last call; for wiring checks.
    void readAndResetPeaks(float out[NUM_MICS]);

private:
    audio_block_t *inputQueue_[NUM_MICS];

    // History per mic: TAPS-1 old samples followed by the new block, so the
    // FIR inner loop runs over a straight array with no wrap-around.
    static constexpr int HIST = BEAM_TAPS - 1 + AUDIO_BLOCK_SAMPLES;
    float hist_[NUM_MICS][HIST];
    float coef_[NUM_MICS][BEAM_TAPS];      // time-reversed copies of beam_fir

    volatile bool  streaming_ = false;
    volatile Mode  mode_ = BEAM;
    volatile float gain_ = 1.0f;
    float          gainDb_ = 0.0f;
    volatile float peak_[NUM_MICS] = {};
};
