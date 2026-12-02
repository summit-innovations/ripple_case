#pragma once
#include <Arduino.h>
#include "audio/audio_pipeline.h"

// Teensy application state machine.
//
//   power on
//      |
//      v
//   [INIT] --pipeline.begin() done--> [IDLE] --START--> [STREAMING]
//                                       ^                    |
//                                       +-------STOP---------+
//
// INIT:      audio memory, I2S1 (mics) and I2S2 (to nRF) clocks, pull-downs.
// IDLE:      clocks run so the nRF5340 stays locked; mics are read (PEAKS works)
//            but nothing is beamformed and the nRF receives silence.
// STREAMING: mics -> beamformer -> I2S2 -> nRF5340.
//
// Only commands change state; START while streaming or STOP while idle is a no-op.
class RippleSM {
public:
    enum class State : uint8_t { Init, Idle, Streaming };
    enum class Event : uint8_t { InitDone, Start, Stop };

    explicit RippleSM(AudioPipeline &pipe) : pipe_(pipe) {}

    // Runs INIT and moves to IDLE. Call once from setup().
    void begin();

    // Feed an event. Returns true if it caused a state change.
    bool handle(Event e);

    State state() const { return state_; }
    static const char *name(State s);

private:
    void enter(State s);

    AudioPipeline &pipe_;
    State state_ = State::Init;
};

extern RippleSM sm;
