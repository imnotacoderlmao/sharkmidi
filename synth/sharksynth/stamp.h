/* stamp.h - the stamp synth: plays piles of notes without a voice per note.
 *
 * All notes of one key + sample sound the same, just started at different times. So they are played as one convolution: a list of note starts
 * with the sound of one note, the "stamp". Every kind of note has two stamps, held and fading after release (a release is an exponential fade,
 * so one stamp fits every note length). They are stored as spectra per slice of age: 512 samples up to 4 blocks old, 2048 up to 16 blocks, then 8192.
 * A note costs something when it starts and ends, and next to nothing in between.
 *
 * Each note is played either here or by a normal voice, from start to end. Voices play it while its key has room for them (they are faster until there
 * are some hundred, see stampCrowd), when few of the key's notes would share its stamp, when that is not ready yet (background threads make them, from half
 * of that crowd on), or when a MIDI event would change its sound before it ends (stamps cannot follow that).
 *
 * With live input (song->held) neither the end of a note nor the next change is known. So:
 *   - the note is held in every tier. What has been worked out ahead when its end comes, up to a slice, is corrected sample by sample (stampRelease),
 *     exactly as it is for known ends, only over a longer stretch.
 *   - a channel that was not heard changing for as long as notes last is expected to stay as it is. When it does change, its held notes go on as voices
 *     (stampsToVoices), the newest ones, as many as there is room for.
 */
#ifndef SHARKSYNTH_STAMP_H
#define SHARKSYNTH_STAMP_H

#include "stamp_fft.h"
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#define STAMP_N 512
#define STAMP_NEVER 0xFFFF
#define STAMP_TIERS 3
#define STAMP_TOP (16 * STAMP_N)
#define STAMP_LEVELS 5         /* bin counts for sound that has faded by 0, 20, 40, 60, 80 dB */
#define STAMP_RING 32768       /* output kept ahead, samples */
#ifndef STAMP_SPREAD
#define STAMP_SPREAD 2         /* blocks of samples corrected at once after a note's end */
#endif
#define STAMP_WHEEL 1024       /* blocks ahead for which releases can be planned */
#ifndef STAMP_EPS
#define STAMP_EPS { 5e-4f, 5e-4f, 1e-3f } /* parts of a stamp's spectra quieter than this are skipped */
#define STAMP_EPS_SCARCE 2e-3f /* ...when memory is scarce, see STAMP_ROOMY */
#endif
#ifndef STAMP_PILE
#define STAMP_PILE 256         /* notes sounding on a key from which on stamps are faster than voices. They start earlier if notes would be stolen before, see stampCrowd */
#endif
#define STAMP_LEAST 16         /* ...but not below this many */
#define STAMP_BUILDERS 3       /* threads that make stamps */
#define STAMP_WARP_DELAY 128  /* samples a bent channel's stamps are late, to have room to move */
#define STAMP_WARP_LEAK 8192.f /* samples the drift of the bending takes to die away; what stays bent for longer is in the stamps' pitch */
#define STAMP_MAX_SEC 10.f     /* longer notes with a known end are left to voices. releases are planned in the wheel, so this stays below STAMP_WHEEL blocks */
#define STAMP_OPEN_SEC 64.f    /* length of the stamps for notes whose end is not known yet; a note that outlasts it goes on as a voice */
#define STAMP_MAX_RELEASE 16.f /* sounds that ring longer after their note are left to voices */
#define STAMP_MB 1024          /* memory for stamps and the notes on them; beyond, notes are left to voices. SHARKSYNTH_STAMP_MB sets another limit, 0: none */
#define STAMP_UNUSED_SEC 15    /* sounds not needed for this long are let go of */
#define STAMP_QUIET 2e-3f      /* released notes end when they have faded this far below the loudest ones */
#define STAMP_ENV_STEP TSF_RENDER_EFFECTSAMPLEBLOCK /* samples between changes of the volume, counted from the note's start: the same as in voices */
#define STAMP_SWEEP_CENTS 200.f /* how far a filter moves after release between the note lengths there are stamps for */
#define STAMP_MIN_GRID 0.03f   /* seconds between such stamps at least */
#define STAMP_ROOMY 0.4f       /* up to this part of the memory limit; beyond, one stamp does for all note lengths, stamps are less precise and note lists stay small */
#define STAMP_MIN_ATTACK 0.005f /* ...and in the attack of the filter's envelope */
#define STAMP_HOLDS -1.f       /* StampSound.releaseSec: the release changes only the volume */
#define STAMP_KINDS_PER_KEY 384
#define STAMP_BUSES 17         /* 0: notes whose channel volume stays as it is, 1 + channel: those that follow it while they sound */
#define STAMP_SPANS 64         /* stretches of time in which a channel's volume moves, known in advance */
#define STAMP_SPAN_GAP 0.5     /* changes closer than this are one stretch */
#define STAMP_PEDALS 256
#define STAMP_LOOKAHEAD 9.0    /* seconds of MIDI events known in advance */
#define STAMP_CHANGES 256
#define STAMP_CUT_FADE 512     /* samples: how fast notes end that no voice takes over */
#define STAMP_WARM 256         /* samples a voice is rendered in advance when it takes over, for its filter */
#define STAMP_CLASSES 8        /* sizes of list spectra: eighths of a full one */
#define STAMP_NOTE_BINS 1024   /* a list becomes a spectrum when it has more notes than one for this many bins: that is faster, but takes memory */
#define STAMP_NOTE_BINS_SCARCE 32
#define STAMP_FINE 4           /* groups of 8 bins less than this many halvings below the loudest are stored in 12 bits */
#define STAMP_FREE 8           /* unused ones of each size kept per thread */
#define STAMP_AVX __attribute__((target("avx2,fma,f16c")))

static const int stampSize[STAMP_TIERS] = { STAMP_N, 4 * STAMP_N, STAMP_TOP };
static const int stampEvery[STAMP_TIERS] = { 1, 4, 16 };
static const int stampLo[STAMP_TIERS] = { 0, 4 * STAMP_N, STAMP_TOP };
static const int stampHi[STAMP_TIERS] = { 4 * STAMP_N, STAMP_TOP, 1 << 30 };
static const int stampFirst[STAMP_TIERS] = { 0, 1, 1 };
static const float stampEps[STAMP_TIERS] = STAMP_EPS;

typedef struct {
    const uint8_t *shift;     /* for every 8 bins: how far below `scale` they are, in halvings */
    const uint8_t *bin;       /* 8 real and 8 imaginary parts in turn, 12 bits each in loud groups, 8 bits in others */
    int fine;                 /* groups shifted by less than this are the loud ones */
    int bytes;                /* of shift and bin */
    float scale;
    int bins[STAMP_LEVELS];
} StampPart;

typedef struct StampSound {
    struct StampSound *next;
    int key;
    const RegionInfo *region;
    double pitch;
    uint64_t shape; /* the channel's filter, envelope and vibrato settings it is made with, see stampShape */
    float minSec, maxSec; /* lengths of the notes it is for */
    float releaseSec; /* the released sound is that of a note this long: exact for all lengths unless the release moves the filter, see stampReleaseGrid */
    atomic_int ready;
    int precise;
    float fade;                     /* release: exponent per sample */
    float fadeSlice[STAMP_TIERS];   /* over a slice */
    int releaseSamples, parts[STAMP_TIERS], heldBins[STAMP_TIERS], releasedBins[STAMP_TIERS];
    long bytes;
    short *wave, *releasedWave; /* for the direct parts: the held sound without its volume envelope; what follows a release at releasedFrom, NULL if that is the same */
    int releasedFrom;
    float waveScale;
    int loudestAt; /* when its envelope is at its highest */
    uint16_t *env; int waveLen; /* 65535: full volume; samples in wave, silence after them */
    void *memory; size_t memoryBytes; /* one block for all of it */
    StampPart *held[STAMP_TIERS], *released[STAMP_TIERS];
} StampSound;

typedef struct { /* some notes of a slice of time: listed in the key's pool. Once they are many, as a spectrum (16 bit floats), and only the ones not in it yet are listed. */
    uint16_t *spec;
    float scale, noteScale; /* of the spectrum and of the listed notes */
    int count, listed, numListed;
} StampList;

typedef struct { /* the notes that started in one slice of time */
    int group;
    float loudest; /* of the released ones, now */
    StampList held, released;
} StampSlot;

typedef struct StampKind {
    struct StampKind *next;
    StampSound *sound;
    int pan, phase, live, sounding, lastUsed, numEvents, bus;
    uint16_t sends;
    int parts; float gains[TSF_MIX_PARTS]; /* of the mix it goes to: 2 without sends */
    float loudest;
    StampSlot *slots[STAMP_TIERS];
    int wheel[STAMP_WHEEL];
} StampKind;

typedef struct { StampKind *kind; int offset, length /* 0: open */; float amp; uint8_t fraction; int open; } StampNote; /* starts `fraction` eighths of a sample after offset */
typedef struct { int next, start, length; union { int impulse, done; }; float amp; uint16_t edge; uint8_t tier, move /* 1: between the lists, 2: a correction without a release */, fraction; } StampEvent;

typedef struct { /* live input: a note that is held, once per region of its sound */
    StampKind *kind;
    long long clock;           /* of its start */
    uint32_t order;            /* see NoteEnd */
    int next, start, impulse[STAMP_TIERS];
    float amp, gain;           /* gain: without the channel's and the velocity's */
    uint8_t fraction, velocity, last; /* last: of the note's regions */
} StampOpen;
typedef struct { int open, length, fade; } StampEnd; /* fade: 0 released, otherwise it is taken out within so many samples, 1 for at once */

typedef struct { int next; uint16_t pos /* in eighths of a sample */, amp; /* 16 bit float */ } StampImpulse;

typedef struct {
    StampKind *kinds;
    StampSound *sounds;
    int numKinds, live, sounding;
    StampNote *notes; int numNotes, capNotes;
    StampEvent *events; int capEvents, freeEvent;
    StampImpulse *impulses; int capImpulses, freeImpulse;
    /* live input */
    StampOpen *open; int capOpen, freeOpen, numOpen, openHead[16], openTail[16], openCount[16]; /* the oldest first, by channel. counts are in notes */
    StampEnd *ends; int numEnds, capEnds;
} StampKey;

typedef struct { /* what a thread adds up for one bus */
    float *ring[TSF_MIX_PARTS], *spec[STAMP_TIERS][TSF_MIX_PARTS][2] /* real and imaginary */;
    int top[STAMP_TIERS][TSF_MIX_PARTS]; /* bins in use */
} StampBus;

typedef struct { /* per thread */
    StampBus *bus[STAMP_BUSES]; /* made when first used */
    float *re, *im, *fftIn;
    float *fftWork;
    float *tmpRe, *tmpIm;
    uint16_t *freeSpec[STAMP_TIERS][STAMP_CLASSES + 1][STAMP_FREE];
    int numFree[STAMP_TIERS][STAMP_CLASSES + 1];
} StampWorker;

static struct {
    int available, full, roomy, stopping, frames, idleBlocks;
    atomic_int active; /* some notes are sounding */
    int block;
    atomic_int nextPhase;
    StampKey keys[128];
    StampWorker workers[MAXWORK + 1];
    float *ring[STAMP_BUSES][STAMP_TIERS][TSF_MIX_PARTS];
    int buses[STAMP_BUSES], numBuses; /* those that exist */
    float busGain[STAMP_BUSES];       /* as of the last block */
    /* file playback: when channel volumes move and pedals are, from the events read ahead */
    struct { double from, to; } spans[16][STAMP_SPANS]; int spanHead[16], spanCount[16];
    struct { double sec; uint8_t down; } pedals[16][STAMP_PEDALS]; int pedalHead[16], pedalCount[16];
    uint8_t pedalScan[16], pedalNow[16];
    uint16_t automated;               /* live input: channels whose volume was heard moving */
    /* aggressive_convolution: the channels that are bent on the output, the pitch their stamps are made at, and the delay line that bends */
    uint16_t warp;
    float centre[16], meanBend[16];
    /* drift: how many samples the bent sound is ahead, for the block before's last STAMP_WARP_DELAY samples and then this block's */
    struct { float line[TSF_MIX_PARTS][2 * STAMP_WARP_DELAY + STAMP_N]; float drift[STAMP_WARP_DELAY + STAMP_N]; } warps[16];
    float tail[TSF_MIX_PARTS][STAMP_N]; int tailLeft;
    StampFft fft[STAMP_TIERS];
    /* background thread */
    SDL_Thread *builders[STAMP_BUILDERS]; int numBuilders; SDL_mutex *lock; SDL_cond *wake, *idle;
    StampSound *queue[4096]; int numQueued, building, quit; /* building: how many are in the making */
    StampWorker buildWorkers[STAMP_BUILDERS];
    atomic_llong bytes, listBytes; long long maxBytes; atomic_int trim;
    /* coming changes of each channel */
    EventReader scan; int scanning, hasEvent, pitch[16]; MidiEvent event; double scannedSec; uint8_t cc[16][128];
    double changes[16][STAMP_CHANGES]; int changeHead[16], changeCount[16];
    /* live input, in sampleClock */
    long long changedAt[16];   /* when each channel last changed while it was heard, 0: never */
    _Atomic long long playedAt[16]; /* its last note */
} stamps;
static atomic_int stampsEnabled = 1;

/* zeroed, for alignedFree */
static float *stampAlloc(size_t floats) {
    size_t bytes = (floats * sizeof(float) + 63) & ~(size_t)63;
    float *p = alignedAlloc(bytes);
    if (!p) abort();
    memset(p, 0, bytes);
    return p;
}

/* Seconds a sound can still be heard after its release: a recording without a loop ends by itself, whatever its release time says */
/* CC71 to CC78 except the vibrato's depth: what stamps are made with, a byte each */
enum { SHAPE_CUTOFF, SHAPE_RESONANCE, SHAPE_ATTACK, SHAPE_DECAY, SHAPE_RELEASE, SHAPE_VIBRATO_RATE, SHAPE_VIBRATO_DELAY };
static inline int shapeAt(uint64_t shape, int which) { return (int)(shape >> 8 * which & 255); }

static uint64_t stampShape(const ChannelState *ch, const struct tsf_region *rg) {
    int vibrato = rg->vibLfoToPitch != 0; /* without one its settings are no reason for another stamp */
    return (uint64_t)ch->cutoff | (uint64_t)ch->resonance << 8 | (uint64_t)ch->attack << 16 | (uint64_t)ch->decay << 24 | (uint64_t)ch->release << 32 |
           (uint64_t)(vibrato ? ch->vibratoRate : 64) << 40 | (uint64_t)(vibrato ? ch->vibratoDelay : 64) << 48;
}

/* A channel with nothing but these settings */
static ChannelState stampShapeChannel(uint64_t shape) {
    ChannelState ch;
    memset(&ch, 0, sizeof ch);
    ch.cutoff = (uint8_t)shapeAt(shape, SHAPE_CUTOFF);
    ch.resonance = (uint8_t)shapeAt(shape, SHAPE_RESONANCE);
    ch.attack = (uint8_t)shapeAt(shape, SHAPE_ATTACK);
    ch.decay = (uint8_t)shapeAt(shape, SHAPE_DECAY);
    ch.release = (uint8_t)shapeAt(shape, SHAPE_RELEASE);
    ch.vibratoRate = (uint8_t)shapeAt(shape, SHAPE_VIBRATO_RATE);
    ch.vibratoDelay = (uint8_t)shapeAt(shape, SHAPE_VIBRATO_DELAY);
    return ch;
}

static float stampRingOut(const RegionInfo *region, int key, double pitch, int releaseSetting) {
    const struct tsf_region *rg = region->region;
    float release = (50.f / TSF_ENVELOPE_DB) * (rg->ampenv.release <= 0 ? TSF_FASTRELEASETIME : rg->ampenv.release) * envelopeTimes(releaseSetting); /* down to -50 dB */
    if (region->isLooped || release < 0.25f) return release;
    double cents = tsf_region_cents(rg, key) + pitch * 100.0;
    float length = (float)((rg->end - rg->offset) / (tsf_timecents2Secsd(cents) * region->pitchOutputFactor) / RATE);
    return length < release ? length : release;
}

/* ---------- making stamps (background thread) ---------- */

STAMP_AVX static void stampToHalf(uint16_t *dst, const float *src, int n, float scale) {
    for (int i = 0; i < n; i += 8) {
        _mm_storeu_si128((__m128i *)(dst + i), _mm256_cvtps_ph(_mm256_mul_ps(_mm256_set1_ps(scale), _mm256_loadu_ps(src + i)), 0));
    }
}

/* faded: how far the sound has faded at least whenever this part is played */
static int stampMakePart(StampWorker *w, int tier, StampPart *part, const float *x, float *peak, float faded, int precise, long *bytes) {
    int size = stampSize[tier], n = size + 1;
    float *re = w->re, *im = w->im, biggest = 0.f;
    memset(re, 0, (n + 15) * sizeof(float));
    memset(im, 0, (n + 15) * sizeof(float));
    stampFftForward(&stamps.fft[tier], x, re, im, n, w->fftWork);
    float *mag = w->bus[0]->ring[0];
    for (int i = 0; i < n; i++) {
        mag[i] = re[i] * re[i] + im[i] * im[i];
        if (mag[i] > biggest) biggest = mag[i];
    }
    biggest = sqrtf(biggest);
    if (biggest / size > *peak) *peak = biggest / size;
    float limit = (precise ? stampEps[tier] : STAMP_EPS_SCARCE) * *peak * size / sqrtf(faded);
    for (int level = 0; level < STAMP_LEVELS; level++, limit *= 10.f) {
        int b = n;
        while (b && mag[b - 1] <= limit * limit) b--;
        part->bins[level] = (b + 7) & ~7;
    }
    int b = part->bins[0];
    if (!b) return 0;
    part->fine = precise ? STAMP_FINE : 0;
    part->scale = biggest / 32752.f; /* they are unpacked as 16 bit numbers */
    uint8_t *shift = calloc(b / 8, 25), *bin = shift + b / 8;
    if (!shift) abort();
    for (int i = 0; i < b; i += 8) {
        float most = 0.f;
        for (int j = i; j < i + 8; j++) most = fmaxf(most, fmaxf(fabsf(re[j]), fabsf(im[j])));
        int e = most > 0.f ? (int)floorf(log2f(biggest / most)) : 60;
        e = e < 0 ? 0 : e > 60 ? 60 : e;
        shift[i / 8] = (uint8_t)e;
        int fine = e < part->fine;
        float scale = (fine ? 2047.f : 32752.f / 256.f) / biggest * ldexpf(1.f, e);
        for (int j = 0; j < 16; j++) {
            int v = (int)lrintf((j < 8 ? re[i + j] : im[i + j - 8]) * scale);
            if (!fine) {
                *bin++ = (uint8_t)(v > 127 ? 127 : v < -127 ? -127 : v);
            } else if (j & 1) {
                bin[1] |= (uint8_t)((v & 15) << 4);
                bin[2] = (uint8_t)(v >> 4);
                bin += 3;
            } else {
                bin[0] = (uint8_t)v;
                bin[1] = (uint8_t)(v >> 8 & 15);
            }
        }
    }
    part->bin = shift + b / 8;
    part->bytes = (int)(bin - shift);
    *bytes += part->bytes;
    part->shift = shift;
    return b;
}

static void stampRenderVoice(tsf *sf, struct tsf_voice *voice, float *out, int from, int to) {
    for (int i = from; i < to && voice->playingPreset != -1; i += STAMP_N) {
        tsf_voice_render_mono(sf, voice, out + i, to - i < STAMP_N ? to - i : STAMP_N);
    }
}

static void stampBuild(StampWorker *w, StampSound *s) {
    tsf *sf = audioEngine.soundFont;
    const struct tsf_region *orig = s->region->region;
    struct tsf_region rg = *orig;
    int held = (int)(s->maxSec * RATE) + STAMP_TOP + 64;
    int total = ((held + (int)(stampRingOut(s->region, s->key, s->pitch, shapeAt(s->shape, SHAPE_RELEASE)) * RATE)) / STAMP_TOP + 1) * STAMP_TOP;
    float *wave = stampAlloc(total + STAMP_N), *env = stampAlloc(total), *x = stampAlloc(STAMP_TOP), *released = wave;

    /* The sound of a voice held forever, without its volume envelope */
    rg.ampenv = (struct tsf_envelope){ .hold = 1e4f, .sustain = 1.f };
    struct tsf_voice voice;
    memset(&voice, 0, sizeof voice);
    voice.region = &rg;
    voice.playingPreset = s->region->presetIndex;
    voice.playingKey = s->key;
    voice.lpFres = TSF_NOT_SOUNDED;
    voice.noteGainDB = s->region->baseGainDB;
    voice.noteGain = tsf_decibelsToGain(voice.noteGainDB);
    voice.pitchInputTimecents = tsf_region_cents(&rg, s->key) + s->pitch * 100.0;
    voice.pitchOutputFactor = s->region->pitchOutputFactor;
    voice.pitchRatio = tsf_timecents2Secsd(voice.pitchInputTimecents) * voice.pitchOutputFactor;
    voice.sourceSamplePosition = rg.offset;
    voice.loopStart = s->region->loopStart;
    voice.loopEnd = s->region->loopEnd;
    tsf_voice_envelope_setup(&voice.ampenv, &rg.ampenv, s->key, TSF_TRUE, RATE);
    tsf_voice_envelope_setup(&voice.modenv, &rg.modenv, s->key, TSF_FALSE, RATE);
    voice.lowpass = s->region->lowpass;
    tsf_voice_lfo_setup(&voice.modlfo, rg.delayModLFO, rg.freqModLFO, RATE);
    tsf_voice_lfo_setup(&voice.viblfo, rg.delayVibLFO, rg.freqVibLFO, RATE);
    voice.panFactorLeft = voice.panFactorRight = 1.f;
    /* as voiceInitFromRegion does it. of the envelope's settings only the vibrato's are for this voice, the volume's come below */
    const ChannelState shaped = stampShapeChannel(s->shape);
    voice.vibToPitch = (float)rg.vibLfoToPitch;
    if (channelShapes(&shaped)) {
        ChannelState vibrato = shaped;
        vibrato.attack = vibrato.decay = vibrato.release = 64;
        channelShapeVoice(&voice, &vibrato, NULL);
    }
    if (shaped.cutoff != 64 || shaped.resonance != 64) {
        VoiceTiming vt = { .baseFilterCutoff = s->region->baseFilterCutoff, .baseFilterQInv = s->region->baseFilterQInv };
        applyChannelFilterToVoice(&voice, &vt, &shaped, 1);
    }
    struct tsf_voice start = voice;
    stampRenderVoice(sf, &voice, wave, 0, total);
    if (s->releaseSec >= 0.f) { /* the same, but with its filter released at that time */
        released = stampAlloc(total + STAMP_N);
        s->releasedFrom = (int)(s->releaseSec * RATE);
        voice = start;
        stampRenderVoice(sf, &voice, released, 0, s->releasedFrom);
        if (voice.playingPreset != -1) tsf_voice_envelope_nextsegment(&voice.modenv, TSF_SEGMENT_SUSTAIN, RATE);
        stampRenderVoice(sf, &voice, released, s->releasedFrom, total);
    }

    struct tsf_voice only;
    memset(&only, 0, sizeof only);
    struct tsf_envelope params = orig->ampenv;
    only.region = (struct tsf_region *)orig;
    tsf_voice_envelope_setup(&only.ampenv, &params, s->key, TSF_TRUE, RATE);
    if (channelShapes(&shaped)) {
        ChannelState envelope = shaped;
        envelope.vibratoRate = envelope.vibratoDelay = 64;
        channelShapeVoice(&only, &envelope, NULL);
    }
    for (int i = 0; i < total; i++) {
        env[i] = only.ampenv.level;
        if ((i + 1) % STAMP_ENV_STEP == 0) tsf_voice_envelope_process(&only.ampenv, STAMP_ENV_STEP, RATE);
    }

    for (int i = 1; i < held; i++) {
        if (env[i] > env[s->loudestAt]) s->loudestAt = i;
    }
    float heldPeak = 0.f, releasedPeak = 0.f;
    int lastEnd = (int)(s->maxSec * RATE);
    for (int t = 0; t < STAMP_TIERS; t++) {
        int size = stampSize[t], parts = t < STAMP_TIERS - 1 ? 4 : total / size;
        s->parts[t] = parts;
        s->fadeSlice[t] = expf(-s->fade * size);
        s->held[t] = calloc(parts, sizeof(StampPart));
        s->released[t] = calloc(parts, sizeof(StampPart));
        for (int p = stampFirst[t]; p < parts; p++) {
            if (p * size < held) {
                for (int i = 0; i < size; i++) x[i] = wave[p * size + i] * env[p * size + i];
                int bins = stampMakePart(w, t, &s->held[t][p], x, &heldPeak, 1.f, s->precise, &s->bytes);
                if (bins > s->heldBins[t]) s->heldBins[t] = bins;
            }
            if (p * size < s->minSec * RATE - size / 2 - 1) continue; /* before any release */
            for (int i = 0; i < size; i += STAMP_ENV_STEP) {
                float fade = expf(-s->fade * i);
                for (int j = i; j < i + STAMP_ENV_STEP; j++) x[j] = released[p * size + j] * fade;
            }
            float faded = p * size > lastEnd ? expf(-s->fade * (p * size - lastEnd)) : 1.f;
            int bins = faded < STAMP_QUIET ? 0 : stampMakePart(w, t, &s->released[t][p], x, &releasedPeak, faded, s->precise, &s->bytes);
            if (bins > s->releasedBins[t]) s->releasedBins[t] = bins;
        }
    }

    float peak = 1e-9f;
    for (int i = 0; i < held; i++) peak = fmaxf(peak, fmaxf(fabsf(wave[i]), fabsf(released[i])));
    s->waveScale = peak / 32767.f;
    int waveLen = held;
    while (waveLen > 8 && fmaxf(fabsf(wave[waveLen - 1]), fabsf(released[waveLen - 1])) * env[waveLen > STAMP_TOP ? waveLen - STAMP_TOP : 0] < 5e-4f * peak) waveLen--;
    s->waveLen = waveLen;
    int points = held / STAMP_ENV_STEP + 2;
    int releasedLen = released != wave && waveLen > s->releasedFrom ? waveLen - s->releasedFrom : 0;
    size_t waveBytes = ((waveLen + releasedLen) * sizeof(short) + 63) & ~(size_t)63, envBytes = (points * sizeof *s->env + 63) & ~(size_t)63;
    s->memoryBytes = waveBytes + envBytes + s->bytes + 32;
    char *block = s->memory = malloc(s->memoryBytes);
    if (!block) abort();
    s->wave = (short *)block;
    if (releasedLen) s->releasedWave = s->wave + waveLen;
    s->env = (uint16_t *)(block + waveBytes);
    block += waveBytes + envBytes;
    for (int t = 0; t < STAMP_TIERS; t++) {
        for (int p = 0; p < 2 * s->parts[t]; p++) {
            StampPart *part = p & 1 ? &s->released[t][p / 2] : &s->held[t][p / 2];
            if (!part->shift) continue;
            size_t bytes = (size_t)part->bytes;
            memcpy(block, part->shift, bytes);
            free((void *)part->shift);
            part->shift = (const uint8_t *)block;
            part->bin = (const uint8_t *)block + part->bins[0] / 8;
            block += bytes;
        }
    }
    for (int i = 0; i < waveLen; i++) s->wave[i] = (short)lrintf(wave[i] / s->waveScale);
    for (int i = 0; i < releasedLen; i++) s->releasedWave[i] = (short)lrintf(released[s->releasedFrom + i] / s->waveScale);
    for (int i = 0; i < points; i++) s->env[i] = (uint16_t)lrintf(65535.f * fmaxf(0.f, fminf(1.f, env[i * STAMP_ENV_STEP < total ? i * STAMP_ENV_STEP : total - 1])));
    s->bytes = (long)s->memoryBytes;
    atomic_fetch_add(&stamps.bytes, s->bytes);
    if (released != wave) alignedFree(released);
    alignedFree(wave);
    alignedFree(env);
    alignedFree(x);
}

static float stampTaps[8][8]; /* per eighth of a sample: 6 point Lagrange, 2 zeros */

static void stampInitTaps(void) {
    for (int f = 0; f < 8; f++) {
        for (int i = 0; i < 6; i++) {
            stampTaps[f][i] = 1.f;
            for (int j = 0; j < 6; j++) {
                if (j != i) stampTaps[f][i] *= (f * 0.125f + 2 - j) / (i - j);
            }
        }
    }
}

static StampBus *stampNewBus(void) {
    StampBus *b = calloc(1, sizeof *b);
    if (!b) abort();
    for (int part = 0; part < TSF_MIX_PARTS; part++) b->ring[part] = stampAlloc(STAMP_RING);
    for (int t = 0; t < STAMP_TIERS; t++) {
        for (int e = 0; e < 2 * TSF_MIX_PARTS; e++) b->spec[t][e / 2][e % 2] = stampAlloc(stampSize[t] + 16);
    }
    return b;
}

/* On the audio thread while the workers wait */
static void stampNeedBus(int bus) {
    if (stamps.ring[bus][0][0]) return;
    for (int i = 0; i <= audioEngine.numWorkers; i++) stamps.workers[i].bus[bus] = stampNewBus();
    for (int t = 0; t < STAMP_TIERS; t++) {
        for (int part = 0; part < TSF_MIX_PARTS; part++) stamps.ring[bus][t][part] = stampAlloc(STAMP_RING);
    }
    stamps.busGain[bus] = bus ? audioEngine.channels[bus - 1].gain : 1.f;
    stamps.buses[stamps.numBuses++] = bus;
}

static void stampInitWorker(StampWorker *w) {
    w->re = stampAlloc(STAMP_TOP + 32);
    w->im = stampAlloc(STAMP_TOP + 32);
    w->tmpRe = stampAlloc(STAMP_TOP + 32);
    w->tmpIm = stampAlloc(STAMP_TOP + 32);
    w->fftIn = stampAlloc(2 * STAMP_TOP);
    w->fftWork = stampAlloc(4 * STAMP_TOP + 64);
}

static int stampBuilderThread(void *arg) {
    SDL_SetThreadPriority(SDL_THREAD_PRIORITY_LOW);
    StampWorker *w = arg;
    SDL_LockMutex(stamps.lock);
    while (!stamps.quit) {
        if (stamps.numQueued == 0) {
#if defined(__GLIBC__)
            if (atomic_exchange(&stamps.trim, 0)) {
                SDL_UnlockMutex(stamps.lock);
                malloc_trim(0); /* freed memory back to the system */
                SDL_LockMutex(stamps.lock);
                continue;
            }
#endif
            SDL_CondSignal(stamps.idle);
            SDL_CondWait(stamps.wake, stamps.lock);
            continue;
        }
        StampSound *s = stamps.queue[0];
        memmove(stamps.queue, stamps.queue + 1, --stamps.numQueued * sizeof stamps.queue[0]);
        stamps.building++;
        SDL_UnlockMutex(stamps.lock);
        stampBuild(w, s);
        atomic_store(&s->ready, 1);
        SDL_LockMutex(stamps.lock);
        stamps.building--;
    }
    SDL_UnlockMutex(stamps.lock);
    return 0;
}

static void stampInit(void) {
    const char *env = SDL_getenv("SHARKSYNTH_STAMPS");
    if (env && !atoi(env)) stampsEnabled = 0;
    env = SDL_getenv("SHARKSYNTH_AGGRESSIVE_CONVOLUTION");
    if (env && !atoi(env)) aggressiveConvolution = 0;
    env = SDL_getenv("SHARKSYNTH_LINEAR_COALESCE");
    if (env && *env) linearCoalesce = atoi(env) != 0;
    env = SDL_getenv("SHARKSYNTH_STAMP_MB");
    stamps.maxBytes = (long long)(env ? atoi(env) : STAMP_MB) << 20;
    if (tsf_has_avx2 <= 0 || !__builtin_cpu_supports("f16c")) return;
    /* APlusMidiPlayer sets M_MMAP_THRESHOLD here. That counts for the whole process, and made loading midis 6% slower */
    stampInitTaps();
    if (stamps.maxBytes <= 0) stamps.maxBytes = 1ll << 62;
    for (int i = 0; i <= audioEngine.numWorkers; i++) stampInitWorker(&stamps.workers[i]);
    for (int t = 0; t < STAMP_TIERS; t++) stampFftInit(&stamps.fft[t], 2 * stampSize[t], stampAlloc);
    stampNeedBus(0);
    stamps.lock = SDL_CreateMutex();
    stamps.wake = SDL_CreateCond();
    stamps.idle = SDL_CreateCond();
    for (int i = 0; i < STAMP_BUILDERS && i <= audioEngine.numWorkers / 2; i++) {
        stampInitWorker(&stamps.buildWorkers[i]);
        stamps.buildWorkers[i].bus[0] = stampNewBus(); /* room for the magnitudes */
        stamps.builders[i] = SDL_CreateThread(stampBuilderThread, "stamps", &stamps.buildWorkers[i]);
        stamps.numBuilders += stamps.builders[i] != NULL;
        if (!stamps.builders[i]) break;
    }
    stamps.available = stamps.numBuilders > 0;
}

/* ---------- lists of notes ---------- */

static inline int stampClassStep(int tier) {
    return stampSize[tier] / STAMP_CLASSES;
}

static uint16_t *stampGetSpec(StampWorker *w, int tier, int bins) {
    int class = (bins - 1) / stampClassStep(tier); /* the last one is for all bins, one more than the size */
    if (w->numFree[tier][class]) return w->freeSpec[tier][class][--w->numFree[tier][class]];
    size_t bytes = (size_t)((class + 1) * stampClassStep(tier) + 8) * 4;
    atomic_fetch_add_explicit(&stamps.listBytes, (long)bytes, memory_order_relaxed);
    uint16_t *p = malloc(bytes);
    if (!p) abort();
    return p;
}

static void stampFreeSpec(StampWorker *w, int tier, int bins, uint16_t *p) {
    int class = (bins - 1) / stampClassStep(tier);
    if (w->numFree[tier][class] < STAMP_FREE) {
        w->freeSpec[tier][class][w->numFree[tier][class]++] = p;
        return;
    }
    atomic_fetch_sub_explicit(&stamps.listBytes, (long)((class + 1) * stampClassStep(tier) + 8) * 4, memory_order_relaxed);
    free(p);
}

static void stampDropList(StampWorker *w, StampKey *k, int tier, int bins, StampList *list) {
    for (int i = list->listed, next; i; i = next) {
        next = k->impulses[i].next;
        k->impulses[i].next = k->freeImpulse;
        k->freeImpulse = i;
    }
    if (list->spec) stampFreeSpec(w, tier, bins, list->spec);
    memset(list, 0, sizeof *list);
}

static void stampDropSlot(StampWorker *w, StampKey *k, const StampSound *s, int tier, StampSlot *slot) {
    stampDropList(w, k, tier, s->heldBins[tier], &slot->held);
    stampDropList(w, k, tier, s->releasedBins[tier], &slot->released);
}

STAMP_AVX static int stampAddImpulse(StampKey *k, StampList *list, int pos, float amp) {
    if (!k->freeImpulse) {
        int old = k->capImpulses, cap = old ? old + old / 2 : 1024;
        k->impulses = realloc(k->impulses, (cap + 1) * sizeof *k->impulses);
        if (!k->impulses) abort();
        for (int i = cap; i > old; i--) {
            k->impulses[i].next = k->freeImpulse;
            k->freeImpulse = i;
        }
        k->capImpulses = cap;
    }
    int i = k->freeImpulse;
    k->freeImpulse = k->impulses[i].next;
    if (!list->listed) {
        list->noteScale = 1.f;
    } else if (list->noteScale < 0.01f) { /* the notes listed so far have faded: a new one would not fit into 16 bits beside them */
        for (int j = list->listed; j; j = k->impulses[j].next) k->impulses[j].amp = _cvtss_sh(_cvtsh_ss(k->impulses[j].amp) * list->noteScale, 0);
        list->noteScale = 1.f;
    }
    k->impulses[i] = (StampImpulse){ list->listed, (uint16_t)pos, _cvtss_sh(amp / list->noteScale, 0) };
    list->listed = i;
    list->numListed++;
    return i;
}

/* A note start between two samples, less exact at the borders of the slice. pos: in eighths of a sample. x has room for 8 samples more. */
STAMP_AVX static inline void stampAddStart(float *x, int size, int pos, float amp) {
    int i = pos >> 3, f = pos & 7;
    if (f == 0) {
        x[i] += amp;
    } else if (i >= 2 && i < size - 3) {
        _mm256_storeu_ps(x + i - 2, _mm256_fmadd_ps(_mm256_set1_ps(amp), _mm256_loadu_ps(stampTaps[f]), _mm256_loadu_ps(x + i - 2)));
    } else if (i < size - 1) {
        x[i] += amp * (1.f - f * 0.125f);
        x[i + 1] += amp * (f * 0.125f);
    } else {
        x[i] += amp;
    }
}

/* Makes the spectrum of a list: in tmpRe and tmpIm (the first `need` bins) if it has few notes, otherwise in list->spec */
STAMP_AVX static void stampUpdateList(StampWorker *w, StampKey *k, int tier, int bins, int need, float quiet, StampList *list) {
    if (list->spec && !list->listed) return;
    int size = stampSize[tier], keep = !list->spec && list->numListed * (stamps.roomy ? STAMP_NOTE_BINS : STAMP_NOTE_BINS_SCARCE) <= bins;
    int rescale = keep && list->noteScale < 0.01f;
    float gain = list->noteScale;
    memset(w->fftIn, 0, size * sizeof(float));
    for (int *at = &list->listed; *at;) {
        int i = *at;
        StampImpulse *note = &k->impulses[i];
        float amp = _cvtsh_ss(note->amp) * gain;
        stampAddStart(w->fftIn, size, note->pos, amp);
        if (keep && fabsf(amp) > quiet) {
            if (rescale) note->amp = _cvtss_sh(amp, 0);
            at = &note->next;
            continue;
        }
        *at = note->next;
        note->next = k->freeImpulse;
        k->freeImpulse = i;
        list->numListed--;
    }
    if (rescale) list->noteScale = 1.f;
    float *re = w->tmpRe, *im = w->tmpIm;
    if (!keep) need = bins;
    int n = need < size + 1 ? need : size + 1;
    stampFftForward(&stamps.fft[tier], w->fftIn, re, im, n, w->fftWork);
    for (int i = n; i < need; i++) re[i] = im[i] = 0.f;
    if (keep) return;
    if (list->spec) {
        __m256 old = _mm256_set1_ps(list->scale);
        for (int i = 0; i < bins; i += 8) {
            _mm256_storeu_ps(re + i, _mm256_fmadd_ps(old, _mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(list->spec + i))), _mm256_loadu_ps(re + i)));
            _mm256_storeu_ps(im + i, _mm256_fmadd_ps(old, _mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(list->spec + bins + i))), _mm256_loadu_ps(im + i)));
        }
    } else {
        list->spec = stampGetSpec(w, tier, bins);
    }
    __m256 most = _mm256_setzero_ps(), noSign = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    for (int i = 0; i < bins; i += 8) {
        most = _mm256_max_ps(most, _mm256_max_ps(_mm256_and_ps(noSign, _mm256_loadu_ps(re + i)), _mm256_and_ps(noSign, _mm256_loadu_ps(im + i))));
    }
    float top[8], biggest = 1e-20f;
    _mm256_storeu_ps(top, most);
    for (int i = 0; i < 8; i++) biggest = fmaxf(biggest, top[i]);
    list->scale = biggest;
    stampToHalf(list->spec, re, bins, 1.f / biggest);
    stampToHalf(list->spec + bins, im, bins, 1.f / biggest);
}

static inline int stampSlotCount(const StampSound *s, int tier) {
    return s->parts[tier] + 2;
}

static inline StampSlot *stampSlotAt(StampKind *kind, int tier, int group) {
    StampSlot *slot = &kind->slots[tier][group % stampSlotCount(kind->sound, tier)];
    slot->group = group;
    return slot;
}

/* amp: at the time the slot is played next */
STAMP_AVX static void stampAddReleased(StampKey *k, const StampSound *s, int tier, StampSlot *slot, int pos, float amp) {
    if (!s->releasedBins[tier]) return;
    stampAddImpulse(k, &slot->released, pos, amp);
    slot->released.count++;
    slot->loudest = fmaxf(slot->loudest, fabsf(amp));
}

static inline float stampEnvAt(const StampSound *s, int t) {
    const uint16_t *p = s->env + t / STAMP_ENV_STEP;
    return (p[0] + (p[1] - p[0]) * (t % STAMP_ENV_STEP) * (1.f / STAMP_ENV_STEP)) * (1.f / 65535.f);
}

/* Adds n samples of a sound that started f of a sample after a whole one, times gain, to the thread's rings */
STAMP_AVX static void stampAddDirect(StampWorker *w, const StampKind *kind, int at, const short *restrict wave, float f, float gain, int n) {
    float now = gain * (1.f - f), before = gain * f;
    for (int part = 0; part < kind->parts; part += 2) {
        float *restrict a = w->bus[kind->bus]->ring[part] + at, *restrict b = w->bus[kind->bus]->ring[part + 1] + at, gainA = kind->gains[part], gainB = kind->gains[part + 1];
        for (int i = 0; i < n; i++) {
            float x = wave[i] * now + wave[i - 1] * before;
            a[i] += x * gainA;
            b[i] += x * gainB;
        }
    }
}

static void stampPlan(StampKey *k, StampKind *kind, int block, StampEvent e);

/* The samples between a note's end and the slice edge where it changes lists, where its list plays the wrong stamp. Only those of the next blocks, the rest is
 * planned for later: many notes may end at once, and each has up to half a slice of them. e.done: samples done already, counted from the first one. */
static void stampCorrect(StampWorker *w, StampKey *k, StampKind *kind, StampEvent e) {
    int start = e.start, length = e.length, edge = e.edge == STAMP_NEVER ? stampHi[e.tier] : e.edge * stampSize[e.tier];
    float amp = e.amp, endAmp = amp * stampEnvAt(kind->sound, length);
    const StampSound *s = kind->sound;
    int from = length < edge ? length : edge, to = length < edge ? edge : length;
    float a = length < edge ? -amp : amp;
    float g = length < edge ? endAmp : -endAmp * expf(s->fade * (length - edge));
    if (e.move) g = 0.f;
    if (to > s->waveLen) to = s->waveLen;
    int upTo = (stamps.block + STAMP_SPREAD) * STAMP_N - start;
    int first = from + e.done;
    if (to > upTo) {
        to = upTo;
        e.done = upTo - from;
        stampPlan(k, kind, stamps.block + STAMP_SPREAD, e);
    }
    float fraction = e.fraction * 0.125f;
    if (first == 0) first = 1; /* what is before the first sample is not stored */
    for (int t = first, n; t < to; t += n) { /* the volume is the same within each STAMP_ENV_STEP samples of a note */
        int at = (start + t) & (STAMP_RING - 1), step = t / STAMP_ENV_STEP;
        n = (step + 1) * STAMP_ENV_STEP - t;
        if (n > to - t) n = to - t;
        if (n > STAMP_RING - at) n = STAMP_RING - at;
        int fadedFrom = step * STAMP_ENV_STEP > length || length > edge ? step * STAMP_ENV_STEP : length;
        float held = a * s->env[step] * (1.f / 65535.f), released = g * expf(-s->fade * (fadedFrom - from));
        if (s->releasedWave && t > s->releasedFrom) {
            stampAddDirect(w, kind, at, s->releasedWave + t - s->releasedFrom, fraction, released * s->waveScale, n);
        } else {
            held += released;
        }
        stampAddDirect(w, kind, at, s->wave + t, fraction, held * s->waveScale, n);
    }
}

static void stampPlan(StampKey *k, StampKind *kind, int block, StampEvent e) {
    if (!k->freeEvent) {
        int old = k->capEvents, cap = old ? old * 2 : 1024;
        k->events = realloc(k->events, (cap + 1) * sizeof *k->events);
        if (!k->events) abort();
        for (int i = cap; i > old; i--) {
            k->events[i].next = k->freeEvent;
            k->freeEvent = i;
        }
        k->capEvents = cap;
    }
    int i = k->freeEvent;
    k->freeEvent = k->events[i].next;
    e.next = kind->wheel[block % STAMP_WHEEL];
    k->events[i] = e;
    kind->wheel[block % STAMP_WHEEL] = i;
    kind->numEvents++;
}

static void stampRemoveHeld(StampWorker *w, StampKey *k, const StampSound *s, int tier, StampSlot *slot, int pos, int impulse, float amp) {
    if (!slot->held.count) return;
    if (--slot->held.count == 0) {
        stampDropList(w, k, tier, s->heldBins[tier], &slot->held);
    } else if (impulse && !slot->held.spec) {
        k->impulses[impulse].amp = 0; /* still listed, the next update removes it */
    } else if (s->heldBins[tier]) {
        stampAddImpulse(k, &slot->held, pos, -amp);
    }
}

static void stampStartOpen(StampKey *k, StampOpen *o) {
    StampKind *kind = o->kind;
    const StampSound *s = kind->sound;
    kind->live = 1;
    kind->loudest = fmaxf(kind->loudest, o->amp * stampEnvAt(s, s->loudestAt));
    for (int t = 0; t < STAMP_TIERS; t++) {
        int shifted = o->start + (kind->phase % stampEvery[t]) * STAMP_N;
        StampSlot *slot = stampSlotAt(kind, t, shifted / stampSize[t]);
        o->impulse[t] = s->heldBins[t] ? stampAddImpulse(k, &slot->held, shifted % stampSize[t] * 8 + o->fraction, o->amp) : 0;
        slot->held.count++;
    }
}

/* An open note ends in this block, `length` samples after its start: from the next slice of each tier on it is in the released list, and what is there of
 * it before that is corrected. Slices that begin in this block are still to come. */
static void stampRelease(StampWorker *w, StampKey *k, const StampEnd *end) {
    const StampOpen *o = &k->open[end->open];
    StampKind *kind = o->kind;
    const StampSound *s = kind->sound;
    int length = end->length;
    float endAmp = o->amp * stampEnvAt(s, length);
    for (int t = 0; t < STAMP_TIERS; t++) {
        if (length >= stampHi[t]) continue;
        int size = stampSize[t], every = stampEvery[t], lo = stampFirst[t] * size;
        int shifted = o->start + (kind->phase % every) * STAMP_N, group = shifted / size, pos = shifted % size * 8 + o->fraction;
        int u = (stamps.block + kind->phase % every + every - 1) / every - group;
        if (u < stampFirst[t]) u = stampFirst[t];
        if (u * size >= stampHi[t]) u = STAMP_NEVER;
        int edge = u == STAMP_NEVER ? stampHi[t] : u * size;
        if (u < STAMP_NEVER) {
            StampSlot *slot = stampSlotAt(kind, t, group);
            stampRemoveHeld(w, k, s, t, slot, pos, o->impulse[t], o->amp);
            if (!end->fade) stampAddReleased(k, s, t, slot, pos, endAmp * expf(s->fade * (length - edge)));
        }
        if (edge <= lo && length <= edge) continue; /* nothing of it yet */
        StampEvent e = { .start = o->start, .length = length, .amp = o->amp, .tier = t, .fraction = o->fraction, .edge = (uint16_t)u, .move = end->fade ? 2 : 0 };
        if (length < edge && length < lo) e.done = lo - length;
        int when = (o->start + (length < edge ? length + e.done : edge)) / STAMP_N;
        if (when <= stamps.block) stampCorrect(w, k, kind, e); else stampPlan(k, kind, when, e);
    }
    for (int i = 0; end->fade > 1 && i < end->fade && length + i < s->waveLen;) {
        int t = length + i, step = t / STAMP_ENV_STEP, n = (step + 1) * STAMP_ENV_STEP - t, at = (o->start + t) & (STAMP_RING - 1);
        if (n > end->fade - i) n = end->fade - i;
        if (n > s->waveLen - t) n = s->waveLen - t;
        if (n > STAMP_RING - at) n = STAMP_RING - at;
        stampAddDirect(w, kind, at, s->wave + t, o->fraction * 0.125f, o->amp * s->env[step] * (1.f / 65535.f) * s->waveScale * (1.f - (i + 0.5f * n) / end->fade), n);
        i += n;
    }
}

/* The end of a note is known when it starts, so its release is planned at once: in each tier it changes lists at the slice edge nearest to its end. */
static void stampStartNote(StampWorker *w, StampKey *k, StampKind *kind, int start, int fraction, int length, float amp) {
    const StampSound *s = kind->sound;
    float endAmp = amp * stampEnvAt(s, length);
    kind->live = 1;
    kind->loudest = fmaxf(kind->loudest, length < s->loudestAt ? endAmp : amp * stampEnvAt(s, s->loudestAt));
    for (int t = 0; t < STAMP_TIERS; t++) {
        int size = stampSize[t], shifted = start + (kind->phase % stampEvery[t]) * STAMP_N;
        int group = shifted / size, pos = shifted % size * 8 + fraction, first = stampFirst[t], u = first, impulse = 0;
        StampSlot *slot = stampSlotAt(kind, t, group);
        if (length >= stampHi[t]) {
            u = STAMP_NEVER;
        } else if (length > first * size) {
            int rest = length % size;
            u = length / size;
            if (rest > size / 2 || s->fade * rest > 2.f) u++;
            if (u * size >= stampHi[t]) u = STAMP_NEVER;
        }
        if (u > first) {
            if (s->heldBins[t]) impulse = stampAddImpulse(k, &slot->held, pos, amp);
            slot->held.count++;
        }
        if (length >= stampHi[t]) continue;
        int edge = u == STAMP_NEVER ? stampHi[t] : u * size;
        if (length > stampLo[t] && length != edge) {
            int when = (start + (length < edge ? length : edge)) / STAMP_N;
            if (when <= stamps.block) {
                stampCorrect(w, k, kind, (StampEvent){ .start = start, .length = length, .amp = amp, .tier = t, .fraction = (uint8_t)fraction, .edge = (uint16_t)u });
            } else {
                stampPlan(k, kind, when, (StampEvent){ .start = start, .length = length, .amp = amp, .tier = t, .fraction = (uint8_t)fraction, .edge = (uint16_t)u });
            }
        }
        if (u == first) {
            stampAddReleased(k, s, t, slot, pos, endAmp * expf(s->fade * (length - edge)));
        } else if (u < STAMP_NEVER) {
            stampPlan(k, kind, (group + u) * stampEvery[t] - kind->phase % stampEvery[t], (StampEvent){ .start = start, .length = length, .amp = amp, .tier = t, .fraction = (uint8_t)fraction, .edge = (uint16_t)u, .move = 1, .impulse = impulse });
        }
    }
}

static void stampRunEvents(StampWorker *w, StampKey *k, StampKind *kind) {
    const StampSound *s = kind->sound;
    int i = kind->wheel[stamps.block % STAMP_WHEEL];
    kind->wheel[stamps.block % STAMP_WHEEL] = 0;
    while (i) {
        StampEvent e = k->events[i];
        k->events[i].next = k->freeEvent;
        k->freeEvent = i;
        kind->numEvents--;
        i = e.next;
        int t = e.tier, size = stampSize[t], edge = e.edge == STAMP_NEVER ? stampHi[t] : e.edge * size;
        if (e.move != 1) {
            stampCorrect(w, k, kind, e);
            continue;
        }
        float endAmp = e.amp * stampEnvAt(s, e.length);
        int shifted = e.start + (kind->phase % stampEvery[t]) * STAMP_N, group = shifted / size, pos = shifted % size * 8 + e.fraction;
        StampSlot *slot = stampSlotAt(kind, t, group);
        stampRemoveHeld(w, k, s, t, slot, pos, e.impulse, e.amp);
        stampAddReleased(k, s, t, slot, pos, endAmp * expf(s->fade * (e.length - edge)));
    }
}

/* ---------- playing ---------- */

/* A key's stamp work, in voices that take as long */
static inline int stampKeyWeight(int key) {
    return stamps.keys[key].live * 100;
}

/* 8 numbers of 12 or 8 bits, as 16 bit ones */
STAMP_AVX static inline __m256 stampGetBins(const uint8_t *p, int fine) {
    static const int8_t order[2][16] = { { -1, 0, -1, 1, -1, 2, -1, 3, -1, 4, -1, 5, -1, 6, -1, 7 }, { 0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11 } };
    static const int16_t times[2][8] = { { 1, 1, 1, 1, 1, 1, 1, 1 }, { 16, 1, 16, 1, 16, 1, 16, 1 } };
    __m128i x = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)p), _mm_loadu_si128((const __m128i *)order[fine]));
    x = _mm_and_si128(_mm_mullo_epi16(x, _mm_loadu_si128((const __m128i *)times[fine])), _mm_set1_epi16((short)0xFFF0));
    return _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(x));
}

/* list->spec == NULL: the spectrum is in tmpRe and tmpIm */
STAMP_AVX static void stampMultiply(StampWorker *w, const StampList *list, int bins, const StampPart *part, int n) {
    float *outRe = w->re, *outIm = w->im;
    const uint8_t *bin = part->bin;
    const uint16_t *xRe = list->spec, *xIm = list->spec + bins;
    __m256 G = _mm256_set1_ps(list->spec ? list->scale * part->scale : part->scale);
    for (int i = 0; i < n; i += 8) {
        __m256 g = _mm256_mul_ps(G, _mm256_castsi256_ps(_mm256_set1_epi32((127 - part->shift[i / 8]) << 23))); /* 2^-shift */
        __m256 a = xRe ? _mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(xRe + i))) : _mm256_loadu_ps(w->tmpRe + i);
        __m256 b = xRe ? _mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(xIm + i))) : _mm256_loadu_ps(w->tmpIm + i);
        a = _mm256_mul_ps(g, a);
        b = _mm256_mul_ps(g, b);
        int fine = part->shift[i / 8] < part->fine, bytes = 8 + 4 * fine;
        __m256 c = stampGetBins(bin, fine), d = stampGetBins(bin + bytes, fine);
        bin += 2 * bytes;
        _mm256_storeu_ps(outRe + i, _mm256_fnmadd_ps(b, d, _mm256_fmadd_ps(a, c, _mm256_loadu_ps(outRe + i))));
        _mm256_storeu_ps(outIm + i, _mm256_fmadd_ps(b, c, _mm256_fmadd_ps(a, d, _mm256_loadu_ps(outIm + i))));
    }
}

STAMP_AVX static void stampAddScaled(float *restrict out, const float *restrict in, float gain, int n) {
    for (int i = 0; i < n; i++) out[i] += in[i] * gain;
}

/* Adds the slices of a kind that begin in this block to the thread's spectra. The kinds take turns, so that the long slices are spread over the blocks. */
static void stampRunSlices(StampWorker *w, StampKey *k, StampKind *kind) {
    const StampSound *s = kind->sound;
    int live = 0, sounding = 0;
    kind->loudest *= 0.998f; /* half after 4 s */
    for (int t = 0; t < STAMP_TIERS; t++) {
        int size = stampSize[t], every = stampEvery[t], when = stamps.block + kind->phase % every;
        int due = when % every == 0, now = when / every, top = 0;
        for (int j = 0; j < stampSlotCount(s, t); j++) {
            StampSlot *slot = &kind->slots[t][j];
            if (!slot->held.count && !slot->released.count) continue;
            live = 1;
            if (t == STAMP_TIERS - 1) sounding += slot->held.count + slot->released.count;
            int p = now - slot->group;
            if (!due || p < stampFirst[t]) continue;
            if (p >= s->parts[t]) {
                stampDropSlot(w, k, s, t, slot);
                continue;
            }
            float loud = slot->loudest / kind->loudest;
            if (slot->released.count && loud < STAMP_QUIET) stampDropList(w, k, t, s->releasedBins[t], &slot->released);
            const StampPart *held = &s->held[t][p], *released = &s->released[t][p];
            int level = loud > 0.1f ? 0 : loud > 0.01f ? 1 : 2;
            int nHeld = slot->held.count ? held->bins[0] : 0, nReleased = slot->released.count ? released->bins[level] : 0;
            if (!top && (nHeld || nReleased)) {
                memset(w->re, 0, (size + 16) * sizeof(float));
                memset(w->im, 0, (size + 16) * sizeof(float));
                top = 8;
            }
            if (nHeld) {
                stampUpdateList(w, k, t, s->heldBins[t], nHeld, 0.f, &slot->held);
                stampMultiply(w, &slot->held, s->heldBins[t], held, nHeld);
                if (nHeld > top) top = nHeld;
            }
            if (slot->released.count) {
                if (nReleased) {
                    stampUpdateList(w, k, t, s->releasedBins[t], nReleased, 0.01f * STAMP_QUIET * kind->loudest, &slot->released);
                    stampMultiply(w, &slot->released, s->releasedBins[t], released, nReleased);
                }
                if (nReleased > top) top = nReleased;
                slot->released.scale *= s->fadeSlice[t];
                slot->released.noteScale *= s->fadeSlice[t];
                slot->loudest *= s->fadeSlice[t];
            }
            if (p == s->parts[t] - 1) stampDropSlot(w, k, s, t, slot);
        }
        if (!top) continue;
        for (int part = 0; part < kind->parts; part++) {
            float **spec = w->bus[kind->bus]->spec[t][part];
            int *used = &w->bus[kind->bus]->top[t][part];
            for (int e = 0; e < 2 && top > *used; e++) memset(spec[e] + *used, 0, (top - *used) * sizeof(float));
            if (top > *used) *used = top;
            stampAddScaled(spec[0], w->re, kind->gains[part], top);
            stampAddScaled(spec[1], w->im, kind->gains[part], top);
        }
    }
    kind->live = live || kind->numEvents;
    kind->sounding = sounding;
}

/* All stamp work of a key in a block, on the thread that renders its voices */
static void stampRenderKey(int workerId, int key) {
    StampKey *k = &stamps.keys[key];
    if (!k->live && !k->numNotes) return;
    StampWorker *w = &stamps.workers[workerId];
    for (StampKind *kind = k->kinds; kind; kind = kind->next) {
        if (kind->live) stampRunEvents(w, k, kind);
    }
    for (int i = 0; i < k->numNotes; i++) {
        const StampNote *n = &k->notes[i];
        n->kind->lastUsed = (int)audioEngine.blockSerial;
        if (n->length) stampStartNote(w, k, n->kind, stamps.block * STAMP_N + n->offset, n->fraction, n->length, n->amp);
        else stampStartOpen(k, &k->open[n->open]);
    }
    k->numNotes = 0;
    for (int i = 0; i < k->numEnds; i++) {
        stampRelease(w, k, &k->ends[i]);
        k->open[k->ends[i].open].next = k->freeOpen;
        k->freeOpen = k->ends[i].open;
    }
    k->numEnds = 0;
    k->live = 0;
    k->sounding = 0;
    for (StampKind *kind = k->kinds; kind; kind = kind->next) {
        if (!kind->live) continue;
        stampRunSlices(w, k, kind);
        k->live += kind->live;
        k->sounding += kind->sounding;
    }
}

/* One bus, tier and part of the output: adds up the threads' spectra and turns them into sound */
static int stampOutputJobs(int workerId, int workIdx) {
    int numDone = 0;
    uint64_t ticket;
    StampWorker *w = &stamps.workers[workerId];
    for (; workIdx >= 0; workIdx = claimWork(&ticket), numDone++) {
        int job = workIdx % (TSF_MIX_PARTS * STAMP_TIERS), bus = stamps.buses[workIdx / (TSF_MIX_PARTS * STAMP_TIERS)];
        int t = STAMP_TIERS - 1 - job / TSF_MIX_PARTS, part = job % TSF_MIX_PARTS, size = stampSize[t], any = 0;
        for (int i = 0; i <= audioEngine.numWorkers; i++) {
            const StampBus *from = stamps.workers[i].bus[bus];
            int top = from->top[t][part];
            if (!top) continue;
            if (!any) {
                memset(w->re, 0, (size + 16) * sizeof(float));
                memset(w->im, 0, (size + 16) * sizeof(float));
                any = 1;
            }
            stampAddScaled(w->re, from->spec[t][part][0], 1.f, top);
            stampAddScaled(w->im, from->spec[t][part][1], 1.f, top);
        }
        if (!any) continue;
        stampFftInverse(&stamps.fft[t], w->re, w->im, w->fftIn, w->fftWork);
        float *ring = stamps.ring[bus][t][part], norm = 1.f / (2 * size);
        int at = (stamps.block * STAMP_N) & (STAMP_RING - 1), n = STAMP_RING - at < 2 * size ? STAMP_RING - at : 2 * size;
        stampAddScaled(ring + at, w->fftIn, norm, n);
        stampAddScaled(ring, w->fftIn + n, norm, 2 * size - n);
    }
    return numDone;
}

static void stampAskTrim(void) {
    if (audioEngine.playing) return; /* it would hold up the audio threads when they need memory */
    atomic_store(&stamps.trim, 1);
    SDL_CondSignal(stamps.wake);
}

static void stampFreeKind(StampKind *kind) {
    for (int t = 0; t < STAMP_TIERS; t++) free(kind->slots[t]);
    free(kind);
}

static void stampFreeSound(StampSound *s) {
    for (int t = 0; t < STAMP_TIERS; t++) {
        free(s->held[t]);
        free(s->released[t]);
    }
    atomic_fetch_sub(&stamps.bytes, s->bytes);
    free(s->memory);
    free(s);
}

/* Is there a longer version of the same sound by now? */
static int stampSuperseded(const StampKey *k, const StampKind *kind) {
    for (const StampKind *other = k->kinds; other != kind; other = other->next) {
        if (other->bus == kind->bus && other->sound->region == kind->sound->region && other->sound->shape == kind->sound->shape && other->sound->pitch == kind->sound->pitch && other->sound->releaseSec == kind->sound->releaseSec && other->pan == kind->pan && atomic_load(&other->sound->ready)) return 1;
    }
    return 0;
}

/* Lets go of what a key has not needed for a while. Between blocks, on the audio thread. */
static void stampFreeUnused(int key) {
    StampKey *k = &stamps.keys[key];
    int freed = 0;
    for (StampKind **at = &k->kinds; *at;) {
        StampKind *kind = *at;
        if (kind->live || !atomic_load(&kind->sound->ready) ||
            ((int)audioEngine.blockSerial - kind->lastUsed < STAMP_UNUSED_SEC * RATE / BLOCK && !stampSuperseded(k, kind))) {
            at = &kind->next;
            continue;
        }
        *at = kind->next;
        k->numKinds--;
        stampFreeKind(kind);
        freed = 1;
    }
    for (StampSound **at = &k->sounds; *at && freed;) {
        StampSound *s = *at;
        int used = !atomic_load(&s->ready);
        for (const StampKind *kind = k->kinds; kind && !used; kind = kind->next) used = kind->sound == s;
        if (used) {
            at = &s->next;
            continue;
        }
        *at = s->next;
        stampFreeSound(s);
    }
}

static void stampForgetNotes(void) {
    for (int key = 0; key < 128; key++) {
        StampKey *k = &stamps.keys[key];
        for (StampKind *kind = k->kinds; kind; kind = kind->next) {
            for (int t = 0; t < STAMP_TIERS; t++) {
                for (int j = 0; kind->slots[t] && j < stampSlotCount(kind->sound, t); j++) { /* no slots: may still be in the making */
                    stampDropSlot(&stamps.workers[0], k, kind->sound, t, &kind->slots[t][j]);
                }
            }
            memset(kind->wheel, 0, sizeof kind->wheel);
            kind->live = kind->sounding = kind->numEvents = 0;
            kind->loudest = 0.f;
        }
        k->numOpen = k->numEnds = k->freeOpen = 0;
        for (int i = k->capOpen; i > 0; i--) {
            k->open[i].next = k->freeOpen;
            k->freeOpen = i;
        }
        memset(k->openHead, 0, sizeof k->openHead);
        memset(k->openCount, 0, sizeof k->openCount);
        k->live = k->numNotes = k->sounding = k->capEvents = k->freeEvent = k->capImpulses = k->freeImpulse = 0;
        free(k->events);
        free(k->impulses);
        k->events = NULL;
        k->impulses = NULL;
    }
    for (int b = 0; b < stamps.numBuses; b++) {
        int bus = stamps.buses[b];
        for (int i = 0; i <= audioEngine.numWorkers; i++) {
            for (int part = 0; part < TSF_MIX_PARTS; part++) memset(stamps.workers[i].bus[bus]->ring[part], 0, STAMP_RING * sizeof(float));
            memset(stamps.workers[i].bus[bus]->top, 0, sizeof stamps.workers[i].bus[bus]->top);
        }
        for (int t = 0; t < STAMP_TIERS; t++) {
            for (int part = 0; part < TSF_MIX_PARTS; part++) memset(stamps.ring[bus][t][part], 0, STAMP_RING * sizeof(float));
        }
    }
    for (int i = 0; i <= audioEngine.numWorkers; i++) {
        StampWorker *w = &stamps.workers[i];
        for (int t = 0; t < STAMP_TIERS; t++) {
            for (int c = 0; c <= STAMP_CLASSES; c++) {
                while (w->numFree[t][c]) free(w->freeSpec[t][c][--w->numFree[t][c]]);
            }
        }
    }
    atomic_store(&stamps.listBytes, 0);
    stampAskTrim();
    stamps.block = stamps.idleBlocks = 0;
    atomic_store(&stamps.active, 0);
}

/* Lets go of all sounds; call before the soundfont, its presets or the song change */
static void stampReset(void) {
    if (!stamps.available) return;
    SDL_LockMutex(stamps.lock);
    stamps.numQueued = 0;
    while (stamps.building) {
        SDL_CondWaitTimeout(stamps.idle, stamps.lock, 2);
    }
    SDL_UnlockMutex(stamps.lock);
    for (int key = 0; key < 128; key++) { /* sounds still waiting have no parts */
        for (StampKind *kind = stamps.keys[key].kinds; kind; kind = kind->next) {
            if (!atomic_load(&kind->sound->ready)) memset(kind->sound->parts, 0, sizeof kind->sound->parts);
        }
    }
    stampForgetNotes();
    for (int key = 0; key < 128; key++) {
        StampKey *k = &stamps.keys[key];
        for (StampKind *kind = k->kinds, *next; kind; kind = next) {
            next = kind->next;
            stampFreeKind(kind);
        }
        for (StampSound *s = k->sounds, *next; s; s = next) {
            next = s->next;
            stampFreeSound(s);
        }
        free(k->notes);
        free(k->open);
        free(k->ends);
        memset(k, 0, sizeof *k);
    }
    atomic_store(&stamps.bytes, 0);
    stamps.stopping = stamps.tailLeft = stamps.scanning = 0;
    stamps.automated = 0;
}

#ifdef SYNTH_LIVE
/* Undoes stampInit, once the audio threads are gone */
static void stampFree(void) {
    if (stamps.available) {
        stampReset();
        SDL_LockMutex(stamps.lock);
        stamps.quit = 1;
        for (int i = 0; i < stamps.numBuilders; i++) SDL_CondSignal(stamps.wake);
        SDL_UnlockMutex(stamps.lock);
        for (int i = 0; i < stamps.numBuilders; i++) SDL_WaitThread(stamps.builders[i], NULL);
        for (int i = 0; i <= audioEngine.numWorkers + STAMP_BUILDERS; i++) {
            StampWorker *w = i <= audioEngine.numWorkers ? &stamps.workers[i] : &stamps.buildWorkers[i - audioEngine.numWorkers - 1];
            if (!w->re) continue;
            for (int b = 0; b < STAMP_BUSES; b++) {
                if (!w->bus[b]) continue;
                for (int part = 0; part < TSF_MIX_PARTS; part++) alignedFree(w->bus[b]->ring[part]);
                for (int e = 0; e < STAMP_TIERS * 2 * TSF_MIX_PARTS; e++) alignedFree(w->bus[b]->spec[e / (2 * TSF_MIX_PARTS)][e / 2 % TSF_MIX_PARTS][e % 2]);
                free(w->bus[b]);
            }
            alignedFree(w->re); alignedFree(w->im); alignedFree(w->tmpRe); alignedFree(w->tmpIm); alignedFree(w->fftIn); alignedFree(w->fftWork);
        }
        for (int e = 0; e < STAMP_BUSES * STAMP_TIERS * TSF_MIX_PARTS; e++) alignedFree(stamps.ring[e / (STAMP_TIERS * TSF_MIX_PARTS)][e / TSF_MIX_PARTS % STAMP_TIERS][e % TSF_MIX_PARTS]);
        for (int t = 0; t < STAMP_TIERS; t++) stampFftFree(&stamps.fft[t]);
        free(stamps.lock);
        free(stamps.wake);
        free(stamps.idle);
    }
    memset((void *)&stamps, 0, sizeof stamps);
}
#endif

/* Ends all stamped notes with a short fade, in the next rendered block (pause, seek) */
static void stampStop(void) {
    stamps.scanning = 0;
    if (stamps.active) stamps.stopping = 1;
}

/* ---------- which notes ---------- */

static int stampChangesSound(const MidiEvent *ev) {
    int ch = ev->channel & 15;
    if (ev->type == MIDI_EV_SYS_RESET) return 2;
    if (ev->type == MIDI_EV_PITCH) {
        int changed = stamps.pitch[ch] != (ev->value & 0x3FFF);
        stamps.pitch[ch] = ev->value & 0x3FFF;
        if (atomic_load_explicit(&aggressiveConvolution, memory_order_relaxed)) {
            jitterHear(ch, ev->value & 0x3FFF, ev->time.sec);
            if (jitter.channels >> ch & 1) return 0; /* stamps can follow that */
        }
        return changed;
    }
    if (ev->type == MIDI_EV_KEY_PRESSURE) return 1;
    if (ev->type == MIDI_EV_PARAM) return ev->cc != CP_DRUMS && ev->cc != CP_MOD_RANGE;
    if (ev->type == MIDI_EV_MASTER) return ev->cc == MP_FINE_TUNE || ev->cc == MP_COARSE_TUNE ? 2 : 0;
    if (ev->type == MIDI_EV_PRESSURE) {
        int changed = stamps.cc[ch][3] != (ev->value & 127); /* kept in the place of an unused controller */
        stamps.cc[ch][3] = ev->value & 127;
        return changed;
    }
    if (ev->type != MIDI_EV_CC) return 0;
    switch (ev->cc) {
    case 1: case 8: case 10: case 33: case 42: case 66: case 68: case 71: case 72: case 74: case 76: case 77: case 91: case 93: {
        int changed = stamps.cc[ch][ev->cc] != (ev->value & 127);
        stamps.cc[ch][ev->cc] = ev->value & 127;
        return changed;
    }
    case 6: case 38: case 96: case 97: /* may set the pitch bend range or tuning */
        return 1;
    case 120: case 121: case 123: case 124: case 125: case 126: case 127:
        memset(stamps.cc[ch], 255, 128);
        stamps.pitch[ch] = -1;
        return 1;
    }
    return 0;
}

/* A channel's volume moves at sec */
static int stampAddSpan(int ch, double sec) {
    int n = stamps.spanCount[ch];
    if (n) {
        int last = (stamps.spanHead[ch] + n - 1) % STAMP_SPANS;
        if (sec - stamps.spans[ch][last].to < STAMP_SPAN_GAP || n == STAMP_SPANS) {
            stamps.spans[ch][last].to = sec;
            return 1;
        }
    }
    int at = (stamps.spanHead[ch] + n) % STAMP_SPANS;
    stamps.spans[ch][at].from = stamps.spans[ch][at].to = sec;
    stamps.spanCount[ch]++;
    return 1;
}

/* Whether the channel's volume moves before `until` */
static int stampGainMoves(int ch, double until) {
    return stamps.spanCount[ch] && stamps.spans[ch][stamps.spanHead[ch]].from < until;
}

/* When a note whose key is let go at `end` stops sounding, as far as the pedals go. HUGE_VAL: they are still down where the events end */
static double stampPedalEnd(int ch, double end) {
    int down = stamps.pedalNow[ch] != 0;
    for (int i = 0; i < stamps.pedalCount[ch]; i++) {
        int at = (stamps.pedalHead[ch] + i) % STAMP_PEDALS;
        double sec = stamps.pedals[ch][at].sec;
        if (sec > end) {
            if (!down) return end;
            if (!stamps.pedals[ch][at].down) return sec;
        }
        down = stamps.pedals[ch][at].down != 0;
    }
    return down ? HUGE_VAL : end;
}

/* Reads the MIDI events ahead of the song position and notes when each channel changes. On the audio thread, before the block's notes. */
static void stampScanEvents(double nowSec) {
    if (!stamps.scanning) {
        stamps.scan = audioEngine.eventReader;
        stamps.hasEvent = audioEngine.hasNextMidiEvent;
        stamps.event = audioEngine.nextMidiEvent;
        stamps.scannedSec = nowSec;
        memset(stamps.cc, 255, sizeof stamps.cc); /* 255: unknown, counts as a change */
        for (int ch = 0; ch < 16; ch++) {
            const ChannelState *c = &audioEngine.channels[ch];
            stamps.pitch[ch] = c->pitchWheel;
            stamps.cc[ch][7] = (uint8_t)(c->volume >> 7);
            stamps.cc[ch][11] = (uint8_t)(c->expression >> 7);
            stamps.cc[ch][10] = (uint8_t)(c->pan >> 7);
            stamps.cc[ch][91] = c->reverb;
            stamps.cc[ch][93] = c->chorus;
            stamps.changeHead[ch] = stamps.changeCount[ch] = 0;
            stamps.spanHead[ch] = stamps.spanCount[ch] = stamps.pedalHead[ch] = stamps.pedalCount[ch] = 0;
            stamps.pedalScan[ch] = stamps.pedalNow[ch] = c->sustain;
            stamps.cc[ch][39] = (uint8_t)(c->volume & 127);
            stamps.cc[ch][43] = (uint8_t)(c->expression & 127);
        }
        stamps.scanning = 1;
    }
    for (int ch = 0; ch < 16; ch++) {
        while (stamps.changeCount[ch] && stamps.changes[ch][stamps.changeHead[ch]] < nowSec) {
            stamps.changeHead[ch] = (stamps.changeHead[ch] + 1) % STAMP_CHANGES;
            stamps.changeCount[ch]--;
        }
        while (stamps.spanCount[ch] && stamps.spans[ch][stamps.spanHead[ch]].to < nowSec) {
            stamps.spanHead[ch] = (stamps.spanHead[ch] + 1) % STAMP_SPANS;
            stamps.spanCount[ch]--;
        }
        while (stamps.pedalCount[ch] && stamps.pedals[ch][stamps.pedalHead[ch]].sec < nowSec) {
            stamps.pedalNow[ch] = stamps.pedals[ch][stamps.pedalHead[ch]].down;
            stamps.pedalHead[ch] = (stamps.pedalHead[ch] + 1) % STAMP_PEDALS;
            stamps.pedalCount[ch]--;
        }
    }
    const Song *song = audioEngine.song;
    double known = atomic_load_explicit(&input.known, memory_order_acquire); /* read before the events: all up to there can be seen */
    for (int i = 0; i < 20000 && stamps.scannedSec < nowSec + STAMP_LOOKAHEAD; i++) {
        if (!stamps.hasEvent && !(song->numEvents && eventReaderNextMidi(&stamps.scan, song->segments, song->numSegments, &stamps.event))) {
            stamps.scannedSec = known; /* no more events so far; infinity after the last one */
            return;
        }
        stamps.hasEvent = 1;
        int ch = stamps.event.channel & 15;
        if (stamps.changeCount[ch] == STAMP_CHANGES) return; /* goes on when some have passed */
        double sec = stamps.event.time.sec;
        const MidiEvent *ev = &stamps.event;
        if (ev->type == MIDI_EV_CC && (ev->cc == 64 || ev->cc == 69)) {
            if (stamps.pedalCount[ch] == STAMP_PEDALS) return; /* goes on when some have passed */
            int bit = ev->cc == 64 ? 1 : 2;
            uint8_t down = (uint8_t)(ev->value >= 64 ? stamps.pedalScan[ch] | bit : stamps.pedalScan[ch] & ~bit);
            if (down != stamps.pedalScan[ch]) {
                int at = (stamps.pedalHead[ch] + stamps.pedalCount[ch]++) % STAMP_PEDALS;
                stamps.pedals[ch][at].sec = sec;
                stamps.pedals[ch][at].down = stamps.pedalScan[ch] = down;
            }
        } else if (ev->type == MIDI_EV_CC && (ev->cc == 7 || ev->cc == 11 || ev->cc == 39 || ev->cc == 43)) {
            if (stamps.cc[ch][ev->cc] != (ev->value & 127) && sec >= nowSec) stampAddSpan(ch, sec);
            stamps.cc[ch][ev->cc] = ev->value & 127;
        } else if (ev->type == MIDI_EV_CC && ev->cc == 121) {
            stamps.pedalScan[ch] = 0;
        }
        int changes = sec >= nowSec ? stampChangesSound(&stamps.event) : (stampChangesSound(&stamps.event), 0);
        for (int c = 0; c < 16 && changes; c++) {
            if ((c == ch || changes == 2) && stamps.changeCount[c] < STAMP_CHANGES) {
                stamps.changes[c][(stamps.changeHead[c] + stamps.changeCount[c]++) % STAMP_CHANGES] = sec;
            }
        }
        stamps.scannedSec = sec;
        stamps.hasEvent = 0;
    }
}

/* The release of the filter's or the pitch's envelope moves them, at another age for every note length. So such sounds get stamps for some note lengths:
 * this is the one nearest to sec, STAMP_HOLDS if nothing moves (any more). reach: how much shorter or longer the notes for it are. */
static float stampReleaseLength(const struct tsf_region *rg, float sec, float *reach) {
    const struct tsf_envelope *env = &rg->modenv;
    float cents = (float)(abs(rg->modEnvToFilterFc) > abs(rg->modEnvToPitch) ? abs(rg->modEnvToFilterFc) : abs(rg->modEnvToPitch));
    if (cents < STAMP_SWEEP_CENTS) return STAMP_HOLDS;
    float opened = env->delay + env->attack;
    float steady = env->sustain > 0.f || env->keynumToHold || env->keynumToDecay ? 1e9f : opened + env->hold + env->decay;
    if (sec >= steady) return STAMP_HOLDS;
    if (sec < opened) {
        float grid = opened / ceilf(fminf(cents / STAMP_SWEEP_CENTS, opened / STAMP_MIN_ATTACK));
        *reach = 0.5f * grid;
        return roundf(sec / grid) * grid;
    }
    float grid = fmaxf(STAMP_MIN_GRID, STAMP_SWEEP_CENTS / cents * (env->release <= 0.f ? TSF_FASTRELEASETIME : env->release));
    *reach = 0.5f * grid;
    return opened + roundf((sec - opened) / grid) * grid;
}

static StampSound *stampRequest(StampKey *k, int key, const RegionInfo *region, uint64_t shape, double pitch, float sec, float releaseSec, float reach) {
    for (StampSound *s = k->sounds; s; s = s->next) {
        if (s->region == region && s->shape == shape && s->pitch == pitch && s->releaseSec == releaseSec && s->maxSec >= sec) return s;
    }
    if (atomic_load(&stamps.bytes) + atomic_load(&stamps.listBytes) > stamps.maxBytes * 3 / 4) return NULL; /* the rest is for notes */
    const struct tsf_region *rg = region->region;
    float maxSec = 0.25f;
    while (maxSec < sec) maxSec *= 4.f;
    if (releaseSec >= 0.f) maxSec = releaseSec + reach + 0.001f;
    StampSound *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->key = key;
    s->region = region;
    s->pitch = pitch;
    s->shape = shape;
    s->precise = stamps.roomy;
    s->maxSec = maxSec;
    s->minSec = releaseSec >= 0.f ? releaseSec - reach - 0.001f : 0.f;
    s->releaseSec = releaseSec;
    s->releaseSamples = (int)((rg->ampenv.release <= 0 ? TSF_FASTRELEASETIME : rg->ampenv.release) * envelopeTimes(shapeAt(shape, SHAPE_RELEASE)) * RATE);
    if (s->releaseSamples < 1) s->releaseSamples = 1;
    s->fade = TSF_ENVELOPE_NEPERS / s->releaseSamples;
    SDL_LockMutex(stamps.lock);
    int queued = stamps.numQueued < 4096;
    if (queued) stamps.queue[stamps.numQueued++] = s;
    SDL_CondSignal(stamps.wake);
    SDL_UnlockMutex(stamps.lock);
    if (!queued) {
        free(s);
        return NULL;
    }
    s->next = k->sounds;
    k->sounds = s;
    return s;
}

static StampKind *stampKindFor(StampKey *k, int key, const RegionInfo *region, const ChannelState *ch, int bus, float pitch, float sec, float releaseSec, float reach, int request) {
    float pan = region->pan + ch->panOffset;
    int panKey = (int)lrintf((pan < -0.5f ? -0.5f : pan > 0.5f ? 0.5f : pan) * 16384.f);
    uint16_t sends = channelSends(ch, region->region, key);
    uint64_t shape = stampShape(ch, region->region);
    StampKind *found = NULL;
    for (StampKind *kind = k->kinds; kind; kind = kind->next) {
        const StampSound *s = kind->sound;
        if (s->region != region || s->shape != shape || kind->bus != bus || kind->pan != panKey || kind->sends != sends || s->pitch != pitch || s->releaseSec != releaseSec || s->maxSec < sec) continue;
        if (atomic_load(&kind->sound->ready)) return kind; /* the longest one, they are added in front */
        if (!found) found = kind;
    }
    if (found) return found;
    if (!request || k->numKinds >= STAMP_KINDS_PER_KEY) return NULL;
    StampSound *s = stampRequest(k, key, region, shape, pitch, sec, releaseSec, reach);
    StampKind *kind = s ? calloc(1, sizeof *kind) : NULL;
    if (!kind) return NULL;
    kind->sound = s;
    kind->bus = bus;
    kind->pan = panKey;
    kind->sends = sends;
    kind->parts = sends ? TSF_MIX_PARTS : 2;
    kind->gains[2] = tsf_send_reverb(sends);
    kind->gains[3] = tsf_send_chorus(sends);
    kind->lastUsed = (int)audioEngine.blockSerial;
    tsf_pan_factors(panKey / 16384.f, &kind->gains[0], &kind->gains[1]);
    kind->phase = atomic_fetch_add(&stamps.nextPhase, 1) & 0xFFFF;
    kind->next = k->kinds;
    k->kinds = kind;
    k->numKinds++;
    return kind;
}

/* Which notes a key has played lately, by the stamp they would share (in groups by a hash; a clash only makes a stamp look more useful than it is).
 * Channels with the same sound share their stamps, so this does not go by channel. */
#define STAMP_GROUPS 32
static struct { float all, group[STAMP_GROUPS]; int block; } stampRecent[128];

/* How large a part of the key's notes the stamp for this one could take, including it */
static float stampShare(int key, uint32_t hash) {
    int block = (int)audioEngine.blockSerial, age = block - stampRecent[key].block;
    float *group = &stampRecent[key].group[(hash * 2654435761u) >> 27];
    if (age) {
        float keep = age > 0 && age < 400 ? powf(0.98f, (float)age) : 0.f; /* half after 0.4 s */
        stampRecent[key].all *= keep;
        for (int i = 0; i < STAMP_GROUPS; i++) stampRecent[key].group[i] *= keep;
        stampRecent[key].block = block;
    }
    stampRecent[key].all += 1.f;
    *group += 1.f;
    return *group / stampRecent[key].all;
}

/* The number of notes on a key from which on stamps take over: shortly before voices have to be stolen, or where stamps are faster */
static int stampCrowd(void) {
    int crowd = audioEngine.layersNow * 3 / 4;
    return crowd < STAMP_LEAST ? STAMP_LEAST : crowd > STAMP_PILE ? STAMP_PILE : crowd;
}

/* Live input: how long the notes of a key and channel are, by the last ones that ended. Only for guessing which ones are worth a stamp */
static float stampUsualSec[128][16];

static void stampNoteEnded(int key, int channelIdx, float sec) {
    float *usual = &stampUsualSec[key][channelIdx];
    *usual += (sec - *usual) * 0.2f;
}

static void stampAddOpen(StampKey *k, int channelIdx, StampOpen o) {
    if (!k->freeOpen) {
        int old = k->capOpen, cap = old ? old * 2 : 128;
        k->open = realloc(k->open, (cap + 1) * sizeof *k->open);
        if (!k->open) abort();
        for (int i = cap; i > old; i--) {
            k->open[i].next = k->freeOpen;
            k->freeOpen = i;
        }
        k->capOpen = cap;
    }
    int i = k->freeOpen;
    k->freeOpen = k->open[i].next;
    o.next = 0;
    k->open[i] = o;
    if (k->openHead[channelIdx]) k->open[k->openTail[channelIdx]].next = i; else k->openHead[channelIdx] = i;
    k->openTail[channelIdx] = i;
    k->openCount[channelIdx] += o.last;
    k->numOpen += o.last;
    k->notes[k->numNotes++] = (StampNote){ .kind = o.kind, .open = i };
}

/* The oldest open note of a channel ends at a sample, counted like StampOpen.start. In the next stampRenderKey */
static void stampEndOldest(StampKey *k, int channelIdx, int at, int fade) {
    for (int last = 0; !last;) {
        int i = k->openHead[channelIdx];
        StampOpen *o = &k->open[i];
        k->openHead[channelIdx] = o->next;
        last = o->last;
        if (k->numEnds == k->capEnds) {
            k->capEnds = k->capEnds * 2 + 64;
            k->ends = realloc(k->ends, k->capEnds * sizeof *k->ends);
            if (!k->ends) abort();
        }
        k->ends[k->numEnds++] = (StampEnd){ i, at > o->start ? at - o->start : 1, fade };
    }
    k->openCount[channelIdx]--;
    k->numOpen--;
}

/* Whether nothing of the channel's state is in the way. The pedal is only in the way of notes without a known end */
static int stampFollows(const ChannelState *ch) {
    return !(ch->sostenuto || ch->modWheel || ch->pressure || ch->keyPressure || ch->balance != 8192 ||
             ch->vibratoDepth != 64 || ch->legato || ch->params[CP_MONO]);
}

/* Takes the note if stamps can and should play it. Runs on the thread that handles the key. */
static int stampTakeNote(int key, int channelIdx, int velocity, float noteGain, NoteEnd end, int delaySamples, double advanceSamples, const RegionInfo *const *match, int need) {
    if (!stamps.frames || stamps.full) return 0;
    const ChannelState *ch = &audioEngine.channels[channelIdx];
    double speed = audioEngine.blockSpeed, startSec = audioEngine.blockStartPos + delaySamples * speed / RATE;
    const uint32_t *held = audioEngine.song->held;
    int open = end.sec >= NOTE_OPEN_SEC;
    double endSec = end.sec;
    int warp = stamps.warp >> channelIdx & 1;
    if (advanceSamples > 1.5 || !stampFollows(ch) || (!warp && (tsf_bendChannels >> channelIdx & 1))) return 0;
    if (held) {
        if (ch->sustain) return 0;
    } else if (open) { /* its end comes later: the pedal must stay up for as far as is known */
        if (stamps.pedalNow[channelIdx] || stamps.pedalCount[channelIdx]) return 0;
    } else {
        endSec = stampPedalEnd(channelIdx, endSec);
        if (endSec == HUGE_VAL) return 0;
    }
    float sec = (float)((endSec - startSec) / speed);
    if (!open && sec > STAMP_MAX_SEC) return 0;
    if (audioEngine.glideCents[key] != 0.f || channelDrum(ch, key)) return 0;
    float pitch = channelPitch(ch, key);
    if (warp) pitch += stamps.centre[channelIdx] - ch->pitchSemis; /* made at the middle of the jitter */
    /* does the volume move while it sounds? then it is made without the channel's, which is put on the output */
    int bus = 0;
    if (held) bus = stamps.automated >> channelIdx & 1 ? 1 + channelIdx : 0;
    else if (open ? stamps.spanCount[channelIdx] > 0 : stampGainMoves(channelIdx, endSec + STAMP_MAX_RELEASE * speed)) bus = 1 + channelIdx;
    if (warp) bus = 1 + channelIdx;
    if (bus && !stamps.ring[bus][0][0]) return 0; /* made at the next block, see stampBeginBlock */
    float level = bus ? 1.f : channelGainAt(channelIdx, delaySamples);
    float gain = noteGain * level;
    if (!bus && level <= 1e-6f) return 0; /* a stamp would stay silent when the channel is turned up */
    if (sec < 1.f / RATE) sec = 1.f / RATE;
    int length = open ? 0 : (int)(sec * RATE + 0.5f);
    float usual = stampUsualSec[key][channelIdx];
    if (held) sec = open ? (usual > 0.f ? fminf(2.f * usual, STAMP_OPEN_SEC) : 1.f) : sec; /* a note that gets longer than its stamp goes on as a voice */
    else if (open) sec = STAMP_OPEN_SEC;

    float release = 0.f;
    for (int i = 0; i < need; i++) {
        float ring = stampRingOut(match[i], key, pitch, ch->release);
        if (match[i]->region->loop_mode == TSF_LOOPMODE_SUSTAIN || match[i]->region->group || ring > STAMP_MAX_RELEASE) return 0;
        if (ring > release) release = ring;
    }
    float reach = 0.f, releaseSec = stamps.roomy && !held && !open ? stampReleaseLength(match[0]->region, sec, &reach) : STAMP_HOLDS;
    StampKey *k = &stamps.keys[key];
    if (held) atomic_store_explicit(&stamps.playedAt[channelIdx], audioEngine.sampleClock, memory_order_relaxed);
    uint32_t alike = (uint32_t)match[0]->regionIndex * 31u + (uint32_t)match[0]->presetIndex * 1009u + (uint32_t)(int)(pitch * 64.f) * 7919u + (uint32_t)(int)(ch->panOffset * 128.f) * 263u + channelSends(ch, match[0]->region, key) * 97u;
    alike += (uint32_t)bus * 31337u;
    uint64_t shape = stampShape(ch, match[0]->region);
    alike += (uint32_t)((shape * 0x9E3779B97F4A7C15ull) >> 32);
    alike += releaseSec >= 0.f ? 3u + (uint32_t)(releaseSec * 1000.f) : (uint32_t)((sec > 0.25f) + (sec > 1.f)); /* ... and the lengths that share one */
    float share = stampShare(key, alike);
    int crowd = stampCrowd(), sounding = audioEngine.keyRings[key].count + (k->sounding + k->numNotes) / need;
    if (2 * sounding < crowd) return 0;
    float pile = share * sounding;

    double until = endSec + release * speed;
    if (!held && open) {
        if (stamps.scannedSec < startSec + STAMP_LOOKAHEAD * 0.5 || stamps.changeCount[channelIdx]) return 0;
    } else if (held) {
        /* what has been released can't follow a change, so a channel that was heard changing is left alone for as long as its notes last */
        if (usual > 0.75f * STAMP_OPEN_SEC || (stamps.changedAt[channelIdx] && audioEngine.sampleClock - stamps.changedAt[channelIdx] < (long long)((usual + release) * RATE))) return 0;
    } else if (stamps.scannedSec < until || (stamps.changeCount[channelIdx] && stamps.changes[channelIdx][stamps.changeHead[channelIdx]] < until)) return 0;

    StampKind *kinds[MAXR];
    int ready = 1;
    for (int i = 0; i < need; i++) {
        if (i) releaseSec = stamps.roomy && !held && !open ? stampReleaseLength(match[i]->region, sec, &reach) : STAMP_HOLDS;
        kinds[i] = stampKindFor(k, key, match[i], ch, bus, pitch, sec, releaseSec, reach, pile >= crowd / 6.f); /* made in advance */
        if (!kinds[i] || !atomic_load(&kinds[i]->sound->ready) || pile < crowd / (kinds[i]->live ? 6.f : 3.f)) ready = 0;
    }
    if (!ready || sounding < crowd) return 0;
    int eighths = delaySamples * 8 - (int)(advanceSamples * 8.0 + 0.5); /* voices start on the next sample, but that far into the sound */
    if (warp) eighths += (int)lrintf(8.f * stamps.warps[channelIdx].drift[STAMP_WARP_DELAY + delaySamples]); /* where the bending will find it */
    if (eighths < 0) eighths = 0;
    if (eighths > STAMP_N * 8 - 1) eighths = STAMP_N * 8 - 1;
    atomic_store(&stamps.active, 1);
    for (int i = 0; i < need; i++) {
        StampKind *kind = kinds[i];
        if (!kind->slots[0]) {
            for (int t = 0; t < STAMP_TIERS; t++) {
                kind->slots[t] = calloc(stampSlotCount(kind->sound, t), sizeof(StampSlot));
                if (!kind->slots[t]) abort();
            }
        }
        if (k->numNotes == k->capNotes) {
            k->capNotes = k->capNotes * 2 + 64;
            k->notes = realloc(k->notes, k->capNotes * sizeof *k->notes);
            if (!k->notes) abort();
        }
        float amp = gain * tsf_decibelsToGain(tsf_velocity_dB(match[i]->region, velocity));
        if (open) {
            stampAddOpen(k, channelIdx, (StampOpen){ .kind = kind, .clock = audioEngine.sampleClock + (eighths >> 3), .order = end.order, .start = stamps.block * STAMP_N + (eighths >> 3), .amp = amp,
                .gain = noteGain, .fraction = (uint8_t)(eighths & 7), .velocity = (uint8_t)velocity, .last = i == need - 1 });
        } else {
            k->notes[k->numNotes++] = (StampNote){ .kind = kind, .offset = eighths >> 3, .length = length, .amp = amp, .fraction = (uint8_t)(eighths & 7) };
        }
    }
    return 1;
}

/* Live input: a channel changes. What is set before it plays (songs often do so together with the first notes), or long after, does not count: nobody hears it change */
static void stampChannelChanged(int ch) {
    long long now = audioEngine.sampleClock, played = atomic_load_explicit(&stamps.playedAt[ch], memory_order_relaxed);
    int heard = played && now - played < RATE;
    for (int key = 0; key < 128 && !heard; key++) {
        const KeyTrack *track = &audioEngine.song->keys[key];
        uint32_t before = audioEngine.song->held[ch << 7 | key]; /* that includes the ones that start in this block */
        for (uint32_t i = 0; i < track->len && before; i++) before -= noteChannel(&track->notes[i]) == ch && noteOpen(&track->notes[i]);
        heard = before != 0;
    }
    if (heard) stamps.changedAt[ch] = now ? now : 1;
}

/* A bent channel's drift over this block, before its notes: they are placed by it */
static void stampBendAhead(int ch) {
    const float base = powf(2.f, (audioEngine.channels[ch].pitchSemis - stamps.centre[ch]) / 12.f), most = STAMP_WARP_DELAY - 3;
    float *curve = stamps.warps[ch].drift;
    memmove(curve, curve + STAMP_N, STAMP_WARP_DELAY * sizeof(float));
    float drift = curve[STAMP_WARP_DELAY - 1];
    for (int i = 0; i < STAMP_N; i++) {
        float ratio = tsf_bendChannels >> ch & 1 ? base * tsf_bend[ch][i / TSF_RENDER_EFFECTSAMPLEBLOCK] : base;
        drift += ratio - 1.f - drift / STAMP_WARP_LEAK;
        drift = drift < -most ? -most : drift > most ? most : drift;
        curve[STAMP_WARP_DELAY + i] = drift;
    }
}

/* Bends what a channel's stamps put out, as its pitch wheel does: played back from a delay line at a moving speed, STAMP_WARP_DELAY samples late. All
 * its notes move alike, as their voices would. */
static void stampBendOutput(int ch, float own[TSF_MIX_PARTS][STAMP_N]) {
    int at[STAMP_N];
    float t[STAMP_N];
    for (int i = 0; i < STAMP_N; i++) {
        float from = STAMP_WARP_DELAY + i + stamps.warps[ch].drift[i]; /* in the line, whose first 2 delays are the past */
        at[i] = (int)from;
        t[i] = from - at[i];
    }
    for (int part = 0; part < TSF_MIX_PARTS; part++) {
        float *line = stamps.warps[ch].line[part];
        memcpy(line + 2 * STAMP_WARP_DELAY, own[part], sizeof own[part]);
        for (int i = 0; i < STAMP_N; i++) {
            const float *s = line + at[i];
            float x = t[i], a = s[-1], b = s[0], c = s[1], d = s[2];
            own[part][i] = b + 0.5f * x * (c - a + x * (2.f * a - 5.f * b + 4.f * c - d + x * (3.f * (b - c) + d - a)));
        }
        memmove(line, line + STAMP_N, 2 * STAMP_WARP_DELAY * sizeof(float));
    }
}

/* Before the notes of a block: may stamps take some? */
static void stampBeginBlock(int frames) {
    if (audioEngine.song->held) {
        int silenced = 0, muted = 0, ringing = 0;
        for (int ch = 0; ch < 16; ch++) {
            const ChannelState *c = &audioEngine.channels[ch];
            long long last = atomic_load_explicit(&stamps.playedAt[ch], memory_order_relaxed);
            if (c->dirtyGain && last && audioEngine.sampleClock - last < RATE) {
                stamps.automated |= 1u << ch; /* later notes follow it, those from before go on as voices */
            }
            int bent = c->dirtyPitch && !(stamps.warp >> ch & 1);
            int gainOnly = (c->dirtyGain || c->dirtyPitch) && !c->dirtyPan && !c->dirtySends && !bent && !c->dirtyFilter && !c->dirtyVibrato && !c->dirtyRelease &&
                           !c->dirtySustain && !c->dirtySostenuto && !c->allNotesOff && !c->allSoundOff;
            if ((audioEngine.dirtyChannelMask >> ch & 1 && !gainOnly) || !stampFollows(c) || c->sustain) stampChannelChanged(ch);
            silenced += c->allSoundOff != 0;
            int quiet = c->allSoundOff || (c->gain <= 1e-6f && !(stamps.automated >> ch & 1));
            muted |= quiet && audioEngine.dirtyChannelMask >> ch & 1;
            long long played = atomic_load_explicit(&stamps.playedAt[ch], memory_order_relaxed);
            ringing += !quiet && played && audioEngine.sampleClock - played < (long long)((STAMP_MAX_SEC + STAMP_MAX_RELEASE) * RATE);
        }
        if (silenced == 16 || (muted && !ringing)) stampStop(); /* a reset, or all that still sounds is turned off: what has been released is not to ring out either */
        if (stamps.block > 1 << 21) stampStop(); /* six hours without a break: `start` would not fit an int some day */
    }
    int usable = stamps.available && stampsEnabled && !stamps.stopping && frames == STAMP_N && !audioEngine.soundFont->floatSamples;
    stamps.frames = usable ? frames : 0;
    if (stamps.available) stampFreeUnused((int)(audioEngine.blockSerial & 127));
    long long used = atomic_load(&stamps.bytes) + atomic_load(&stamps.listBytes);
    stamps.full = used > stamps.maxBytes;
    stamps.roomy = used < stamps.maxBytes * STAMP_ROOMY;
    if (stamps.frames && !audioEngine.song->held) {
        stampScanEvents(audioEngine.blockStartPos);
        for (int ch = 0; ch < 16; ch++) {
            if (stamps.spanCount[ch]) stampNeedBus(1 + ch);
        }
    } else if (stamps.frames) {
        for (int ch = 0; ch < 16; ch++) {
            if (stamps.automated >> ch & 1) stampNeedBus(1 + ch);
        }
        stamps.scanning = 0;
    } else {
        stamps.scanning = 0;
    }
    unsigned warp = stamps.frames && atomic_load_explicit(&aggressiveConvolution, memory_order_relaxed) ? jitter.channels : 0;
    for (int ch = 0; ch < 16; ch++) {
        if (!(warp >> ch & 1)) continue;
        stampNeedBus(1 + ch);
        float semis = audioEngine.channels[ch].pitchSemis;
        if (tsf_bendChannels >> ch & 1) {
            float moved = 0.f;
            for (int k = 0; k < STAMP_N / TSF_RENDER_EFFECTSAMPLEBLOCK; k++) moved += log2f(tsf_bend[ch][k]);
            semis += 12.f * moved / (STAMP_N / TSF_RENDER_EFFECTSAMPLEBLOCK);
        }
        int fresh = !(stamps.warp >> ch & 1);
        stamps.meanBend[ch] = fresh ? semis : stamps.meanBend[ch] + 0.05f * (semis - stamps.meanBend[ch]);
        /* in quarter tones, so that a few stamps do, and not back and forth between two of them */
        if (fresh || fabsf(stamps.meanBend[ch] - stamps.centre[ch]) > 0.4f) stamps.centre[ch] = roundf(2.f * stamps.meanBend[ch]) * 0.5f;
        if (fresh) memset(&stamps.warps[ch], 0, sizeof stamps.warps[ch]);
        stampBendAhead(ch);
    }
    stamps.warp = (uint16_t)warp;
}

static int stampSounding(void) {
    int n = 0;
    for (int key = 0; key < 128 && stamps.active; key++) n += stamps.keys[key].sounding;
    return n;
}

/* After the keys: the stamps' output of this block */
static void stampFinishBlock(float *out, int frames) {
    if (stamps.active) {
        int jobs = TSF_MIX_PARTS * STAMP_TIERS * stamps.numBuses;
        publishWork(WORK_STAMP, jobs, jobs - 1);
        uint64_t ticket;
        int numDone = stampOutputJobs(0, claimWork(&ticket));
        if (!reportWork(ticket, numDone)) {
            SDL_SemWait(audioEngine.workerDone);
        }
        float mix[TSF_MIX_PARTS][STAMP_N] = { { 0 } };
        int at = (stamps.block * STAMP_N) & (STAMP_RING - 1), live = 0;
        for (int b = 0; b < stamps.numBuses; b++) {
            int bus = stamps.buses[b];
            float own[TSF_MIX_PARTS][STAMP_N], (*to)[STAMP_N] = mix;
            if (bus) {
                memset(own, 0, sizeof own);
                to = own;
            }
            for (int i = 0; i <= audioEngine.numWorkers; i++) {
                StampBus *w = stamps.workers[i].bus[bus];
                for (int part = 0; part < TSF_MIX_PARTS; part++) {
                    stampAddScaled(to[part], w->ring[part] + at, 1.f, STAMP_N);
                    memset(w->ring[part] + at, 0, STAMP_N * sizeof(float));
                }
                memset(w->top, 0, sizeof w->top);
            }
            for (int t = 0; t < STAMP_TIERS; t++) {
                for (int part = 0; part < TSF_MIX_PARTS; part++) {
                    stampAddScaled(to[part], stamps.ring[bus][t][part] + at, 1.f, STAMP_N);
                    memset(stamps.ring[bus][t][part] + at, 0, STAMP_N * sizeof(float));
                }
            }
            if (bus) { /* the channel's volume as it is now, for all of it */
                float gains[STAMP_N], from = stamps.busGain[bus]; /* goes to each new value over 32 samples */
                for (int i = 0; i < STAMP_N; i += 32) {
                    float to = channelGainAt(bus - 1, i);
                    for (int k = 0; k < 32; k++) gains[i + k] = from + (to - from) * (k + 1) / 32.f;
                    from = to;
                }
                for (int part = 0; part < TSF_MIX_PARTS; part++) {
                    for (int i = 0; i < STAMP_N; i++) own[part][i] *= gains[i];
                }
                stamps.busGain[bus] = from;
                if (stamps.warp >> (bus - 1) & 1) stampBendOutput(bus - 1, own);
                for (int part = 0; part < TSF_MIX_PARTS; part++) stampAddScaled(mix[part], own[part], 1.f, STAMP_N);
            }
        }
        for (int key = 0; key < 128; key++) live |= stamps.keys[key].live;
        if (stamps.stopping) {
            for (int i = 0; i < STAMP_N; i++) {
                float fade = 1.f - (i + 1) / (float)STAMP_N;
                for (int part = 0; part < TSF_MIX_PARTS; part++) stamps.tail[part][i] = mix[part][i] * fade;
            }
            stamps.tailLeft = STAMP_N;
            stampForgetNotes();
        } else {
            for (int part = 0; part < TSF_MIX_PARTS; part++) stampAddScaled(out + part * TSF_MIX_STRIDE, mix[part], 1.f, STAMP_N);
            stamps.block++;
            stamps.idleBlocks = live ? 0 : stamps.idleBlocks + 1;
            if (stamps.idleBlocks > STAMP_RING / STAMP_N) stampForgetNotes(); /* all has been played */
        }
    }
    stamps.stopping = 0;
    if (stamps.tailLeft) {
        int n = stamps.tailLeft < frames ? stamps.tailLeft : frames, from = STAMP_N - stamps.tailLeft;
        for (int part = 0; part < TSF_MIX_PARTS; part++) stampAddScaled(out + part * TSF_MIX_STRIDE, stamps.tail[part] + from, 1.f, n);
        stamps.tailLeft -= n;
    }
}

#endif /* SHARKSYNTH_STAMP_H */
