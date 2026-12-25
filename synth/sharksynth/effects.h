/* effects.h - sharksynth: reverb and chorus.
 *
 * Every voice sends a part of its sound, before panning, to a mono input of each effect: what the soundfont region asks for (generators 15 and 16) plus the
 * channel's CC91 and CC93. Wherever voices are mixed, the two inputs are parts of the mix like left and right (TSF_MIX_STRIDE in tsf.h).
 * Both effects are single units for the whole song, so their cost does not depend on the number of voices.
 *
 * Reverb: the plate from Jon Dattorro, "Effect Design, Part 1" (J. Audio Eng. Soc. 45/9, 1997), with the settings FluidSynth 2.6 uses by default.
 * Chorus: three copies with a slowly moving delay of 0 to 4.25 ms, 120 degrees apart, also as in FluidSynth.
 */
#ifndef SHARKSYNTH_EFFECTS_H
#define SHARKSYNTH_EFFECTS_H

#define REVERB_ROOM 0.5f     /* 0 to 1 */
#define REVERB_DAMP 0.2f
#define REVERB_WIDTH 0.8f
#define REVERB_LEVEL 0.7f
#define CHORUS_LEVEL 0.6f
#define CHORUS_HZ 0.2
#define CHORUS_DEPTH_MS 4.25
#define CHORUS_STEP 5        /* samples between two positions of the moving delay */
#define EFFECT_QUIET 1e-6f   /* -120 dB: an effect without input rests once its output stays below */

#define PLATE_LINE 8192      /* longest delay line; a power of 2 */
#define PLATE_SAMPLES(at29761) ((int)((at29761) / 29761.0 * RATE + 0.5))
enum { PLATE_PRE, PLATE_IN1, PLATE_IN2, PLATE_IN3, PLATE_IN4, PLATE_AP_L1, PLATE_DELAY_L1, PLATE_AP_L2, PLATE_DELAY_L2, PLATE_AP_R1, PLATE_DELAY_R1, PLATE_AP_R2, PLATE_DELAY_R2, PLATE_LINES };

static atomic_int effectsEnabled = 1;

static struct {
    int applied;                          /* effectsEnabled, as far as the channels know */
    float reverbLevel, reverbTime, chorusLevel, chorusRate, chorusDepth; /* what a midi sets: parts of the values above, 1 is as they are */
    /* reverb */
    float plate[PLATE_LINES][PLATE_LINE]; /* all written at the same position */
    unsigned at;
    float dampL, dampR;
    int plateRest;                        /* see effectAwake */
    /* chorus */
    float line[BLOCK + 512];              /* the last 512 samples, then this block */
    float last[3];
    long long clock;
    double turn, rate;                    /* where the delays are in their cycle at step 0, and cycles per step */
    int chorusRest;
} effects; /* starts in audioInitCore, like audioEngine */

/* Is there anything to do? rest: samples since the effect had input or could be heard; it sleeps once that is more than `enough`. */
static int effectAwake(const float *in, int frames, int *rest, int enough) {
    for (int i = 0; i < frames; i++) {
        if (in[i] != 0.f) {
            *rest = 0;
            return 1;
        }
    }
    return *rest <= enough;
}

/* out: interleaved, added to */
static void reverbRun(const float *in, float *out, int frames) {
    if (!effectAwake(in, frames, &effects.plateRest, RATE / 2)) {
        return;
    }
    const int pre = (int)(0.004 * RATE + 0.5);
    const int in1 = PLATE_SAMPLES(142), in2 = PLATE_SAMPLES(107), in3 = PLATE_SAMPLES(379), in4 = PLATE_SAMPLES(277);
    const int apL1 = PLATE_SAMPLES(672), delayL1 = PLATE_SAMPLES(4453), apL2 = PLATE_SAMPLES(1800), delayL2 = PLATE_SAMPLES(3720);
    const int apR1 = PLATE_SAMPLES(908), delayR1 = PLATE_SAMPLES(4217), apR2 = PLATE_SAMPLES(2656), delayR2 = PLATE_SAMPLES(3163);
    float decay = 0.2f + 0.78f * REVERB_ROOM;
    if (effects.reverbTime != 1.f) {
        decay = fminf(powf(decay, 1.f / effects.reverbTime), 0.97f);
    }
    const float wet = REVERB_LEVEL * effects.reverbLevel / (1.f + 0.2f * REVERB_WIDTH), same = wet * (0.5f + 0.5f * REVERB_WIDTH), other = wet * (0.5f - 0.5f * REVERB_WIDTH);
    float (*P)[PLATE_LINE] = effects.plate, dampL = effects.dampL, dampR = effects.dampR, loudest = 0.f;
    unsigned at = effects.at;

/* the sample that went into a line n samples ago; its content seen from the read end of a line of length n, `tap` samples after the oldest */
#define PLATE_AGO(line, n) P[line][(at - (unsigned)(n)) & (PLATE_LINE - 1)]
#define PLATE_TAP(line, n, tap) PLATE_AGO(line, (n) - 1 - PLATE_SAMPLES(tap))
#define PLATE_ALLPASS(x, line, n, g) do { float old = PLATE_AGO(line, n), into = (x) + old * (g); P[line][at] = into; (x) = old - into * (g); } while (0)
    for (int i = 0; i < frames; i++, at = (at + 1) & (PLATE_LINE - 1)) {
        float x = PLATE_AGO(PLATE_PRE, pre);
        P[PLATE_PRE][at] = in[i] * 0.6f;
        PLATE_ALLPASS(x, PLATE_IN1, in1, 0.75f);
        PLATE_ALLPASS(x, PLATE_IN2, in2, 0.75f);
        PLATE_ALLPASS(x, PLATE_IN3, in3, 0.625f);
        PLATE_ALLPASS(x, PLATE_IN4, in4, 0.625f);

        /* the two halves of the tank feed each other; the right one gets the left one's newest output */
        float l = x + decay * PLATE_AGO(PLATE_DELAY_R2, delayR2 + 1);
        PLATE_ALLPASS(l, PLATE_AP_L1, apL1, 0.7f);
        P[PLATE_DELAY_L1][at] = l;
        dampL += (1.f - REVERB_DAMP) * (PLATE_AGO(PLATE_DELAY_L1, delayL1) - dampL);
        l = decay * dampL;
        PLATE_ALLPASS(l, PLATE_AP_L2, apL2, 0.5f);
        P[PLATE_DELAY_L2][at] = l;

        float r = x + decay * PLATE_AGO(PLATE_DELAY_L2, delayL2);
        PLATE_ALLPASS(r, PLATE_AP_R1, apR1, 0.7f);
        P[PLATE_DELAY_R1][at] = r;
        dampR += (1.f - REVERB_DAMP) * (PLATE_AGO(PLATE_DELAY_R1, delayR1) - dampR);
        r = decay * dampR;
        PLATE_ALLPASS(r, PLATE_AP_R2, apR2, 0.5f);
        P[PLATE_DELAY_R2][at] = r;

        float left = PLATE_TAP(PLATE_DELAY_R1, delayR1, 266) + PLATE_TAP(PLATE_DELAY_R1, delayR1, 2974) - PLATE_TAP(PLATE_AP_R2, apR2, 1913)
                   + PLATE_TAP(PLATE_DELAY_R2, delayR2, 1996) - PLATE_TAP(PLATE_DELAY_L1, delayL1, 1990) - PLATE_TAP(PLATE_AP_L2, apL2, 187)
                   - PLATE_TAP(PLATE_DELAY_L2, delayL2, 1066);
        float right = PLATE_TAP(PLATE_DELAY_L1, delayL1, 353) + PLATE_TAP(PLATE_DELAY_L1, delayL1, 3627) - PLATE_TAP(PLATE_AP_L2, apL2, 1228)
                    + PLATE_TAP(PLATE_DELAY_L2, delayL2, 2673) - PLATE_TAP(PLATE_DELAY_R1, delayR1, 2111) - PLATE_TAP(PLATE_AP_R2, apR2, 335)
                    - PLATE_TAP(PLATE_DELAY_R2, delayR2, 121);
        out[i * 2] += left * same + right * other;
        out[i * 2 + 1] += right * same + left * other;
        loudest = fmaxf(loudest, fabsf(left) + fabsf(right));
    }
#undef PLATE_AGO
#undef PLATE_TAP
#undef PLATE_ALLPASS
    effects.at = at;
    effects.dampL = dampL;
    effects.dampR = dampR;
    effects.plateRest = loudest > EFFECT_QUIET ? 0 : effects.plateRest + frames;
    if (effects.plateRest > RATE / 2 || !isfinite(dampL + dampR)) { /* an invalid number would never leave the tank */
        memset(effects.plate, 0, sizeof effects.plate);
        effects.dampL = effects.dampR = 0.f;
        effects.plateRest = RATE;
    }
}

static void chorusRun(const float *in, float *out, int frames) {
    long long clock = effects.clock;
    effects.clock += frames;
    if (!effectAwake(in, frames, &effects.chorusRest, 512)) {
        return;
    }
    const int depth = (int)(fmin(CHORUS_DEPTH_MS * effects.chorusDepth, 10.0) / 1000.0 * RATE) / 2; /* 512 samples are kept */
    const double rate = CHORUS_HZ * effects.chorusRate * CHORUS_STEP / RATE;
    if (rate != effects.rate) { /* go on from where they are */
        double steps = (double)(clock / CHORUS_STEP);
        effects.turn = fmod(effects.turn + fmod(steps * effects.rate, 1.0) - fmod(steps * rate, 1.0) + 1.0, 1.0);
        effects.rate = rate;
    }
    const float wet = CHORUS_LEVEL * effects.chorusLevel / 3.f, same = wet * 5.5f, other = wet * -4.5f;
    float *line = effects.line, copy[3][BLOCK];
    memcpy(line + 512, in, (size_t)frames * sizeof(float));
    for (int v = 0; v < 3; v++) {
        float last = effects.last[v], fraction = 0.f;
        const float *from = line;
        for (int i = 0, next = 0; i < frames; i++) {
            if (i == next) { /* a new position each time the clock passes a multiple of CHORUS_STEP */
                long long now = clock + i, step = now / CHORUS_STEP;
                int late = (int)(now % CHORUS_STEP);
                double swing = sin(6.283185307179586 * (fmod((double)(step + 1) * rate, 1.0) + effects.turn + v / 3.0));
                double position = 512 + i - late - (1 + depth) + swing * depth;
                int whole = (int)position;
                fraction = (float)(position - whole);
                from = line + whole + late - i;
                next = i + CHORUS_STEP - late;
            }
            last = from[i] + fraction * (from[i + 1] - last);
            copy[v][i] = last;
        }
        effects.last[v] = isfinite(last) && fabsf(last) > 1e-15f ? last : 0.f;
    }
    for (int i = 0; i < frames; i++) {
        float a = copy[0][i] + copy[2][i], b = copy[1][i] + copy[2][i];
        out[i * 2] += a * same + b * other;
        out[i * 2 + 1] += b * same + a * other;
    }
    memmove(line, line + frames, 512 * sizeof(float));
    effects.chorusRest += frames;
}

#endif /* SHARKSYNTH_EFFECTS_H */
