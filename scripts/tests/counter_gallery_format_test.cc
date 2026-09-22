#include "counter_gallery_format.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <vector>
using namespace counter_gallery;
constexpr bool CompileTimeCases() {
    uint8_t bundle[] = {88, 84, 71, 1, 1,   1, 60, 0, 8, 0,  0, 0, 23, 0, 0, 0,  255, 216, 255, 192,
                        0,  17, 8,  2, 208, 5, 0,  3, 1, 17, 0, 2, 17, 0, 3, 17, 0,   255, 217};
    Manifest m;
    if (!Parse(bundle, sizeof(bundle), m) || m.count != 1 || m.offsets[0] != 16)
        return false;
    for (size_t n = 0; n < sizeof(bundle); ++n)
        if (Parse(bundle, n, m))
            return false;
    bundle[26] = 1;
    if (Parse(bundle, sizeof(bundle), m))
        return false;
    bundle[26] = 0;
    bundle[19] = 194;
    if (Parse(bundle, sizeof(bundle), m))
        return false;
    bundle[19] = 192;
    bundle[15] = 255;
    if (Parse(bundle, sizeof(bundle), m))
        return false;
    bundle[15] = 0;
    bundle[4] = 4;
    if (Parse(bundle, sizeof(bundle), m))
        return false;
    bundle[4] = 1;
    bundle[5] = 2;
    if (Parse(bundle, sizeof(bundle), m))
        return false;
    bundle[5] = 1;
    bundle[6] = 0;
    if (Parse(bundle, sizeof(bundle), m))
        return false;
    const uint8_t check[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    return Crc(check, sizeof(check)) == 0xcbf43926;
}
static_assert(CompileTimeCases(), "Gallery parser must reject invalid/truncated/oversized input");
constexpr bool EmptyGalleryCases() {
    uint8_t empty[] = {88, 84, 71, 1, 0, 0, 60, 0, 8, 0, 0, 0};
    Manifest m;
    if (!Parse(empty, sizeof(empty), m) || m.count || m.enabled)
        return false;
    empty[5] = 1;
    return !Parse(empty, sizeof(empty), m);
}
static_assert(EmptyGalleryCases(), "Clearing must persist an empty, disabled gallery");
int main(int argc, char** argv) {
    assert(Crc(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0xcbf43926);
    std::vector<uint8_t> jpeg = {255, 216, 255, 192, 0,  17, 8, 2,  208, 5,   0,  3,
                                 1,   17,  0,   2,   17, 0,  3, 17, 0,   255, 217};
    assert(ValidJpeg(jpeg.data(), jpeg.size()));
    auto bad = jpeg;
    bad[10] = 1;  // 1281 pixels: reject before allocating a decode buffer.
    assert(!ValidJpeg(bad.data(), bad.size()));
    bad = jpeg;
    bad[3] = 194;  // Progressive JPEG unsupported.
    assert(!ValidJpeg(bad.data(), bad.size()));
    std::vector<uint8_t> bundle = {88, 84, 71, 1, 1, 1, 60, 0, 8, 0, 0, 0, 23, 0, 0, 0};
    bundle.insert(bundle.end(), jpeg.begin(), jpeg.end());
    Manifest manifest;
    assert(Parse(bundle.data(), bundle.size(), manifest));
    for (size_t i = 0; i < bundle.size(); ++i)
        assert(!Parse(bundle.data(), i, manifest));
    bad = bundle;
    bad.push_back(0);
    assert(!Parse(bad.data(), bad.size(), manifest));
    bad = bundle;
    bad[12] = 255;
    bad[15] = 255;
    assert(!Parse(bad.data(), bad.size(), manifest));
    bad = bundle;
    bad[4] = 4;
    assert(!Parse(bad.data(), bad.size(), manifest));
    bad = bundle;
    bad[6] = 0;
    assert(!Parse(bad.data(), bad.size(), manifest));
    for (int i = 1; i < argc; ++i) {
        std::ifstream input(argv[i], std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
        assert(ValidJpeg(bytes.data(), bytes.size()));
    }
}
