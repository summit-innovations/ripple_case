#pragma once
#include <Arduino.h>
#include "audio/audio_pipeline.h"

// Line-based text protocol with the ESP32-S3 over Serial1 (newline-terminated).
// The same commands work from the USB serial monitor.
// Commands:
//   START | STOP         state machine IDLE -> STREAMING / STREAMING -> IDLE
//                        -> "OK STATE STREAMING", "OK STATE IDLE" ("(unchanged)" if no-op)
//   MODE BEAM | MODE OMNI | MODE MUTE
//   GAIN <dB>            output gain, -40..+20
//   STATUS               -> "STATUS state=STREAMING mode=BEAM gain=0.0 cpu=23.1 cpumax=25.0 mem=12 latency_ms=4.0"
//   PEAKS                -> peak level per mic since last PEAKS (0..1), for wiring checks
//   PING                 -> "PONG"
// Every command is answered with "OK ...", a data line, or "ERR <reason>".
class Esp32Link {
public:
    Esp32Link(HardwareSerial &port, AudioPipeline &pipe) : port_(port), pipe_(pipe), beam_(pipe.beam()) {}
    void begin(uint32_t baud) { port_.begin(baud); }
    void poll();

    // Same parser, for commands typed into the USB serial monitor while testing.
    void handleLine(char *line, Print &reply);

private:
    HardwareSerial &port_;
    AudioPipeline &pipe_;
    Beamformer &beam_;
    char buf_[64];
    uint8_t len_ = 0;
};
