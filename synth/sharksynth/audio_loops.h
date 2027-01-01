/* audio_loops.h - Many voices on a key that only repeat the same sample loop are rendered as one.
 *
 * The sum of several copies of a loop is again a loop of that length. Once voices of the same region, channel and envelope segment are inside their loop,
 * they are mixed into the loop buffer of a group, and one voice (LoopGroup.voice) plays that. Their volumes keep the same ratio to each other because all of
 * them decay at the same rate. The cost then depends on the notes that start and end, not on the ones that are held.
 *
 * A merged voice stays in its slot and in the active list, so stealing, releases and counts work as before; it is just not rendered. Its struct keeps the state
 * from when it was merged. Everything that changes a single voice calls loopLeave() first (slotVoiceForChange does), which brings the state up to date and
 * takes it out of the mix.
 * Everything here works on one key at a time, by the thread that has that key. */
#ifndef SHARKSYNTH_AUDIO_LOOPS_H
#define SHARKSYNTH_AUDIO_LOOPS_H

#include <math.h>
#include "audio_config.h"
#include "audio_midi.h"

static void killVoice(int voiceIdx) {
    tsf_voice_kill(&audioEngine.soundFont->voices[voiceIdx]);
    audioEngine.voiceOwner[voiceIdx] = VOICE_DEAD;
}

#if defined(TSF_HAVE_LANES)
#define LOOP_GROUPS 64              /* per key */
#define LOOP_PAD 128
#define LOOP_MAX 65536              /* longest loop that is merged, samples */
#define LOOP_MEMORY (128 << 20)     /* bytes for all loop buffers together */
#define LOOP_LIFE 4                 /* a voice has to go on for this many loop lengths, or mixing it in does not pay */
#define LOOP_BUDGET 131072          /* samples mixed in per key and block; spreads the work when many voices reach their loop at once */
#define LOOP_CENTS 20.f             /* filter cutoffs that count as the same */
#define LOOP_GRID_CENTS 300.f       /* a cutoff between two groups this far apart is mixed into both in proportion, like in tsf_bank_add */
#define LOOP_WANTED 256             /* per key */
/* A group costs as much as a voice, and mixing into it one pass over the loop, so this many voices have to want a new one. */
#define LOOP_MIN_MEMBERS(period) (4 + (period) / 1024)
#define LOOP_TEND_BLOCKS 8          /* how often members are checked for the end of their segment */
#define LOOP_RETRY_BLOCKS 12        /* how often a voice that could not be merged asks again */

typedef struct {
    double shift;
    float weight;
} LoopPart;

typedef struct {
    int count;                      /* members */
    int channel;
    int period;
    int segment;                    /* of the members' volume envelopes */
    const struct tsf_region *source;
    struct tsf_voice voice;
    struct tsf_region region;       /* source with the loop in buffer instead of the SoundFont */
    VoiceTiming timing;             /* the base values channel controllers are applied to */
    float *buffer;
    int capacity;
    LoopPart *pending;              /* voices to be taken out of the mix before the next block */
    int numPending;
    int maxPending;
} LoopGroup;

static LoopGroup loopGroups[128][LOOP_GROUPS];
static uint64_t loopGroupsUsed[128]; /* bit per group; the rest of a group only means something while it is set */
static uint32_t loopGroupIds[128][LOOP_GROUPS]; /* hash of what all members have in common, see loopTryMerge */
static uint32_t loopClock[128];                /* samples rendered per key; only differences matter */
typedef struct { uint32_t id, since; int count; } LoopWanted;
static LoopWanted loopWanted[128][LOOP_WANTED]; /* voices that found no group */
static atomic_llong loopMemory;

/* 8-tap windowed sinc for reading between two samples; t = 0..1 */
static void loopShiftTaps(float t, float *taps) {
    float sum = 0.f;
    for (int i = 0; i < 8; i++) {
        float x = (float)(i - 3) - t;
        float a = 3.14159265f * x;
        taps[i] = fabsf(x) < 1e-6f ? 1.f : fabsf(x) >= 4.f ? 0.f : sinf(a) / a * (0.5f + 0.5f * cosf(a * 0.25f));
        sum += taps[i];
    }
    for (int i = 0; i < 8; i++) {
        taps[i] /= sum;
    }
}

/* out[k] += weight * loop[k + shift] for a loop of n >= 128 samples */
TSF_AVX2_FN static void loopMix(float *out, const short *loop, int n, double shift, float weight) {
    int whole = (int)shift;
    float taps[8];
    loopShiftTaps((float)(shift - whole), taps);
    __m256 t[8];
    for (int i = 0; i < 8; i++) {
        taps[i] *= weight * TSF_SAMPLE_SCALE;
        t[i] = _mm256_set1_ps(taps[i]);
    }
    whole %= n;
    for (int k = 0; k < n;) {
        int at = k + whole;
        if (at >= n) {
            at -= n;
        }
        int run = n - 4 - at; /* samples whose taps do not reach across the end of the loop */
        if (run > n - k) {
            run = n - k;
        }
        if (at >= 3 && run >= 8) {
            float part[1024 + 8]; /* as floats, so that the 8 reads below overlap without converting again */
            run = run > 1024 ? 1024 : run & ~7;
            for (int i = 0; i < run + 7; i += 8) {
                __m256i x = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(loop + at - 3 + i)));
                _mm256_storeu_ps(part + i, _mm256_cvtepi32_ps(x));
            }
            const float *src = part;
            for (; run > 0; run -= 8, k += 8, src += 8) {
                __m256 y = _mm256_loadu_ps(out + k);
                for (int i = 0; i < 8; i++) {
                    y = _mm256_fmadd_ps(_mm256_loadu_ps(src + i), t[i], y);
                }
                _mm256_storeu_ps(out + k, y);
            }
            continue;
        }
        float y = 0.f;
        for (int i = 0; i < 8; i++) {
            int j = at + i - 3;
            y += loop[j < 0 ? j + n : j >= n ? j - n : j] * taps[i];
        }
        out[k++] += y;
    }
}

static void loopGroupMix(LoopGroup *g, double shift, float weight) {
    const struct tsf_region *rg = g->source;
    const short *loop = audioEngine.soundFont->fontSamples + rg->loop_start;
    int length = (int)(rg->loop_end - rg->loop_start + 1);
    short repeated[256];
    if (length < 128) {
        for (int i = 0; i < g->period; i++) {
            repeated[i] = loop[i % length];
        }
        loop = repeated;
    }
    loopMix(g->buffer + LOOP_PAD, loop, g->period, shift, weight);
}

static void loopAdvanceEnvelope(struct tsf_voice_envelope *e, uint32_t samples) {
    while (samples > 0 && e->segment < TSF_SEGMENT_DONE) {
        int step = samples < (uint32_t)e->samplesUntilNextSegment ? (int)samples : e->samplesUntilNextSegment;
        if (e->segmentIsExponential) {
            e->level *= powf(e->slopeBlock, (float)(step / TSF_RENDER_EFFECTSAMPLEBLOCK)) * powf(e->slope, (float)(step % TSF_RENDER_EFFECTSAMPLEBLOCK));
        } else {
            e->level += e->slope * step;
        }
        samples -= step;
        if ((e->samplesUntilNextSegment -= step) <= 0) {
            tsf_voice_envelope_nextsegment(e, e->segment, audioEngine.soundFont->outSampleRate);
        }
    }
}

static LoopGroup *loopGroupOf(int voiceIdx) {
    int g = audioEngine.voiceLoop[voiceIdx].group;
    return g < 0 ? NULL : &loopGroups[voiceIdx / audioEngine.voicesPerKey][g];
}

/* Volume envelope of a voice, merged or not. */
static float voiceEnvelopeLevel(int voiceIdx) {
    const struct tsf_voice *voice = &audioEngine.soundFont->voices[voiceIdx];
    const LoopGroup *g = loopGroupOf(voiceIdx);
    if (!g) {
        return voice->ampenv.level;
    }
    uint32_t samples = loopClock[voiceIdx / audioEngine.voicesPerKey] - audioEngine.voiceLoop[voiceIdx].mergedAt;
    if (samples >= (uint32_t)voice->ampenv.samplesUntilNextSegment) {
        return voice->ampenv.segment == TSF_SEGMENT_RELEASE ? 0.f : voice->ampParams.sustain;
    }
    return voice->ampenv.segmentIsExponential
               ? voice->ampenv.level * powf(voice->ampenv.slopeBlock, (float)samples / TSF_RENDER_EFFECTSAMPLEBLOCK)
               : voice->ampenv.level;
}

/* A key without voices has no groups. */
static void loopClearKey(int key) {
    loopGroupsUsed[key] = 0;
}

/* Drops all groups and their memory. */
static void loopFreeAll(void) {
    for (int key = 0; key < 128; key++) {
        loopGroupsUsed[key] = 0;
        for (int i = 0; i < LOOP_GROUPS; i++) {
            LoopGroup *g = &loopGroups[key][i];
            free(g->buffer);
            free(g->pending);
            *g = (LoopGroup){0};
        }
    }
    atomic_store(&loopMemory, 0);
}

static void loopGroupTakeOut(LoopGroup *g, double shift, float weight) {
    g->count--;
    if (weight == 0.f || g->count == 0) {
        return;
    }
    if (g->numPending == g->maxPending) {
        LoopPart *more = realloc(g->pending, (size_t)(g->maxPending * 2 + 32) * sizeof *more);
        if (!more) {
            loopGroupMix(g, shift, -weight);
            return;
        }
        g->pending = more;
        g->maxPending = g->maxPending * 2 + 32;
    }
    g->pending[g->numPending++] = (LoopPart){ shift, weight };
}

/* Position in the loop of a voice, relative to group b, from the one relative to group a. */
static double loopShiftFor(const LoopGroup *a, const LoopGroup *b, double shift) {
    shift = fmod(shift + a->voice.sourceSamplePosition - b->voice.sourceSamplePosition, a->period);
    return shift < 0.0 ? shift + a->period : shift;
}

/* Makes a merged voice an ordinary one again, as if it had been rendered all the time. */
static void loopLeave(int voiceIdx) {
    LoopGroup *g = loopGroupOf(voiceIdx);
    if (!g) {
        return;
    }
    int key = voiceIdx / audioEngine.voicesPerKey;
    VoiceLoop *vl = &audioEngine.voiceLoop[voiceIdx];
    struct tsf_voice *voice = &audioEngine.soundFont->voices[voiceIdx];
    uint32_t samples = loopClock[key] - vl->mergedAt;
    double shift = voice->sourceSamplePosition;
    if (vl->group2 >= 0) {
        LoopGroup *g2 = &loopGroups[key][vl->group2];
        loopGroupTakeOut(g2, loopShiftFor(g, g2, shift), vl->weight2);
    }
    loopGroupTakeOut(g, shift, vl->weight);
    vl->group = vl->group2 = -1;
    vl->retryAt = audioEngine.renderSerial + LOOP_TEND_BLOCKS;
    loopAdvanceEnvelope(&voice->ampenv, samples);
    loopAdvanceEnvelope(&voice->modenv, samples);
    double length = (double)(voice->loopEnd - voice->loopStart + 1);
    voice->sourceSamplePosition = voice->loopStart + fmod(g->voice.sourceSamplePosition - LOOP_PAD + shift, length);
}

/* Channel controllers act on all members alike, so the group's voice follows them like any other. */
static void loopSyncChannels(int key) {
    for (uint64_t left = loopGroupsUsed[key]; left; left &= left - 1) {
        int i = __builtin_ctzll(left);
        LoopGroup *g = &loopGroups[key][i];
        if (audioEngine.dirtyChannelMask & (1 << g->channel)) {
            applyChannelChangesToVoice(&g->voice, &g->timing, &audioEngine.channels[g->channel]);
        }
    }
}

/* Before the key is rendered: ends members that have faded out, lets go of those whose segment ends soon, and updates the mixes. */
static void loopTendKey(int key) {
    if (!loopGroupsUsed[key]) {
        return;
    }
    int first = key * audioEngine.voicesPerKey;
    const int *active = audioEngine.activeVoiceList[key];
    int numActive = audioEngine.activeVoiceCount[key];
    if ((audioEngine.renderSerial + (uint32_t)key) % LOOP_TEND_BLOCKS == 0) {
        for (int i = 0; i < numActive; i++) {
            int vi = first + active[i];
            VoiceLoop *vl = &audioEngine.voiceLoop[vi];
            if (vl->group < 0) {
                continue;
            }
            struct tsf_voice *voice = &audioEngine.soundFont->voices[vi];
            uint32_t samples = loopClock[key] - vl->mergedAt;
            if (voice->ampenv.segment == TSF_SEGMENT_RELEASE) {
                if (voiceEnvelopeLevel(vi) * voice->noteGain < tsf_releaseKill) {
                    /* too quiet to be worth taking out: what is left of it fades away with the group */
                    loopGroups[key][vl->group].count--;
                    if (vl->group2 >= 0) {
                        loopGroups[key][vl->group2].count--;
                    }
                    vl->group = vl->group2 = -1;
                    killVoice(vi);
                }
            } else if (samples + (LOOP_TEND_BLOCKS + 1) * BLOCK >= (uint32_t)voice->ampenv.samplesUntilNextSegment) {
                loopLeave(vi);
            }
        }
    }
    for (uint64_t left = loopGroupsUsed[key]; left; left &= left - 1) {
        int i = __builtin_ctzll(left);
        LoopGroup *g = &loopGroups[key][i];
        if (g->count == 0) {
            loopGroupsUsed[key] &= ~(1ull << i);
            continue;
        }
        if (g->numPending > g->count) { /* fewer left than gone: start over with those */
            memset(g->buffer, 0, (size_t)(g->period + 2 * LOOP_PAD) * sizeof(float));
            for (int j = 0; j < numActive; j++) {
                const VoiceLoop *vl = &audioEngine.voiceLoop[first + active[j]];
                const struct tsf_voice *voice = &audioEngine.soundFont->voices[first + active[j]];
                if (vl->group == i && vl->weight != 0.f) {
                    loopGroupMix(g, voice->sourceSamplePosition, vl->weight);
                } else if (vl->group >= 0 && vl->group2 == i && vl->weight2 != 0.f) {
                    loopGroupMix(g, loopShiftFor(&loopGroups[key][vl->group], g, voice->sourceSamplePosition), vl->weight2);
                }
            }
        } else {
            for (int j = 0; j < g->numPending; j++) {
                loopGroupMix(g, g->pending[j].shift, -g->pending[j].weight);
            }
        }
        g->numPending = 0;
    }
}

static void renderVoiceBent(tsf *sf, struct tsf_voice *voice, float *mono, int start, int length);

/* Plays the groups of a key. */
static void loopRenderKey(int key, struct tsf_lanes *lanes, int frames, float *out) {
    tsf source = *audioEngine.soundFont; /* with a group's buffer in place of the samples */
    for (uint64_t left = loopGroupsUsed[key]; left; left &= left - 1) {
        int i = __builtin_ctzll(left);
        LoopGroup *g = &loopGroups[key][i];
        source.floatSamples = g->buffer;
        if (!tsf_lanes_add(&source, lanes, &g->voice, 0, frames, out)) {
            float mono[BLOCK] = {0};
            renderVoiceBent(&source, &g->voice, mono, 0, frames);
            if (tsf_curveChannels >> (g->voice.playingChannel & 15) & 1) {
                const float *curve = tsf_curve[g->voice.playingChannel & 15];
                for (int s = 0; s < frames; s++) {
                    mono[s] *= curve[s / TSF_RENDER_EFFECTSAMPLEBLOCK];
                }
            }
            mixMono(mono, out, frames, voiceMixOf(&g->voice));
        }
    }
    loopClock[key] += (uint32_t)frames;
}

static uint32_t loopHash(uint32_t h) {
    h = (h ^ h >> 16) * 0x85ebca6bu;
    h = (h ^ h >> 13) * 0xc2b2ae35u;
    return h ^ h >> 16;
}

static LoopGroup *loopGroupNew(int key, int voiceIdx, int period, uint32_t id, float cents) {
    const struct tsf_voice *voice = &audioEngine.soundFont->voices[voiceIdx];
    const struct tsf_region *rg = voice->region;
    int samples = period + 2 * LOOP_PAD;
    float level = 0.f; /* how far the modulation envelope is ahead of the voice's */
    double until = voice->modenv.samplesUntilNextSegment;
    if (cents != 0.f && voice->modenv.slope != 0.f) { /* a cutoff that far from the voice's: the same ramp, but earlier or later */
        level = cents / (float)rg->modEnvToFilterFc;
        until -= level / voice->modenv.slope;
        if (until < BLOCK || until > 1e9) {
            return NULL;
        }
    }
    int index = -1;
    for (int i = 0; i < LOOP_GROUPS; i++) { /* smallest free buffer that is large enough, or else the largest */
        if (loopGroupsUsed[key] >> i & 1) {
            continue;
        }
        int have = loopGroups[key][i].capacity;
        int old = index < 0 ? -1 : loopGroups[key][index].capacity;
        if (index < 0 || (old >= samples ? have >= samples && have < old : have > old)) {
            index = i;
        }
    }
    if (index < 0) {
        return NULL;
    }
    LoopGroup *g = &loopGroups[key][index];
    if (g->capacity < samples) {
        long long more = (long long)(samples - g->capacity) * (long long)sizeof(float);
        if (atomic_fetch_add(&loopMemory, more) + more > LOOP_MEMORY) {
            atomic_fetch_sub(&loopMemory, more);
            return NULL;
        }
        free(g->buffer);
        g->buffer = malloc((size_t)samples * sizeof(float));
        if (!g->buffer) {
            atomic_fetch_sub(&loopMemory, (long long)samples * (long long)sizeof(float));
            g->capacity = 0;
            return NULL;
        }
        g->capacity = samples;
    }
    memset(g->buffer, 0, (size_t)samples * sizeof(float));
    g->count = g->numPending = 0;
    g->channel = voice->playingChannel;
    g->period = period;
    g->segment = voice->ampenv.segment;
    g->source = rg;
    g->region = *rg;
    g->region.offset = 0;
    g->region.loop_start = LOOP_PAD;
    g->region.loop_end = (unsigned)(LOOP_PAD + period - 1);
    g->region.end = (unsigned)samples;
    g->timing = audioEngine.voiceTiming[voiceIdx];
    g->voice = *voice;
    g->voice.region = &g->region;
    g->voice.loopStart = g->region.loop_start;
    g->voice.loopEnd = g->region.loop_end;
    g->voice.sourceSamplePosition += (double)LOOP_PAD - voice->loopStart;
    g->voice.ampenv.segment = TSF_SEGMENT_DECAY; /* never ends by itself, whatever the members do */
    g->voice.ampenv.samplesUntilNextSegment = 0x7FFFFFFF;
    if (level != 0.f) {
        g->voice.modenv.level += level;
        g->voice.modenv.samplesUntilNextSegment = (int)until;
        g->voice.lowpass.z1 = g->voice.lowpass.z2 = 0.f;
    }
    loopGroupsUsed[key] |= 1ull << index;
    loopGroupIds[key][index] = id;
    return g;
}

/* Samples a voice will probably go on for in its envelope segment. */
static double loopExpectedLife(const struct tsf_voice *voice, const VoiceLoop *vl) {
    if (voice->ampenv.segment == TSF_SEGMENT_RELEASE) {
        float now = voice->ampenv.level * voice->noteGain;
        return now > tsf_releaseKill ? logf(tsf_releaseKill / now) / logf(voice->ampenv.slopeBlock) * TSF_RENDER_EFFECTSAMPLEBLOCK : 0.0;
    }
    double life = vl->endSec > audioEngine.pos ? (vl->endSec - audioEngine.pos) * RATE / audioEngine.blockSpeed : 1e9;
    return life < voice->ampenv.samplesUntilNextSegment ? life : voice->ampenv.samplesUntilNextSegment;
}

/* Counts one more voice that would join a group like `want`; true once there are enough of them. Everyone asks once in LOOP_RETRY_BLOCKS. */
static int loopGroupPays(int key, uint32_t want, int period) {
    LoopWanted *w = &loopWanted[key][want % LOOP_WANTED];
    if (w->id != want || audioEngine.renderSerial - w->since >= LOOP_RETRY_BLOCKS) {
        *w = (LoopWanted){ .id = want, .since = audioEngine.renderSerial };
    }
    return ++w->count >= LOOP_MIN_MEMBERS(period);
}

/* After an ordinary voice has been rendered to the end of the block without its filter state in a lane: merges it if that pays. budget: samples this key may
 * still mix in this block. */
static void loopTryMerge(int key, int voiceIdx, int *budget) {
    VoiceLoop *vl = &audioEngine.voiceLoop[voiceIdx];
    struct tsf_voice *voice = &audioEngine.soundFont->voices[voiceIdx];
    const struct tsf_region *rg = voice->region;
    int segment = voice->ampenv.segment;
    vl->retryAt = audioEngine.renderSerial + LOOP_RETRY_BLOCKS;
    if (voice->loopStart >= voice->loopEnd || voice->loopEnd >= rg->end || voice->loopStart != rg->loop_start || voice->loopEnd != rg->loop_end ||
        voice->lowpass.isControlled || rg->modLfoToPitch || rg->modEnvToPitch || voice->vibToPitch != 0.f || rg->modLfoToVolume || rg->modLfoToFilterFc) {
        return;
    }
    if (voice->sourceSamplePosition < voice->loopStart) {
        double blocks = (voice->loopStart - voice->sourceSamplePosition) / (voice->pitchRatio * BLOCK);
        vl->retryAt = audioEngine.renderSerial + (blocks < 1e6 ? (uint32_t)blocks : 1000000u);
        return;
    }
    if (segment < TSF_SEGMENT_DECAY || segment > TSF_SEGMENT_RELEASE || voice->noteGain < 1e-6f ||
        voice->ampenv.samplesUntilNextSegment < 2 * (LOOP_TEND_BLOCKS + 1) * BLOCK) {
        return;
    }
    int period = (int)(voice->loopEnd - voice->loopStart + 1);
    if (period < 128) {
        period *= (127 + period) / period;
    }
    if (period > LOOP_MAX) {
        return;
    }
    if (loopExpectedLife(voice, vl) * voice->pitchRatio < (double)LOOP_LIFE * period) {
        if (segment == TSF_SEGMENT_RELEASE) {
            vl->retryAt = audioEngine.renderSerial + 0x40000000u; /* it only gets shorter */
        }
        return;
    }
    if (*budget < period && *budget < LOOP_BUDGET) {
        vl->retryAt = audioEngine.renderSerial;
        return;
    }

    uint32_t regionId = (uint32_t)(rg - audioEngine.soundFont->presets[voice->playingPreset].regions) + loopHash((uint32_t)voice->playingPreset); /* presets of merged and sfz fonts can have any number of regions */
    uint32_t id = loopHash(loopHash(regionId) + (uint32_t)(voice->playingChannel << 8 | segment << 4 | voice->modenv.segment));
    /* the groups with the nearest cutoffs on both sides */
    LoopGroup *g = NULL, *g2 = NULL;
    float toCents = (float)rg->modEnvToFilterFc;
    float gain = voice->ampenv.level < 1e-6f ? 0.f : voice->ampenv.level * voice->noteGain; /* silent: nothing to mix */
    float below = -LOOP_GRID_CENTS - 1.f, above = LOOP_GRID_CENTS + 1.f;
    for (uint64_t left = loopGroupsUsed[key]; left; left &= left - 1) {
        int i = __builtin_ctzll(left);
        LoopGroup *other = &loopGroups[key][i];
        const struct tsf_voice *gv = &other->voice;
        if (loopGroupIds[key][i] != id || other->source != rg || other->channel != voice->playingChannel ||
            other->segment != segment || gv->pitchRatio != voice->pitchRatio || gv->ampenv.slope != voice->ampenv.slope ||
            gv->modenv.segment != voice->modenv.segment || gv->lowpass.QInv != voice->lowpass.QInv || !sameMix(voiceMixOf(gv), voiceMixOf(voice)) ||
            (gain > 0.f && (gv->ampenv.level < 1e-6f || gv->noteGain < 1e-6f))) {
            continue;
        }
        int until = gv->modenv.samplesUntilNextSegment < voice->modenv.samplesUntilNextSegment ? gv->modenv.samplesUntilNextSegment
                                                                                              : voice->modenv.samplesUntilNextSegment;
        if (fabsf((gv->modenv.slope - voice->modenv.slope) * (float)until * toCents) > LOOP_GRID_CENTS / 3) {
            continue; /* the cutoffs drift apart */
        }
        float cents = (gv->modenv.level - voice->modenv.level) * toCents;
        if (cents <= 0.f && cents > below) {
            below = cents;
            g = other;
        }
        if (cents >= 0.f && cents < above) {
            above = cents;
            g2 = other;
        }
    }
    if (g2 && above <= LOOP_CENTS && above <= -below) {
        g = g2;
        g2 = NULL;
    } else if (g && below >= -LOOP_CENTS) {
        g2 = NULL;
    } else if (!g || !g2 || above - below > LOOP_GRID_CENTS * 1.1f) {
        uint32_t want = loopHash(id + (uint32_t)(int)floorf(voice->modenv.level * toCents / LOOP_GRID_CENTS));
        if (!loopGroupPays(key, want, period)) {
            return;
        }
        int alone = !g && !g2;
        if (alone) {
            g = loopGroupNew(key, voiceIdx, period, id, 0.f);
        } else if (g) {
            above = below + LOOP_GRID_CENTS;
            g2 = loopGroupNew(key, voiceIdx, period, id, above);
        } else {
            below = above - LOOP_GRID_CENTS;
            g = loopGroupNew(key, voiceIdx, period, id, below);
        }
        if (!g || (!g2 && !alone)) {
            return;
        }
    }

    float part2 = g2 ? -below / (above - below) : 0.f;
    double shift = fmod((voice->sourceSamplePosition - voice->loopStart) - (g->voice.sourceSamplePosition - LOOP_PAD), period);
    if (shift < 0.0) {
        shift += period;
    }
    vl->group = (int16_t)(g - loopGroups[key]);
    vl->group2 = (int16_t)(g2 ? g2 - loopGroups[key] : -1);
    vl->weight = gain > 0.f ? gain * (1.f - part2) / (g->voice.ampenv.level * g->voice.noteGain) : 0.f;
    vl->weight2 = g2 && gain > 0.f ? gain * part2 / (g2->voice.ampenv.level * g2->voice.noteGain) : 0.f;
    vl->mergedAt = loopClock[key];
    g->count++;
    if (vl->weight != 0.f) {
        loopGroupMix(g, shift, vl->weight);
        *budget -= period;
    }
    if (g2) {
        g2->count++;
        if (vl->weight2 != 0.f) {
            loopGroupMix(g2, loopShiftFor(g, g2, shift), vl->weight2);
            *budget -= period;
        }
    }
    voice->sourceSamplePosition = shift;
}
#else
#define LOOP_BUDGET 0
static float voiceEnvelopeLevel(int voiceIdx) { return audioEngine.soundFont->voices[voiceIdx].ampenv.level; }
static void loopLeave(int voiceIdx) { (void)voiceIdx; }
static void loopClearKey(int key) { (void)key; }
static void loopFreeAll(void) {}
static void loopSyncChannels(int key) { (void)key; }
static void loopTendKey(int key) { (void)key; }
static void loopRenderKey(int key, struct tsf_lanes *lanes, int frames, float *out) { (void)key, (void)lanes, (void)frames, (void)out; }
static void loopTryMerge(int key, int voiceIdx, int *budget) { (void)key, (void)voiceIdx, (void)budget; }
#endif

#endif /* SHARKSYNTH_AUDIO_LOOPS_H */
