#include "esp32_link.h"
#include "app/state_machine.h"
#include <Audio.h>
#include <string.h>
#include <stdlib.h>

static const char *modeName(Beamformer::Mode m) {
    switch (m) {
        case Beamformer::BEAM: return "BEAM";
        case Beamformer::OMNI: return "OMNI";
        default:               return "MUTE";
    }
}

void Esp32Link::poll() {
    while (port_.available()) {
        char c = (char)port_.read();
        if (c == '\r') continue;
        if (c == '\n') {
            buf_[len_] = '\0';
            if (len_) handleLine(buf_, port_);
            len_ = 0;
        } else if (len_ < sizeof(buf_) - 1) {
            buf_[len_++] = c;
        } else {
            len_ = 0;                       // overlong line: drop it
            port_.println("ERR too long");
        }
    }
}

void Esp32Link::handleLine(char *line, Print &reply) {
    char *cmd = strtok(line, " ");
    char *arg = strtok(nullptr, " ");
    if (!cmd) return;
    for (char *p = cmd; *p; p++) *p = toupper(*p);

    if (!strcmp(cmd, "PING")) {
        reply.println("PONG");
    } else if (!strcmp(cmd, "START") || !strcmp(cmd, "STOP")) {
        // Streaming is owned by the state machine; the link only forwards events.
        const bool start = !strcmp(cmd, "START");
        const bool changed = sm.handle(start ? RippleSM::Event::Start : RippleSM::Event::Stop);
        reply.printf("OK STATE %s%s\n", RippleSM::name(sm.state()), changed ? "" : " (unchanged)");
    } else if (!strcmp(cmd, "PEAKS")) {
        float pk[NUM_MICS];
        beam_.readAndResetPeaks(pk);
        reply.print("PEAKS");
        for (int m = 0; m < NUM_MICS; m++) reply.printf(" %.3f", pk[m]);
        reply.println();
    } else if (!strcmp(cmd, "MODE") && arg) {
        for (char *p = arg; *p; p++) *p = toupper(*p);
        if      (!strcmp(arg, "BEAM")) beam_.setMode(Beamformer::BEAM);
        else if (!strcmp(arg, "OMNI")) beam_.setMode(Beamformer::OMNI);
        else if (!strcmp(arg, "MUTE")) beam_.setMode(Beamformer::MUTE);
        else { reply.println("ERR mode"); return; }
        reply.printf("OK MODE %s\n", modeName(beam_.mode()));
    } else if (!strcmp(cmd, "GAIN") && arg) {
        float db = atof(arg);
        if (db < -40.0f || db > 20.0f) { reply.println("ERR range -40..20"); return; }
        beam_.setGainDb(db);
        reply.printf("OK GAIN %.1f\n", db);
    } else if (!strcmp(cmd, "STATUS")) {
        reply.printf("STATUS state=%s mode=%s gain=%.1f cpu=%.1f cpumax=%.1f mem=%d latency_ms=%.2f\n",
                     RippleSM::name(sm.state()), modeName(beam_.mode()), beam_.gainDb(),
                     AudioProcessorUsage(), AudioProcessorUsageMax(), AudioMemoryUsageMax(),
                     AudioPipeline::latencyMs());
    } else {
        reply.println("ERR unknown");
    }
}
