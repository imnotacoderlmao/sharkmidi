/* limiter.h - sharksynth: master volume, compressor (compressor.h) and the lookahead peak limiter. Keeps the output at LIM_THRESH or below. */
#ifndef SHARKSYNTH_LIMITER_H
#define SHARKSYNTH_LIMITER_H


/* Follows the gain that is needed, `samples` at a time, and tells the lowest one of the last while: that while is short, but after regular hits it lasts until the
 * next one is overdue (then r->watch > LIM_CALM) */
static inline float limiterWatch(LimiterRelease *r, float needed, int samples) {
    if (needed < 0.6f * r->calmLeast) { /* a hit: much louder than just before */
        int gap = r->sinceHit / LIM_PART_SAMPLES;
        if (LIM_PREDICT && gap >= LIM_CALM) {
            int until = gap + gap / 4 + 2, regular = abs(gap - r->gap) <= 1 + r->gap / 5; /* twice the same time between hits */
            r->watch = regular && until < LIM_PARTS ? until : LIM_CALM;
            r->gap = gap;
        }
        r->sinceHit = 0;
    } else if (r->sinceHit < RATE) {
        r->sinceHit += samples;
    }
    r->least[r->pos] = needed < r->least[r->pos] ? needed : r->least[r->pos];
    r->samples += samples;
    if (r->samples >= LIM_PART_SAMPLES) {
        r->samples = 0;
        if (r->watch < LIM_CALM || r->sinceHit > r->watch * LIM_PART_SAMPLES) {
            r->watch = LIM_CALM;
        }
        r->calmLeast = r->watchLeast = 1.f;
        for (int i = 0, at = r->pos; i < r->watch; i++, at = at ? at - 1 : LIM_PARTS - 1) {
            r->watchLeast = r->least[at] < r->watchLeast ? r->least[at] : r->watchLeast;
            if (i == LIM_CALM - 1) {
                r->calmLeast = r->watchLeast;
            }
        }
        r->pos = (r->pos + 1) % LIM_PARTS;
        r->least[r->pos] = 1.f;
    }
    return r->least[r->pos] < r->watchLeast ? r->least[r->pos] : r->watchLeast;
}

#include "compressor.h" /* uses limiterWatch */
#include "spikes.h"
#include "subsonic.h"

/* The gain one sample later if nothing holds it down. The release is slower the more has been turned down lately, which keeps dense music steady.
 * But when more gain would have been fine for a while (see limiterWatch), a loud part is over: then the gain quickly returns to what was needed in that time
 * instead of swelling up slowly under the music that follows. */
static inline float limiterRelax(LimiterRelease *r, float gain, float needed) {
    float relaxed, recovered, target = limiterWatch(r, needed, 1);
#if LIM_ADAPT
    r->depth += ((1.f - gain) - r->depth) * (1.f / (LIM_DEPTH_MS * 0.001f * RATE));
    float weight = r->depth * (1.f / LIM_DEPTH_FULL);
    if (weight > 1.f) {
        weight = 1.f;
    }
    float fast = 1.f / (LIM_REL_FAST_MS * 0.001f * RATE), slow = 1.f / (LIM_REL_SLOW_MS * 0.001f * RATE);
    relaxed = gain + (1.f - gain) * (fast + (slow - fast) * weight);
#else
    relaxed = gain + (1.f - gain) / (LIM_REL_MS * 0.001f * RATE);
#endif
    recovered = gain + (target - gain) / (LIM_RECOVER_MS * 0.001f * RATE);
    if (r->watch > LIM_CALM) { /* another hit is expected: no more gain than the last ones left room for */
        return recovered > gain ? recovered : gain;
    }
    return recovered > relaxed ? recovered : relaxed;
}

/* What a midi sets for everything: volume and balance. It gets there within the block. */
static void applyMaster(float *stereo, int frames) {
    float volume = audioEngine.master[MP_VOLUME] / 16383.f, balance = audioEngine.master[MP_BALANCE], *now = audioEngine.masterNow;
    volume *= volume;
    float to[2] = { balance > 8192.f ? volume * (16383.f - balance) / 8191.f : volume, balance < 8192.f ? volume * balance / 8192.f : volume };
    if (now[0] < 0.f) {
        now[0] = to[0];
        now[1] = to[1];
    }
    for (int e = 0; e < 2; e++) {
        float from = now[e], step = (to[e] - from) / frames;
        now[e] = to[e];
        if (from == 1.f && to[e] == 1.f) {
            continue;
        }
        for (int i = 0; i < frames; i++) {
            stereo[i * 2 + e] *= from + step * (i + 1);
        }
    }
}

/* Master volume, then the compressor and the limiter */
static void applyOutputLimiter(float *stereo, int frames) {
    const float thresh = LIM_THRESH;
    applyMaster(stereo, frames);
    if (audioEngine.bypassLimiter) {
        for (int i = 0; i < frames * 2; i++) {
            stereo[i] *= audioSettings.volume;
        }
        return;
    }

    int adaptive = atomic_load_explicit(&spikesEnabled, memory_order_relaxed);
    for (int i = 0; i < frames; i++) {
        float x[2] = { stereo[i * 2] * audioSettings.volume, stereo[i * 2 + 1] * audioSettings.volume };
        subsonicRun(x);
        if (adaptive || spikes.mix > 0.f) { /* switched off, it fades out first */
            spikesRun(x, adaptive);
        } else {
            spikes.ready = 0; /* it starts afresh */
        }
        if (COMPRESSOR) {
            compressorRun(x);
        }

        float peak = fmaxf(fabsf(x[0]), fabsf(x[1]));
        float needed = peak > thresh ? thresh / peak : 1.f;
        audioEngine.limNeed[audioEngine.limNeedIdx] = needed;
        audioEngine.limNeedIdx = (audioEngine.limNeedIdx == LA) ? 0 : (audioEngine.limNeedIdx + 1);

        float minNeeded = 1.f;
        for (int k = 0; k <= LA; k++) {
            if (audioEngine.limNeed[k] < minNeeded) {
                minNeeded = audioEngine.limNeed[k];
            }
        }

        float relax = limiterRelax(&audioEngine.limRelease, audioEngine.limGain, needed);
        audioEngine.limGain = minNeeded < relax ? minNeeded : relax;
        audioEngine.limGainSum += audioEngine.limGain - audioEngine.limGainHist[audioEngine.limGainIdx];
        audioEngine.limGainHist[audioEngine.limGainIdx] = audioEngine.limGain;
        audioEngine.limGainIdx = (audioEngine.limGainIdx == LA - 1) ? 0 : (audioEngine.limGainIdx + 1);

        float smoothedGain = (float)(audioEngine.limGainSum / LA);
        for (int e = 0; e < 2; e++) {
            stereo[i * 2 + e] = audioEngine.limDelay[audioEngine.limDelayIdx][e] * smoothedGain;
            audioEngine.limDelay[audioEngine.limDelayIdx][e] = x[e];
        }
        audioEngine.limDelayIdx = (audioEngine.limDelayIdx == LA - 1) ? 0 : (audioEngine.limDelayIdx + 1);
    }
}

#endif /* SHARKSYNTH_LIMITER_H */
