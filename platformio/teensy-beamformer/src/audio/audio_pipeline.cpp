#include "audio_pipeline.h"
#include <Audio.h>
#include "config.h"

// ------------------------------------------------------------ Audio graph --
// Teensy is the I2S clock master on both ports for now (Option 1 in the
// design summary); the nRF5340 DK runs its I2S as slave.
static AudioInputI2SOct micIn;      // SAI1: 4 data lines, 8 channels
static Beamformer       beamformer; // 7 in, 1 out
static AudioOutputI2S2  toNrf;      // SAI2: L + R

// Mic m (zero-based) arrives on channel MIC_CHANNEL[m] and feeds beamformer input m.
static AudioConnection mic1(micIn, MIC_CHANNEL[0], beamformer, 0);
static AudioConnection mic2(micIn, MIC_CHANNEL[1], beamformer, 1);
static AudioConnection mic3(micIn, MIC_CHANNEL[2], beamformer, 2);
static AudioConnection mic4(micIn, MIC_CHANNEL[3], beamformer, 3);
static AudioConnection mic5(micIn, MIC_CHANNEL[4], beamformer, 4);
static AudioConnection mic6(micIn, MIC_CHANNEL[5], beamformer, 5);
static AudioConnection mic7(micIn, MIC_CHANNEL[6], beamformer, 6);
static AudioConnection outL(beamformer, 0, toNrf, 0);   // same mono beam
static AudioConnection outR(beamformer, 0, toNrf, 1);   // on both channels

AudioPipeline pipeline;

// 100k pull-downs on the shared mic data lines. Only the pad settings change,
// so the pins stay routed to SAI1 (pinMode() would switch them to GPIO).
static void enableMicDataPulldowns() {
    const uint32_t PD_100K = IOMUXC_PAD_PKE | IOMUXC_PAD_PUE | IOMUXC_PAD_PUS(0) | IOMUXC_PAD_HYS;
    CORE_PIN8_PADCONFIG  = PD_100K;   // mics 3, 4
    CORE_PIN6_PADCONFIG  = PD_100K;   // mics 1, 2
    CORE_PIN9_PADCONFIG  = PD_100K;   // mics 5, 6
    CORE_PIN32_PADCONFIG = PD_100K;   // mic 7
}

void AudioPipeline::begin() {
    // Blocks in flight: 8 mic channels + output, double-buffered, plus slack.
    AudioMemory(40);
    enableMicDataPulldowns();
    beamformer.setStreaming(false);          // clocks run, output silent
    beamformer.setGainDb(OUTPUT_GAIN_DB_DEFAULT);
    AudioProcessorUsageMaxReset();
    AudioMemoryUsageMaxReset();
}

void AudioPipeline::start()            { beamformer.setStreaming(true); }
void AudioPipeline::stop()             { beamformer.setStreaming(false); }
bool AudioPipeline::streaming() const  { return beamformer.streaming(); }
Beamformer &AudioPipeline::beam()      { return beamformer; }

float AudioPipeline::latencyMs() {
    const float block = 1000.0f * AUDIO_BLOCK_SAMPLES / AUDIO_SAMPLE_RATE_EXACT;
    const float fir   = 1000.0f * (BEAM_TAPS / 2) / AUDIO_SAMPLE_RATE_EXACT;
    return 2.0f * block + fir;   // one block in, one block out, FIR group delay
}
