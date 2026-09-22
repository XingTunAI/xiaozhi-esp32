#include "boards/waveshare/esp32-p4-wifi6-dev-kit-b/external_i2s_pcm.h"
#include <limits>

using ExternalI2sPcm::ToPcm16;
static_assert(ToPcm16(0) == 0);
static_assert(ToPcm16(std::numeric_limits<int32_t>::max()) == 32767);
static_assert(ToPcm16(std::numeric_limits<int32_t>::min()) == -32768);
static_assert(ToPcm16(-1) == -1);
static_assert(ToPcm16(65535) == 0);
static_assert(ToPcm16(-65537) == -2);
constexpr bool PreservesSignedMsb() {
    for (int32_t value = -32768; value <= 32767; ++value) {
        const int32_t aligned = value * 65536;
        if (ToPcm16(aligned) != value || ToPcm16(aligned + 65535) != value)
            return false;
    }
    return true;
}
static_assert(PreservesSignedMsb(), "Preserve every signed PCM16 value and ignore low slot bits");
