#include "meeting.h"
#include <math.h>
#include <string.h>

// 16 kHz, 8 ms sine windows, 50% overlap. Pack two real channels per FFT.
// Identical real, even gains on both halves keep the channels independent.
enum { N = 128, H = N / 2, B = 32 };
typedef struct {
    float re, im;
} bin_t;
static bin_t twiddle[H];
static float window[N];
static unsigned char reverse[N];
static struct {
    float input[N][4], overlap[H][4], ready[H][4];
    float z1[4], z2[4];
    float power[H + 1], minimum[H + 1], previous[H + 1], mask[H + 1];
    unsigned pos, age;
    float limiter;
} s;
static bin_t bins[2][N];

void meeting_reset(void) {
    memset(&s, 0, sizeof(s));
    s.limiter = 1;
}

void meeting_init(void) {
    const float pi = 3.14159265f;
    for (unsigned i = 0; i < N; ++i) {
        window[i] = sinf(pi * (i + .5f) / N);
        unsigned j = 0;
        for (unsigned k = 1; k < N; k *= 2)
            j = 2 * j + !!(i & k);
        reverse[i] = j;
        if (i < H)
            twiddle[i] = (bin_t){cosf(2 * pi * i / N), -sinf(2 * pi * i / N)};
    }
    meeting_reset();
}

static void fft(bin_t* x, float direction) {
    for (unsigned i = 0; i < N; i++) {
        unsigned j = reverse[i];
        if (j > i) {
            bin_t t = x[i];
            x[i] = x[j];
            x[j] = t;
        }
    }
    for (unsigned half = 1; half < N; half *= 2) {
        unsigned step = H / half;
        for (unsigned i = 0; i < N; i += 2 * half) {
            for (unsigned j = 0; j < half; j++) {
                bin_t w = twiddle[j * step], a = x[i + j], b = x[i + j + half];
                w.im *= direction;
                float re = b.re * w.re - b.im * w.im, im = b.re * w.im + b.im * w.re;
                x[i + j] = (bin_t){a.re + re, a.im + im};
                x[i + j + half] = (bin_t){a.re - re, a.im - im};
            }
        }
    }
}

static float energy(bin_t z) { return z.re * z.re + z.im * z.im; }

// Standard matches 1.24. Keep all microphones on one spectral mask and limiter.
static const struct {
    float gain, floor, threshold;
} profiles[] = {
    {2.35f, .16f, 1.65f},  // standard
    {1.45f, .26f, 1.35f},  // near field
    {3.25f, .11f, 1.45f},  // far field
    {2.35f, .09f, 2.15f},  // stationary noise
};
static unsigned profile;
static float presence;
void meeting_configure(unsigned scene, int presence_db) {
    static const float delta[] = {-.292054f, -.205672f, -.108749f, 0, .122018f, .258925f, .412538f};
    profile = scene < sizeof(profiles) / sizeof(profiles[0]) ? scene : 0;
    presence = presence_db >= -3 && presence_db <= 3 ? delta[presence_db + 3] : 0;
}

static void enhance(void) {
    float mask[H + 1];
    for (int p = 0; p < 2; p++) {
        for (int i = 0; i < N; i++)
            bins[p][i] = (bin_t){s.input[i][2 * p] * window[i], s.input[i][2 * p + 1] * window[i]};
        fft(bins[p], 1);
    }
    // Estimate the background from minima of smoothed power in two adjacent
    // 1.6 s intervals. Short startup intervals avoid boosting the first pause.
    for (int k = 0; k <= H; k++) {
        int j = (N - k) % N;
        float e = energy(bins[0][k]) + energy(bins[0][j]) + energy(bins[1][k]) + energy(bins[1][j]);
        if (!s.age) {
            s.power[k] = e;
            s.previous[k] = k < 4 ? 300000.f : 18000.f;
            s.mask[k] = .4f;
        }
        s.power[k] += .19f * (e - s.power[k]);
        if (s.age == 0 || s.age == 5 || s.age == 45 || s.age == 120 || s.age % 400 == 0) {
            if (s.age > 5)
                s.previous[k] = s.minimum[k];
            s.minimum[k] = s.power[k];
        }
        s.minimum[k] = fminf(s.minimum[k], s.power[k]);
        float noise = 2.15f * fminf(s.previous[k], s.minimum[k]) + 80.f;
        float ratio = s.power[k] / noise;
        float floor_gain = profiles[profile].floor;
        float target = floor_gain + (1.f - floor_gain) *
                                        fmaxf(0.f, ratio - profiles[profile].threshold) /
                                        (ratio + 1.5f);
        s.mask[k] += (target > s.mask[k] ? .72f : .075f) * (target - s.mask[k]);
    }
    ++s.age;
    for (int k = 0; k <= H; k++) {
        float g = .5f * s.mask[k] + .25f * (s.mask[k ? k - 1 : 0] + s.mask[k < H ? k + 1 : H]);
        // Keep some low midrange warmth. Emphasize consonants around 2.5 kHz.
        float eq = k == 0   ? .35f
                   : k == 1 ? .7f
                   : k == 2 ? .85f
                   : k < 8  ? 1.f
                   : k < 16 ? 1.f + .025f * (k - 8)
                   : k < 27 ? 1.2f
                   : k < 47 ? 1.2f - .02f * (k - 27)
                            : .8f;
        // 2..3.25 kHz plateau, with 1 kHz shoulders.
        float weight = k <= 8 || k >= 34 ? 0.f
                       : k < 16          ? (k - 8) * .125f
                       : k <= 26         ? 1.f
                                         : (34 - k) * .125f;
        mask[k] = g * eq * (profiles[profile].gain / N) * (1.f + presence * weight);
    }
    for (int p = 0; p < 2; p++) {
        for (int i = 0; i < N; i++) {
            float g = mask[i <= H ? i : N - i];
            bins[p][i].re *= g;
            bins[p][i].im *= g;
        }
        fft(bins[p], -1);
        for (int i = 0; i < H; i++) {
            for (int c = 0; c < 2; c++) {
                int ch = 2 * p + c;
                s.ready[i][ch] = s.overlap[i][ch] + window[i] * (c ? bins[p][i].im : bins[p][i].re);
                s.overlap[i][ch] = window[i + H] * (c ? bins[p][i + H].im : bins[p][i + H].re);
            }
        }
    }
    memcpy(s.input, s.input + H, sizeof(s.input) / 2);
}

void meeting_process(const int16_t* pcm, const int32_t gain_q16[4], int16_t* out) {
    static const int slot[4] = {0, 2, 1, 3};
    float peak = 1;
    for (int i = 0; i < B; i++) {
        for (int c = 0; c < 4; c++) {
            // 105 Hz Butterworth high pass, with identical coefficients on every mic.
            float x = gain_q16[c] ? pcm[4 * i + slot[c]] : 0;
            float y = .971264f * x + s.z1[c];
            s.z1[c] = -1.942528f * x + 1.941703f * y + s.z2[c];
            s.z2[c] = .971264f * x - .943355f * y;
            s.input[H + s.pos + i][c] = y;
            float* v = &s.ready[s.pos + i][c];
            *v *= gain_q16[c] * (1.f / 65536);
            peak = fmaxf(peak, fabsf(*v));
        }
    }
    // Common 2 ms peak limiter, instant attack, ~160 ms recovery.
    s.limiter = fminf(s.limiter + .0125f * (1 - s.limiter), 28500.f / peak);
    for (int i = 0; i < B; i++)
        for (int c = 0; c < 4; c++)
            out[4 * i + c] = (int16_t)(s.ready[s.pos + i][c] * s.limiter);
    s.pos += B;
    if (s.pos == H) {
        s.pos = 0;
        enhance();
    }
}
