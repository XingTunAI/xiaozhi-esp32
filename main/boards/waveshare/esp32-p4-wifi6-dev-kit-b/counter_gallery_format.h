#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace counter_gallery {
constexpr size_t kMaxBytes = 384 * 1024;
constexpr uint16_t U16(const uint8_t* p) { return p[0] | (uint16_t(p[1]) << 8); }
constexpr uint32_t U32(const uint8_t* p) { return U16(p) | (uint32_t(U16(p + 2)) << 16); }
constexpr uint32_t Crc(const uint8_t* p, size_t n) {
    uint32_t crc = 0xffffffff;
    while (n--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
    }
    return crc ^ 0xffffffff;
}
// Parse dimensions before calling a decoder which allocates from JPEG headers.
constexpr bool ValidJpeg(const uint8_t* p, size_t n) {
    if (n < 4 || p[0] != 0xff || p[1] != 0xd8 || p[n - 2] != 0xff || p[n - 1] != 0xd9)
        return false;
    size_t at = 2;
    while (at + 4 <= n) {
        if (p[at++] != 0xff)
            return false;
        while (at < n && p[at] == 0xff)
            ++at;
        if (at + 3 > n)
            return false;
        const uint8_t marker = p[at++];
        if (marker == 0xda || marker == 0xd9)
            return false;
        size_t length = (size_t(p[at]) << 8) | p[at + 1];
        if (length < 2 || length > n - at)
            return false;
        if (marker == 0xc0) {
            return length >= 8 && p[at + 2] == 8 &&
                   ((unsigned(p[at + 3]) << 8) | p[at + 4]) == 720 &&
                   ((unsigned(p[at + 5]) << 8) | p[at + 6]) == 1280 && p[at + 7] == 3;
        }
        if (marker >= 0xc1 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc)
            return false;
        at += length;
    }
    return false;
}
struct Manifest {
    uint8_t count = 0;
    bool enabled = false;
    uint16_t idle_seconds = 60, interval_seconds = 8;
    size_t offsets[3]{}, lengths[3]{};
};
constexpr bool Parse(const uint8_t* p, size_t n, Manifest& out) {
    if (n < 12 || n > kMaxBytes || p[0] != 'X' || p[1] != 'T' || p[2] != 'G' || p[3] != 1 ||
        p[4] > 3 || p[5] > 1 || (!p[4] && p[5]) || p[10] || p[11])
        return false;
    Manifest m;
    m.count = p[4];
    m.enabled = p[5];
    m.idle_seconds = U16(p + 6);
    m.interval_seconds = U16(p + 8);
    if (m.idle_seconds < 15 || m.idle_seconds > 600 || m.interval_seconds < 3 ||
        m.interval_seconds > 60)
        return false;
    size_t at = 12;
    for (unsigned i = 0; i < m.count; ++i) {
        if (at + 4 > n)
            return false;
        size_t length = U32(p + at);
        at += 4;
        if (length > n - at || !ValidJpeg(p + at, length))
            return false;
        m.offsets[i] = at;
        m.lengths[i] = length;
        at += length;
    }
    if (at != n)
        return false;
    out = m;
    return true;
}
}  // namespace counter_gallery
