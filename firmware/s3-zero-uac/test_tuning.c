// Host test of the exact report parser and PCM clamp used on the S3.
#include <assert.h>
#include "main/tuning.h"

int main(void) {
    const char* serial = "AABBCCDDEEFF";
    k01_tuning_t t = {0};
    uint8_t data[K01_TUNE_SIZE];
    k01_tuning_report(&t, serial, data);
    assert(!memcmp(data, "K01T\x01", 5));
    assert(!memcmp(data + 12, serial, 12));
    assert(!k01_tuning_set(&t, serial, data, 62));
    assert(!k01_tuning_set(&t, serial, data, 64));
    assert(!k01_tuning_set(&t, "AABBCCDDEE00", data, sizeof(data)));
    for (unsigned i = 0; i < sizeof(data); i++) {
#ifdef K01_SCENES
        if (i >= 28 && i < 34)
            continue;
#endif
        if (i >= 5 && i <= 7)
            continue;
        data[i] ^= 1;
        assert(!k01_tuning_set(&t, serial, data, sizeof(data)));
        data[i] ^= 1;
    }
    for (int i = -128; i <= 127; i++) {
        for (unsigned offset = 5; offset <= 7; offset++) {
            k01_tuning_t probe = {0};
            k01_tuning_report(&probe, serial, data);
            data[offset] = (uint8_t)i;
            bool valid = offset == 5   ? (i >= 0 && i <= K01_FLAGS_MAX)
                         : offset == 6 ? (i >= -24 && i <= 12)
                                       : (i >= -60 && i <= 0);
            assert(k01_tuning_set(&probe, serial, data, sizeof(data)) == valid);
            assert(probe.revision == (unsigned)valid);
        }
    }
    k01_tuning_report(&t, serial, data);
#ifdef K01_SCENES
    assert(!memcmp(data + 24, "MIX1", 4));
    for (int j = 28; j < 34; ++j) {
        for (int n = -128; n <= 127; ++n) {
            k01_tuning_t probe = {0};
            data[j] = (uint8_t)n;
            bool valid = j == 32   ? (n >= 0 && n < 4)
                         : j == 33 ? (n >= -3 && n <= 3)
                                   : (n >= -6 && n <= 6);
            assert(k01_tuning_set(&probe, serial, data, sizeof(data)) == valid);
            assert(probe.revision == (unsigned)valid);
            if (valid) {
                uint8_t echo[K01_TUNE_SIZE];
                k01_tuning_report(&probe, serial, echo);
                assert(echo[j] == data[j]);
            }
        }
        data[j] = 0;
    }
#endif
    data[5] = 3;
    data[6] = 12;
    data[7] = (uint8_t)-60;
    assert(k01_tuning_set(&t, serial, data, sizeof(data)));
    assert(t.revision == 1 && t.flags == 3 && t.mic_db == 12 && t.speaker_db == -60);
    assert(!k01_tuning_set(&t, serial, data, sizeof(data)));
    for (int i = INT16_MIN; i <= INT16_MAX; i++) {
        assert(k01_scale_mic(i, 65536) == i);
        assert(k01_scale_mic(i, 0) == 0);
        int expanded = 4 * i;
        assert(k01_scale_mic(i, 262144) == (expanded > 32767    ? 32767
                                            : expanded < -32768 ? -32768
                                                                : expanded));
    }
    return 0;
}
