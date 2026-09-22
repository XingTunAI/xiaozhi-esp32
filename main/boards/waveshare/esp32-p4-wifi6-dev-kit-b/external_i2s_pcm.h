#pragma once
#include <cstdint>

// Signed, MSB-aligned PCM in a 32-bit I2S slot. No gain or channel mixing.
namespace ExternalI2sPcm {
constexpr int16_t ToPcm16(int32_t word) {
    const uint32_t high = static_cast<uint32_t>(word) >> 16;
    return static_cast<int16_t>(high < 32768 ? static_cast<int32_t>(high)
                                             : static_cast<int32_t>(high) - 65536);
}
}  // namespace ExternalI2sPcm
