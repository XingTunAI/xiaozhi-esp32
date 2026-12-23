// Compile with main/meeting.c and -lm. Exercise the firmware processing path directly.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "main/meeting.h"

static uint32_t seed = 123;
static int noise(void) {
    seed = seed * 1664525u + 1013904223u;
    return (int)(seed >> 24) - 128;
}

int main(void) {
    int32_t gains[4] = {65536, 65536, 65536, 65536};
    int16_t x[128] = {0}, y[128];
    meeting_init();
    for (int ch = 0; ch < 4; ch++) {
        const int slot[4] = {0, 2, 1, 3};
        meeting_reset();
        x[slot[ch]] = 30000;
        int peak = 0, at = -1;
        for (int n = 0; n < 12; n++) {
            meeting_process(x, gains, y);
            x[slot[ch]] = 0;
            for (int i = 0; i < 128; i++) {
                if (i % 4 != ch)
                    assert(y[i] == 0);
                if (y[i] > peak) {
                    peak = y[i];
                    at = 32 * n + i / 4;
                }
            }
        }
        assert(peak > 15000 && at == 128);
    }
    double base_noise = 0, base_signal = 0;
    for (int scene = 0; scene < 4; scene++) {
        seed = 123;
        for (int c = 0; c < 4; c++)
            gains[c] = 65536;
        meeting_configure(scene, 0);
        meeting_reset();
        double bg = 0, raw = 0, speech = 0, enhanced = 0;
        for (int n = 0; n < 2000; n++) {
            for (int i = 0; i < 128; i++) {
                x[i] = noise();
                if (n >= 1000 && n < 1500)
                    x[i] += (int16_t)(450 * sin((n * 32 + i / 4) * .57));
                if (n >= 1500) {
                    gains[i % 4] = 520571;
                    x[i] = noise() * 255;
                }
            }
            meeting_process(x, gains, y);
            for (int i = 0; i < 128; i++) {
                assert(y[i] >= -28500 && y[i] <= 28500);
                if (n >= 500 && n < 950) {
                    raw += x[i] * x[i];
                    bg += y[i] * y[i];
                }
                if (n >= 1050 && n < 1450) {
                    speech += x[i] * x[i];
                    enhanced += y[i] * y[i];
                }
            }
        }
        printf("stationary noise %.2f dB, 1.45 kHz probe %.2f dB\n", 10 * log10(bg / raw),
               10 * log10(enhanced / speech));
        assert(bg < raw * .45 && enhanced > 1.5 * speech);
        if (!scene) {
            base_noise = bg;
            base_signal = enhanced;
        }
        if (scene == 1)
            assert(enhanced < base_signal * .6);
        if (scene == 2)
            assert(enhanced > base_signal * 1.6);
        if (scene == 3)
            assert(bg < base_noise * .5);
    }
    for (int i = 0; i < 4; i++)
        gains[i] = 0;
    meeting_process(x, gains, y);
    for (int i = 0; i < 128; i++)
        assert(y[i] == 0);
    double power[3] = {0};
    for (int k = 0; k < 3; k++) {
        meeting_reset();
        meeting_configure(0, (k - 1) * 3);
        gains[0] = 65536;
        for (int n = 0; n < 200; n++) {
            for (int i = 0; i < 32; i++)
                x[4 * i] = n < 100 ? 0 : 1000 * sin((n * 32 + i) * .9817477);
            meeting_process(x, gains, y);
            if (n > 110)
                for (int i = 0; i < 32; i++)
                    power[k] += y[4 * i] * y[4 * i];
        }
    }
    assert(power[0] < .6 * power[1] && power[2] > 1.8 * power[1]);
    puts("PASS channel isolation, timing, level, mute and limiter");
    return 0;
}
