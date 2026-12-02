#pragma once
#include <Arduino.h>
#include "audio/beamformer.h"

// The full audio path in one object:
//
//   7 x INMP441 --I2S1 (pins 8/6/9/32, BCLK 21, WS 20)--> Beamformer
//       --I2S2 (BCLK2 pin 4, LRCLK2 pin 3, OUT2 pin 2)--> nRF5340 DK
//
// Usage:
//   pipeline.begin();   // once, in setup(): clocks, buffers, pull-downs
//   pipeline.start();   // raw mics -> beamform -> stream to the nRF
//   pipeline.stop();    // output goes to silence
//
// The I2S clocks run from begin() onward, even while stopped, so the nRF5340
// stays locked to BCLK/LRCLK and start()/stop() take effect within one
// 0.67 ms audio block with no glitches or re-sync.
class AudioPipeline {
public:
    void begin();
    void start();
    void stop();
    bool streaming() const;

    Beamformer &beam();

    // Rough end-to-end figure for this board: input DMA + FIR delay + output DMA.
    static float latencyMs();
};

extern AudioPipeline pipeline;
