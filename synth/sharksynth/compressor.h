/* compressor.h - sharksynth: four band compressor in front of the peak limiter.
 *
 * Every band is turned down by how far its loudness is above its threshold: by (1 - 1 / COMP_RATIO) dB per dB, with a soft start. The thresholds follow the usual
 * balance of the bands in the song: a band that becomes louder than usual is evened out by itself, while music that is dense all the time keeps its tone.
 * Quiet music only gets the COMP_MAKEUP_DB. No added delay.
 */
#ifndef SHARKSYNTH_COMPRESSOR_H
#define SHARKSYNTH_COMPRESSOR_H

#ifndef COMPRESSOR
#define COMPRESSOR 1 /* 0: only the peak limiter */
#endif
#ifndef COMP_THRESH_DB
#define COMP_THRESH_DB -16.f /* loudness (RMS) of all bands together at which it starts */
#endif
#ifndef COMP_RATIO
#define COMP_RATIO 2.f
#endif
#ifndef COMP_MAKEUP_DB
#define COMP_MAKEUP_DB 2.f   /* added to everything, about what is lost in dense music */
#endif
#define COMP_KNEE_DB 8.f     /* width of the soft start around the threshold */
#ifndef COMP_BALANCE_SEC
#define COMP_BALANCE_SEC 2.f /* time over which the usual balance is measured */
#endif
#define COMP_BANDS 4
#define COMP_HOP 8           /* samples per gain step */

static const float compCrossover[COMP_BANDS - 1] = { 150.f, 800.f, 4500.f }; /* Hz */
static const float compLevelMs[COMP_BANDS] = { 15.f, 6.f, 3.f, 2.f };        /* averaging of the loudness, about a period */
static const float compAttackMs[COMP_BANDS] = { 10.f, 6.f, 4.f, 2.f };
static const float compReleaseMs[COMP_BANDS] = { 120.f, 90.f, 70.f, 60.f };
static const float compShare[COMP_BANDS] = { 0.3f, 0.4f, 0.25f, 0.05f };     /* balance (power) at the start; a third of it is the least a band counts as having */

typedef struct { float b0, b1, b2, a1, a2; } Biquad;
typedef struct { float z1[2], z2[2]; } BiquadState; /* left, right */

static struct {
    int ready, hopPos;
    Biquad low[COMP_BANDS - 1], high[COMP_BANDS - 1], allpass[COMP_BANDS - 1];
    BiquadState lowState[COMP_BANDS - 1][2], highState[COMP_BANDS - 1][2], allpassState[2];
    float energy[COMP_BANDS][2];        /* of the current step */
    float power[COMP_BANDS], share[COMP_BANDS];
    float reduction[COMP_BANDS];        /* dB */
    float gain[COMP_BANDS], gainStep[COMP_BANDS];
    LimiterRelease hits;
    float threshold; /* COMP_THRESH_DB as power */
    float levelStep[COMP_BANDS], attackStep[COMP_BANDS], releaseStep[COMP_BANDS];
} compressor;

static void compressorInit(void) {
    memset(&compressor, 0, sizeof compressor);
    for (int i = 0; i < COMP_BANDS - 1; i++) {
        /* second order Butterworth; two in a row make a Linkwitz-Riley crossover, whose halves add up to an allpass */
        double w = 2.0 * 3.14159265358979 * compCrossover[i] / RATE, c = cos(w), alpha = sin(w) * 0.70710678118655, a0 = 1.0 + alpha;
        float a1 = (float)(-2.0 * c / a0), a2 = (float)((1.0 - alpha) / a0);
        compressor.low[i] = (Biquad){ (float)((1.0 - c) / 2.0 / a0), (float)((1.0 - c) / a0), (float)((1.0 - c) / 2.0 / a0), a1, a2 };
        compressor.high[i] = (Biquad){ (float)((1.0 + c) / 2.0 / a0), (float)(-(1.0 + c) / a0), (float)((1.0 + c) / 2.0 / a0), a1, a2 };
        compressor.allpass[i] = (Biquad){ a2, a1, 1.f, a1, a2 };
    }
    for (int b = 0; b < COMP_BANDS; b++) {
        compressor.gain[b] = powf(10.f, COMP_MAKEUP_DB * 0.05f);
        compressor.share[b] = compShare[b];
        compressor.levelStep[b] = 1.f - expf(-COMP_HOP / (compLevelMs[b] * 0.001f * RATE));
        compressor.attackStep[b] = 1.f - expf(-COMP_HOP / (compAttackMs[b] * 0.001f * RATE));
        compressor.releaseStep[b] = 1.f - expf(-COMP_HOP / (compReleaseMs[b] * 0.001f * RATE));
    }
    compressor.threshold = powf(10.f, COMP_THRESH_DB * 0.1f);
    compressor.ready = 1;
}

static inline void biquadRun(const Biquad *f, BiquadState *s, const float *in, float *out) {
    for (int e = 0; e < 2; e++) {
        float x = in[e], y = f->b0 * x + s->z1[e];
        s->z1[e] = f->b1 * x - f->a1 * y + s->z2[e];
        s->z2[e] = f->b2 * x - f->a2 * y;
        out[e] = y;
    }
}

static inline void compressorSplit(int i, const float *in, float *low, float *high) {
    float x[2];
    biquadRun(&compressor.low[i], &compressor.lowState[i][0], in, x);
    biquadRun(&compressor.low[i], &compressor.lowState[i][1], x, low);
    biquadRun(&compressor.high[i], &compressor.highState[i][0], in, x);
    biquadRun(&compressor.high[i], &compressor.highState[i][1], x, high);
}

/* dB to turn down at this power */
static inline float compressorCurve(float power) {
    float over = 10.f * log10f(power + 1e-12f) - COMP_THRESH_DB, in = over + COMP_KNEE_DB * 0.5f;
    if (in <= 0.f) {
        return 0.f;
    }
    return (over < COMP_KNEE_DB * 0.5f ? in * in / (2.f * COMP_KNEE_DB) : over) * (1.f - 1.f / COMP_RATIO);
}

/* Once per COMP_HOP samples: the gains to reach during the next ones */
static void compressorStep(void) {
    float all = 1e-12f, raw = 1e-12f;
    for (int b = 0; b < COMP_BANDS; b++) {
        float *e = compressor.energy[b], now = (e[0] > e[1] ? e[0] : e[1]) * (1.f / COMP_HOP);
        compressor.power[b] += (now - compressor.power[b]) * compressor.levelStep[b];
        all += compressor.power[b];
        raw += now;
        e[0] = e[1] = 0.f;
    }
    limiterWatch(&compressor.hits, fminf(1.f, sqrtf(compressor.threshold / raw)), COMP_HOP);
    for (int b = 0; b < COMP_BANDS; b++) {
        if (all > 1e-5f) { /* not while it is silent */
            compressor.share[b] += (compressor.power[b] / all - compressor.share[b]) * (COMP_HOP / (COMP_BALANCE_SEC * RATE));
        }
        float share = fmaxf(compressor.share[b], compShare[b] * 0.33f);
        float reduce = compressorCurve(compressor.power[b] / share);
        float *r = &compressor.reduction[b];
        if (reduce > *r) {
            *r += (reduce - *r) * compressor.attackStep[b];
        } else if (compressor.hits.watch <= LIM_CALM) { /* no release while another regular hit is expected */
            *r += (reduce - *r) * compressor.releaseStep[b];
        }
        compressor.gainStep[b] = (powf(10.f, (COMP_MAKEUP_DB - *r) * 0.05f) - compressor.gain[b]) * (1.f / COMP_HOP);
    }
}

/* One stereo sample in place */
static inline void compressorRun(float *x) {
    if (!compressor.ready) {
        compressorInit();
    }
    float lower[2], upper[2], band[COMP_BANDS][2];
    compressorSplit(1, x, lower, upper);
    /* each half also gets the phase shift of the other half's crossover, or they would not add up */
    biquadRun(&compressor.allpass[2], &compressor.allpassState[0], lower, lower);
    biquadRun(&compressor.allpass[0], &compressor.allpassState[1], upper, upper);
    compressorSplit(0, lower, band[0], band[1]);
    compressorSplit(2, upper, band[2], band[3]);

    x[0] = x[1] = 0.f;
    for (int b = 0; b < COMP_BANDS; b++) {
        compressor.gain[b] += compressor.gainStep[b];
        for (int e = 0; e < 2; e++) {
            compressor.energy[b][e] += band[b][e] * band[b][e];
            x[e] += band[b][e] * compressor.gain[b];
        }
    }
    if (++compressor.hopPos == COMP_HOP) {
        compressor.hopPos = 0;
        compressorStep();
    }
}

#endif /* SHARKSYNTH_COMPRESSOR_H */
