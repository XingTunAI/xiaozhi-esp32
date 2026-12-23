#pragma once
#include <cstddef>
#include <cstdint>

namespace VoiceLabPcmLayout {
constexpr size_t SamplesPerChannel(size_t values, unsigned channels) {
    return channels == 1 || channels == 2 || channels == 4 ? values / channels : 0;
}
constexpr uint8_t PacketFlags(unsigned channels) {
    return channels == 4 ? 0x04 : channels == 2 ? 0x01 : 0x00;
}
// In-place forward compaction preserves signed PCM and never mixes the slots.
constexpr void SelectLeft(int16_t* pcm, size_t values) {
    for (size_t i = 0; i < values / 2; ++i) pcm[i] = pcm[2 * i];
}
}  // namespace VoiceLabPcmLayout
