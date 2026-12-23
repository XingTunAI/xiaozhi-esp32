#include "voice_lab_pcm_layout.h"
using namespace VoiceLabPcmLayout;
// One second has the same timestamp advance in mono and stereo.
static_assert(SamplesPerChannel(16000, 1) == 16000);
static_assert(SamplesPerChannel(32000, 2) == 16000);
static_assert(SamplesPerChannel(640, 2) == 320);
static_assert(SamplesPerChannel(1280, 4) == 320);
static_assert(PacketFlags(1) == 0 && PacketFlags(2) == 1 && PacketFlags(4) == 4);
constexpr bool PreserveLeftWithoutMixing() {
    int16_t pcm[] = {-32768, 32767, -1, 1234, 0, -4321, 32767, -32768};
    SelectLeft(pcm, 8);
    return pcm[0] == -32768 && pcm[1] == -1 && pcm[2] == 0 && pcm[3] == 32767;
}
static_assert(PreserveLeftWithoutMixing());
constexpr bool DurationAcrossBatches() {
    size_t samples = 0;
    for (int n = 0; n < 3000; ++n) samples += SamplesPerChannel(640, 2);
    return samples == 60 * 16000;
}
static_assert(DurationAcrossBatches());
