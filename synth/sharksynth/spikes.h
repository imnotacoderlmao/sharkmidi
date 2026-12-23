/* spikes.h - sharksynth: turns down single frequencies that have become far louder than the rest, in front of the compressor (compressor.h).
 *
 * A note that is restarted hundreds of times a second is a tone at that rate, with nearly all of its power in a few narrow lines. The compressor has four
 * wide bands and the limiter one, so they would turn down everything else along with it. This watches bands of a third of an octave, about as fine as the ear,
 * and lowers the ones that stick out from the bands around them. (Not from the whole: several such tones at once would hide each other.) Quiet bands are left
 * alone. No added delay.
 */
#ifndef SHARKSYNTH_SPIKES_H
#define SHARKSYNTH_SPIKES_H

#define SPIKE_BANDS 28       /* a multiple of 4, for the compiler. The highest one is at 20 kHz */
#define SPIKE_LOWEST 40.f    /* Hz */
#ifndef SPIKE_OUT_DB
#define SPIKE_OUT_DB 6.f     /* a band may be so much louder than the ones around it */
#endif
#define SPIKE_REACH 4        /* those are this many to each side */
#ifndef SPIKE_SHARE
#define SPIKE_SHARE 0.02f    /* bands with less of the whole power don't matter */
#endif
#ifndef SPIKE_THRESH_DB
#define SPIKE_THRESH_DB -16.f /* and neither do quieter ones */
#endif
#define SPIKE_WATCH_Q 4.32f   /* how narrow a third of an octave is */
#define SPIKE_WATCH_STAGES 3
#ifndef SPIKE_Q
#define SPIKE_Q 3.f          /* of the filters that turn them down */
#endif
#ifndef SPIKE_RATIO
#define SPIKE_RATIO 4.f      /* what is above that is lowered to one part in so many (in dB), so that a melody of such tones still stands out */
#endif
#define SPIKE_FADE_MS 30.f   /* for switching on and off */
#define SPIKE_MOST_DB 24.f   /* no band is turned down further */
#define SPIKE_HOP 32         /* samples per step */
#ifndef SPIKE_PERIODS
#define SPIKE_PERIODS 3.f    /* of its frequency: the time over which a band's level is measured */
#endif
#ifndef SPIKE_ATTACK_MS
#define SPIKE_ATTACK_MS 4.f  /* after that */
#endif
#ifndef SPIKE_RELEASE_MS
#define SPIKE_RELEASE_MS 120.f
#endif

static atomic_int spikesEnabled;

static struct {
    int ready, hopPos;
    float mix; /* 0: off, 1: on, and between them while it is switched */
    /* watching: a sixth order Butterworth band pass per band, on both channels */
    float b0[SPIKE_WATCH_STAGES][SPIKE_BANDS], a1[SPIKE_WATCH_STAGES][SPIKE_BANDS], a2[SPIKE_WATCH_STAGES][SPIKE_BANDS], z[2][SPIKE_WATCH_STAGES][2][SPIKE_BANDS], energy[2][SPIKE_BANDS];
    float power[SPIKE_BANDS], levelStep[SPIKE_BANDS], leak[SPIKE_BANDS]; /* leak: of a tone, into the bands that many further */
    /* turning down: bell filters (state variable form, may change while they run) */
    float g[SPIKE_BANDS], cut[SPIKE_BANDS] /* dB */, c1[SPIKE_BANDS], c2[SPIKE_BANDS], c3[SPIKE_BANDS], m1[SPIKE_BANDS], s[SPIKE_BANDS][2][2];
    uint8_t on[SPIKE_BANDS];
} spikes;

static void spikesInit(void) {
    memset(&spikes, 0, sizeof spikes);
    for (int b = 0; b < SPIKE_BANDS; b++) {
        double hz = SPIKE_LOWEST * pow(2.0, b / 3.0), w = 2.0 * 3.14159265358979 * hz / RATE, low = tan(w * 0.5 * pow(2.0, -1.0 / 6.0)), high = tan(w * 0.5 * pow(2.0, 1.0 / 6.0)), gain = 1.0;
        double middle = sqrt(low * high), narrow = middle / (high - low); /* going by the edges, as filters get narrower towards half the rate */
        for (int i = 0; i < SPIKE_WATCH_STAGES; i++) {
            /* one resonance in the middle and one near each edge of the band: relative to the middle, and how narrow */
            double x = 0.5 / narrow, off = 1.0, q = narrow;
            if (i) {
                double re = -0.5 * x, im = 0.8660254037844 * x, sr = re * re - im * im - 1.0, si = 2.0 * re * im, size = sqrt(sr * sr + si * si); /* p + sqrt(p^2 - 1), p: a pole of the low pass */
                double rr = sqrt(0.5 * (size + sr)), ri = (si < 0.0 ? -1.0 : 1.0) * sqrt(0.5 * (size - sr)), pr = i == 1 ? re + rr : re - rr, pi = i == 1 ? im + ri : im - ri;
                off = sqrt(pr * pr + pi * pi);
                q = off / (-2.0 * pr);
            }
            double t = middle * off, a0 = 1.0 + t / q + t * t, seen = off - 1.0 / off;
            spikes.b0[i][b] = (float)(t / q / a0);
            spikes.a1[i][b] = (float)(2.0 * (t * t - 1.0) / a0);
            spikes.a2[i][b] = (float)((1.0 - t / q + t * t) / a0);
            gain *= sqrt(1.0 + q * q * seen * seen); /* what the middle of the band loses there */
        }
        spikes.b0[0][b] *= (float)gain;
        spikes.g[b] = (float)tan(w * 0.5);
        double ms = 1000.0 * SPIKE_PERIODS / hz;
        spikes.levelStep[b] = 1.f - expf((float)(-SPIKE_HOP / ((ms < 2.0 ? 2.0 : ms) * 0.001 * RATE)));
    }
    for (int d = 1; d < SPIKE_BANDS; d++) {
        double away = SPIKE_WATCH_Q * (pow(2.0, d / 3.0) - pow(2.0, -d / 3.0)); /* twice that is seen when the tone is not in the middle of its band */
        spikes.leak[d] = (float)(2.0 / (1.0 + pow(away, 6.0)));
    }
    spikes.ready = 1;
}

/* The middle one of the levels around a band */
static float spikesAround(int b) {
    int from = b - SPIKE_REACH < 0 ? 0 : b + SPIKE_REACH >= SPIKE_BANDS ? SPIKE_BANDS - 1 - 2 * SPIKE_REACH : b - SPIKE_REACH;
    float sorted[2 * SPIKE_REACH + 1];
    for (int i = 0; i <= 2 * SPIKE_REACH; i++) {
        int j = i;
        for (; j > 0 && sorted[j - 1] > spikes.power[from + i]; j--) sorted[j] = sorted[j - 1];
        sorted[j] = spikes.power[from + i];
    }
    return sorted[SPIKE_REACH];
}

/* The gains for the next samples */
static void spikesStep(void) {
    float most = 0.f, all = 0.f, own[SPIKE_BANDS], limit[SPIKE_BANDS]; /* own: without what leaks in from louder bands */
    for (int b = 0; b < SPIKE_BANDS; b++) {
        float now = fmaxf(spikes.energy[0][b], spikes.energy[1][b]) * (1.f / SPIKE_HOP);
        spikes.energy[0][b] = spikes.energy[1][b] = 0.f;
        spikes.power[b] += (now - spikes.power[b]) * spikes.levelStep[b] + 1e-15f;
        most = fmaxf(most, spikes.power[b]);
    }
    float least = powf(10.f, SPIKE_THRESH_DB * 0.1f);
    int loud = most > least;
    if (loud) {
        for (int b = 0; b < SPIKE_BANDS; b++) {
            float leaked = 0.f;
            for (int o = 0; o < SPIKE_BANDS; o++) {
                if (spikes.power[o] > spikes.power[b]) leaked = fmaxf(leaked, spikes.power[o] * spikes.leak[abs(o - b)]);
            }
            own[b] = fmaxf(0.f, spikes.power[b] - leaked);
            all += own[b];
        }
        for (int b = 0; b < SPIKE_BANDS; b++) {
            limit[b] = own[b] > least ? fmaxf(fmaxf(least, SPIKE_SHARE * all), spikesAround(b) * powf(10.f, SPIKE_OUT_DB * 0.1f)) : least;
        }
    }
    for (int b = 0; b < SPIKE_BANDS; b++) {
        float want = loud && own[b] > limit[b] ? fminf(10.f * (1.f - 1.f / SPIKE_RATIO) * log10f(own[b] / limit[b]), SPIKE_MOST_DB) : 0.f, *cut = &spikes.cut[b];
        *cut += (want - *cut) * (want > *cut ? SPIKE_HOP / (SPIKE_ATTACK_MS * 0.001f * RATE) : SPIKE_HOP / (SPIKE_RELEASE_MS * 0.001f * RATE));
        if (*cut < 0.02f && want == 0.f) {
            *cut = 0.f;
            if (spikes.on[b]) memset(spikes.s[b], 0, sizeof spikes.s[b]);
            spikes.on[b] = 0;
            continue;
        }
        float a = powf(10.f, *cut * (-1.f / 40.f)), k = 1.f / (SPIKE_Q * a);
        spikes.c1[b] = 1.f / (1.f + spikes.g[b] * (spikes.g[b] + k));
        spikes.c2[b] = spikes.g[b] * spikes.c1[b];
        spikes.c3[b] = spikes.g[b] * spikes.c2[b];
        spikes.m1[b] = k * (a * a - 1.f);
        spikes.on[b] = 1;
    }
}

/* One stereo sample in place */
static inline void spikesRun(float *x, int enabled) {
    float before[2] = { x[0], x[1] };
    if (!spikes.ready) {
        spikesInit();
    }
    for (int e = 0; e < 2; e++) {
        float in = x[e], *restrict energy = spikes.energy[e];
        float band[SPIKE_BANDS];
        for (int b = 0; b < SPIKE_BANDS; b++) band[b] = in;
        for (int i = 0; i < SPIKE_WATCH_STAGES; i++) {
            float (*restrict z)[SPIKE_BANDS] = spikes.z[e][i];
            for (int b = 0; b < SPIKE_BANDS; b++) {
                float v = spikes.b0[i][b] * band[b], y = v + z[0][b];
                z[0][b] = z[1][b] - spikes.a1[i][b] * y;
                z[1][b] = -v - spikes.a2[i][b] * y;
                band[b] = y;
            }
        }
        for (int b = 0; b < SPIKE_BANDS; b++) energy[b] += band[b] * band[b];
    }
    for (int b = 0; b < SPIKE_BANDS; b++) {
        if (!spikes.on[b]) continue;
        for (int e = 0; e < 2; e++) {
            float *s = spikes.s[b][e], v3 = x[e] - s[1], v1 = spikes.c1[b] * s[0] + spikes.c2[b] * v3, v2 = s[1] + spikes.c2[b] * s[0] + spikes.c3[b] * v3;
            s[0] = 2.f * v1 - s[0];
            s[1] = 2.f * v2 - s[1];
            x[e] += spikes.m1[b] * v1;
        }
    }
    if (++spikes.hopPos == SPIKE_HOP) {
        spikes.hopPos = 0;
        spikesStep();
    }
    float step = 1.f / (SPIKE_FADE_MS * 0.001f * RATE);
    spikes.mix = enabled ? fminf(1.f, spikes.mix + step) : fmaxf(0.f, spikes.mix - step);
    for (int e = 0; e < 2; e++) x[e] = before[e] + (x[e] - before[e]) * spikes.mix;
}

#endif /* SHARKSYNTH_SPIKES_H */
