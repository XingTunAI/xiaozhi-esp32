#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define K01_TUNE_ID 2
#define K01_TUNE_SIZE 63
#if defined(K01_RELEASE) && K01_RELEASE >= 123
#define K01_MEETING 4
#define K01_FLAGS_MAX 7
#else
#define K01_FLAGS_MAX 3
#endif

#if defined(K01_RELEASE) && K01_RELEASE >= 125
#define K01_SCENES 1
#endif
typedef struct {
    int8_t trim[4];
    uint8_t scene;
    int8_t presence;
} k01_mix_t;
_Static_assert(sizeof(k01_mix_t) == 6, "HID and NVS mix layout");

static inline bool k01_mix_valid(const k01_mix_t* mix) {
    for (int c = 0; c < 4; c++)
        if (mix->trim[c] < -6 || mix->trim[c] > 6)
            return false;
    return mix->scene < 4 && mix->presence >= -3 && mix->presence <= 3;
}

// The USB task owns these fields. Audio tasks consume only the derived atomic gains.
typedef struct {
    uint32_t revision;
    uint8_t flags;  // bit 0 mic mute, bit 1 speaker mute, bit 2 meeting mode
    int8_t mic_db;
    int8_t speaker_db;
    k01_mix_t mix;
} k01_tuning_t;

static inline void k01_tuning_report(const k01_tuning_t* t, const char* serial, uint8_t* out) {
    memset(out, 0, K01_TUNE_SIZE);
    memcpy(out, "K01T", 4);
    out[4] = 1;
    out[5] = t->flags;
    out[6] = (uint8_t)t->mic_db;
    out[7] = (uint8_t)t->speaker_db;
    for (unsigned i = 0; i < 4; ++i)
        out[8 + i] = t->revision >> (8 * i);
    memcpy(out + 12, serial, 12);
#ifdef K01_SCENES
    memcpy(out + 24, "MIX1", 4);
    memcpy(out + 28, &t->mix, sizeof(t->mix));
#endif
}

static inline bool k01_tuning_set(k01_tuning_t* t, const char* serial, const uint8_t* data,
                                  uint16_t len) {
    if (len != K01_TUNE_SIZE)
        return false;

    // Require an exact GET echo outside writable fields (including serial and revision).
    uint8_t current[K01_TUNE_SIZE];
    k01_tuning_report(t, serial, current);
#ifdef K01_SCENES
    k01_mix_t mix;
    memcpy(&mix, data + 28, sizeof(mix));
    if (!k01_mix_valid(&mix))
        return false;
    memcpy(current + 28, &mix, sizeof(mix));
#endif
    if (memcmp(current, data, 5) || memcmp(current + 8, data + 8, K01_TUNE_SIZE - 8))
        return false;
    int8_t mic = (int8_t)data[6], speaker = (int8_t)data[7];
    if (data[5] > K01_FLAGS_MAX || mic < -24 || mic > 12 || speaker < -60 || speaker > 0)
        return false;
#ifdef K01_SCENES
    t->mix = mix;
#endif
    t->flags = data[5];
    t->mic_db = mic;
    t->speaker_db = speaker;
    ++t->revision;
    return true;
}

static inline int16_t k01_scale_mic(int16_t sample, int32_t gain_q16) {
    // Positive digital gain can exceed unity. Saturate before narrowing.
    int32_t scaled = ((int64_t)sample * gain_q16) / 65536;
    return scaled > INT16_MAX ? INT16_MAX : scaled < INT16_MIN ? INT16_MIN : (int16_t)scaled;
}
