#include "state_machine.h"

RippleSM sm(pipeline);

const char *RippleSM::name(State s) {
    switch (s) {
        case State::Init:      return "INIT";
        case State::Idle:      return "IDLE";
        case State::Streaming: return "STREAMING";
    }
    return "?";
}

void RippleSM::begin() {
    enter(State::Init);
    handle(Event::InitDone);
}

bool RippleSM::handle(Event e) {
    switch (state_) {
        case State::Init:
            if (e == Event::InitDone) { enter(State::Idle); return true; }
            break;
        case State::Idle:
            if (e == Event::Start)    { enter(State::Streaming); return true; }
            break;
        case State::Streaming:
            if (e == Event::Stop)     { enter(State::Idle); return true; }
            break;
    }
    return false;   // event not valid in this state: ignore
}

// Entry actions: everything a state needs happens here, in one place.
void RippleSM::enter(State s) {
    state_ = s;
    switch (s) {
        case State::Init:
            pipe_.begin();      // clocks up, output silent
            break;
        case State::Idle:
            pipe_.stop();       // nRF gets silence, clocks keep running
            break;
        case State::Streaming:
            pipe_.start();      // beamform and send to the nRF5340
            break;
    }
}
