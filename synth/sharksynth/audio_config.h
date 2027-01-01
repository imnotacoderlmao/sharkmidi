/* audio_config.h - Audio engine tuning constants, data structures, and global state. */
#ifndef SHARKSYNTH_AUDIO_CONFIG_H
#define SHARKSYNTH_AUDIO_CONFIG_H

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#ifdef _WIN32
#include <malloc.h>
#endif
#include "sdl_shim.h"

#define RATE 48000

#ifndef GRAIN
#define GRAIN 128 /* samples: song-position stamp spacing and idle block size */
#endif

#ifndef BLOCK
#define KMIN 4             /* notes closer than 4 samples (>12 kHz) are summed */
#define BLOCK 512 /* longest render block while playing; multiple of GRAIN dividing RINGF */
#endif

#define MAXL 1024         /* Voices/key limit (UI allows 1..1024) */
#define MAXR 10           /* SoundFont regions sounding at once per key+velocity */
#define IDLE_TARGET 1536u /* ring fill while idle; must exceed device callback size (1024) */
#define RINGF 16384u      /* output ring frames (power of two, multiple of BLOCK) */
#define NSTAMP (RINGF / GRAIN)
#define LOAD_SCALE 100000 /* of statCpuLoad, at most 10000 % fit in the int */

_Static_assert(BLOCK % GRAIN == 0 && RINGF % BLOCK == 0,
               "BLOCK must be a multiple of GRAIN and divide RINGF");

#ifdef SYNTH_LIVE /* both need RATE and BLOCK */
#include "live.h"
#else
#include "feed.h"
#endif

/* Lookahead peak limiter settings */
#define LA 64 /* limiter lookahead, samples (~1.3 ms @ 48 kHz) */
#ifndef LIM_THRESH
#define LIM_THRESH 0.9f /* linear ceiling (-0.92 dBFS) */
#endif
#ifndef LIM_ADAPT
#define LIM_ADAPT 1 /* 1: program-dependent release, 0: fixed LIM_REL_MS */
#endif
#ifndef LIM_REL_FAST_MS
#define LIM_REL_FAST_MS 25.f
#endif
#ifndef LIM_REL_SLOW_MS
#define LIM_REL_SLOW_MS 400.f
#endif
#ifndef LIM_DEPTH_MS
#define LIM_DEPTH_MS 300.f
#endif
#ifndef LIM_DEPTH_FULL
#define LIM_DEPTH_FULL 0.15f /* average linear gain reduction for full slow release */
#endif
#ifndef LIM_REL_MS
#define LIM_REL_MS 83.3f
#endif
/* After a loud part the gain returns quickly, in LIM_RECOVER_MS, once LIM_CALM parts of 15 ms have passed without another one; when loud hits come
 * regularly, not before the next one is overdue */
#ifndef LIM_RECOVER_MS
#define LIM_RECOVER_MS 40.f
#endif
#ifndef LIM_PREDICT
#define LIM_PREDICT 1
#endif
#define LIM_CALM 4
#define LIM_PARTS 48
#define LIM_PART_SAMPLES (RATE * 15 / 1000)

typedef struct {
    float depth;            /* average reduction lately */
    float least[LIM_PARTS]; /* lowest gain that was needed in each of the last parts */
    float calmLeast, watchLeast; /* over the last LIM_CALM parts, over the last `watch` parts */
    int pos, samples, watch, sinceHit, gap;
} LimiterRelease;

/* Velocity curve: 1 = squared (vel/127)^2, 0 = linear vel/127 */
#ifndef VEL_CURVE_POW2
#define VEL_CURVE_POW2 1
#endif

/* Voice coalescing, stealing, and crossfade settings */
#define GMAX 16.f /* max gain a merged stack may add (+24 dB) */
#define GMAX2 (GMAX * GMAX)
#define GMAX_LINEAR 256.f /* the same with linear_coalesce (+48 dB): that many notes at once add up in full */

#define SHARKSYNTH_RELEASE_DB_THRESH -80.0 /* released voices end at this gain ... */
#define RELEASE_DB_MANY -60.0f /* ... at this one from DENSE_FROM voices on ... */
#ifndef RELEASE_DB_DENSE
#define RELEASE_DB_DENSE -45.0f /* ... or up to here in dense, loud passages, see updateDensePrecision */
#endif
#define DENSE_FROM 1000.f /* sounding voices from which on precision is traded for speed; below, nothing is */
#define DENSE_FULL 8000.f /* and where the release floor may rise all the way */
#define DENSE_FILTER_CENTS 10.f /* filter precision in dense passages: 1/10 semitone */
#ifndef RELEASE_MASK
#define RELEASE_MASK 0.25f
#endif
#define FADE_MIN 48
#define TAIL_MAX 192       /* max in-place replacement crossfade tail (4 ms @ 48 kHz) */
#define TAIL_MIN_RENDER 12 /* below this gap, skip separate old-tail render */
#define KMAX (BLOCK / KMIN)
#define LAYERS_LOAD_MAX 0.85f  /* rendering may take this part of the time, beyond there are fewer layers ... */
#define LAYERS_LOAD_AIM 0.75f  /* ... so many that it takes this */
#define LAYERS_LOAD_EASY 0.65f /* below, they come back, after LAYERS_WAIT such blocks */
#ifndef LAYERS_WAIT
#define LAYERS_WAIT 24
#endif
#define LAYERS_LEAST 64
#define XMAX (BLOCK / KMIN)
#define RMAX (2 * BLOCK / KMIN)
#define RMIN 4             /* retriggers closer than RMIN fuse in power */
#define BUCKET_SAMP 96     /* absolute-clock coalescing bucket width (~2 ms @ 48 kHz) */
#define BUCKET_SCAN_CAP 512
#define MAX_KEY_TRIGS (2 * BLOCK / KMIN)
#define SPREAD_LEN 256     /* per-key Haas decorrelator ring length (power of two) */
#define EV_SCAN_CAP 16384  /* CC-spam cap per block */
#define REMAIN_CHUNK_SAMPLES 1024

/* Parallel worker pool */
#define MAXWORK 63 /* worker threads besides the audio thread itself */
#define PAR_MIN 96 /* parallelize above this many sounding voices */
#define VCHUNK 24
#define VOICES_PER_HELPER 32 /* no more workers are woken than there is work for */
#define SPLIT_KEYS_BELOW 16  /* with fewer sounding keys, long ones are shared between threads (without per-key DSP) */
#define MAXWORKITEMS 4096
#define MAX_CUTS 256         /* per block */
#define CUT_SCAN 256         /* notes per key and block that are looked at for it; more are a wall of sound anyway */
#define EXCLUSIVE_RELEASE_SEC 0.315f /* how fast a sound ends when another one of its exclusive class starts (-2000 timecents) */
#define VOICE_DEAD 0xFFFFFFFFu /* never used as a slot tag */
#define BANK_KEY_VOICES 24 /* dense passages: voices of keys with at least this many share filters */
#define INGEST_PAR_VOICES 8192 /* from this many sounding voices on, each key's notes are handled by the thread that renders it, right before that */

static inline float velocityCurve(int velocity) {
    float norm = (float)velocity / 127.f;
    return VEL_CURVE_POW2 ? (norm * norm) : norm;
}

typedef struct {
    int key;
    int begin;
    int end;
    int advance;     /* handle the key's notes of this block first; begin and end are set after that */
    int weight;      /* voices, or as much other work */
    int singleOwner; /* 1 when this worker owns the entire key (enables lock-free per-key DSP) */
} RenderWorkItem;

typedef struct {
    const struct tsf_region *region;
    float pan;
    float panLeft;
    float panRight;
    float baseGainDB;
    float baseFilterCutoff;
    float baseFilterQInv;
    double pitchOutputFactor;
    struct tsf_voice_lowpass lowpass;
    unsigned int loopStart;
    unsigned int loopEnd;
    int presetIndex;
    int regionIndex;
    uint8_t isLooped;
} RegionInfo;

typedef struct {
    const RegionInfo **regions;
    int count;
} KeyRegionList;

typedef struct {
    KeyRegionList keyRegions[128];
    RegionInfo *regionInfos;
    uint8_t exclusive[128]; /* the exclusive class of each key's sound, 0 = none */
    const RegionInfo **keyRegionBuf;
    float **remainEnergy; /* normalized cumulative remaining energy per chunk, NULL for loops */
    int numRegions;
    int maxRegionsPerKeyVel;
} PresetCache;

typedef struct {
    uint8_t bankMsb; /* for the next program ... */
    uint8_t bankLsb;
    uint8_t programMsb; /* ... and of this one */
    uint8_t programLsb;
    uint8_t drumMap; /* 0: no drums, see params.h */
    uint16_t volume;
    uint16_t expression;
    uint16_t pan;
    uint16_t pitchWheel;
    uint16_t modWheel;
    uint16_t balance;
    uint16_t portamentoTime;
    uint16_t params[CP_NUM]; /* see params.h */
    ParamNumber param; /* what data entry sets */
    uint8_t program;
    uint8_t keyPressure; /* some key has one, see audioEngine.keyPressure */
    uint8_t pressure;
    uint8_t cutoff;
    uint8_t resonance;
    uint8_t release; /* CC72, 73 and 75 to 78: 64 is what the sound has */
    uint8_t attack;
    uint8_t decay;
    uint8_t vibratoRate;
    uint8_t vibratoDepth;
    uint8_t vibratoDelay;
    uint8_t portamento;
    uint8_t glideFrom; /* CC84: the key the next note comes from, 255: none */
    uint8_t soft;
    uint8_t legato;
    uint8_t tuned; /* there is a scale tuning */
    uint8_t sustain; /* bit 0: CC64, bit 1: CC69 */
    uint8_t sostenuto;
    uint8_t reverb; /* CC91 and CC93 */
    uint8_t chorus;
    int presetIndex;
    float gain;
    float gainDB;
    float panOffset;
    float pitchSemis;
    int dirtyGain;
    int dirtyPan;
    int dirtySends;
    int dirtyPitch;
    int dirtyFilter;
    int dirtyVibrato;
    int dirtyRelease;
    int dirtySustain;
    int dirtySostenuto;
    int allNotesOff;
    int allSoundOff;
    int sostenutoLatch;
} ChannelState;

typedef struct {
    int voiceIndices[MAXR];
    int numVoices;
    unsigned tag;
    float endSec;
    uint32_t order; /* of an open note, see NoteEnd */
    float startAmp;
    float cachedLevel;
    int isReleasing;
    int levelBlock;
    long long startClock;
    int kickBlock;
    int kickFirst;
    int kickCount;
    uint8_t channel;
    uint8_t sustainHeld;
    uint8_t sostenutoHeld;
    uint8_t exclusive; /* class of the note's sound, see PresetCache */
} VoiceSlot;

typedef struct {
    int offset;
    float amp;
} NoteKick;

/* Exact in-block voice replacement.
 * preReleaseOffset: block offset where the replaced note ends (release first), or -1. */
typedef struct {
    int offset;
    int velocity;
    int fadeSamples;
    int nextIndex;
    int channel;
    float gain;
    double advanceSamples;
    const RegionInfo *info;
    int preReleaseOffset;
} PendingRetrig;

typedef struct {
    VoiceSlot slots[MAXL];
    int count;
    uint16_t heap[MAXL];
    uint16_t heapPos[MAXL];
    float prio[MAXL]; /* of each slot, while the heap is valid */
    int heapLen;
    int heapBlock;
    int lastSlotIndex;
    long long lastStartClock;
} KeyVoiceRing;

typedef struct { /* 64 bytes; the first ones are what every block reads */
    int startOffset;
    int stopOffset;
    int16_t kickCount;
    int16_t retrigHead;
    uint8_t fresh;
    int16_t kickFirst;
    int16_t retrigTail;
    int quickFade;
    float scale;
    float baseGainDB;
    float basePan;
    float baseFilterCutoff;
    float baseFilterQInv;
    double basePitchTC;
    long long lastStartClock;
} VoiceTiming;
typedef char voice_timing_size_check[sizeof(VoiceTiming) == 64 ? 1 : -1];

typedef struct { /* see audio_loops.h */
    int16_t group;     /* the loop group of the key it is merged into, or -1 */
    int16_t group2;    /* a second one if its filter cutoff lies between them, or -1 */
    float endSec;      /* when its note ends, as far as known */
    float weight;      /* its volume in the group's mix */
    float weight2;
    uint32_t mergedAt; /* LoopGroup.elapsed at that time */
    uint32_t retryAt;  /* renderSerial from which on to try merging it */
} VoiceLoop;

enum AudioCommandType {
    AUDIO_CMD_SEEK,
    AUDIO_CMD_PLAY,
    AUDIO_CMD_SF,
    AUDIO_CMD_POOL
};

typedef struct {
    int type;
    int argA;
    double argD;
    int64_t tick;
    void *ptr;
    SDL_sem *ack;
} AudioCommand;

typedef struct {
    double pos;
    float speed;
    unsigned epoch; /* of the last Synth_Play */
} PositionStamp;

/* Settings modified directly by the UI (plain word-sized fields read by the render thread). */
typedef struct {
    double speed;
    float volume;
    int minVelocity;
    int maxLayers;
} AudioSettings;

static AudioSettings audioSettings = {
    .speed        = 1.0,
    .volume       = 0.7f,
    .minVelocity  = 0, /* notes up to this velocity are silent, 5 in APlusMidiPlayer */
    .maxLayers    = 32
};

/* Portamento: a voice on its way to the pitch of its key */
#define KEY_GLIDES 8
typedef struct { int voice; unsigned tag; float cents, step; } VoiceGlide;
#define MAX_GLIDES 512 /* notes per block whose start is looked at for it */

static struct {
    tsf *soundFont;
    Song *song;
    double pos;
    int playing;
    FeedSlice *slice;     /* the notes of this block, see feed.h */
    FeedSlice *nextSlice; /* ... of the next one */
    unsigned feedGen;
    unsigned epoch;
    int layers;
    int layersNow;          /* fewer while rendering takes too long, if the governor is on: see layersForLoad */
    float loadLately;
    int easyBlocks;
    int regionsPerSlot;
    int voicesPerKey;

    unsigned keyTag[128];
    PresetCache *presets;
    int numPresets;
    int hasDrumKit;

    ChannelState channels[16];
    int dirtyChannelMask;
    uint8_t keyPressure[16][128];
    uint16_t master[MP_NUM]; /* see params.h */
    float masterNow[2]; /* left and right, as the limiter has it; -1: takes the new one at once */
    DrumParams drums;
    uint8_t drumSet[DRUM_MAPS][128]; /* there is something in drums for the key */

    /* Notes of this block that end others of their exclusive class (hi-hats) */
    struct { long long clock; uint8_t exclusive, channel; } cuts[MAX_CUTS]; /* exclusive 255: ends all of the channel (mono) */
    int numCuts;
    struct { float at; uint8_t key, channel, from; } glides[MAX_GLIDES]; /* notes of this block that start at the pitch of another key */
    int numGlides;
    uint8_t lastKey[16]; /* + 1 */
    float glideCents[128]; /* of the note that is being started, 0: it does not glide */
    VoiceGlide keyGlides[128][KEY_GLIDES];
    uint8_t numKeyGlides[128];

    EventReader eventReader;
    MidiEvent nextMidiEvent;
    int hasNextMidiEvent;

    /* Note tracking and voice pools */
    uint32_t nextNoteIndex[128];
    uint32_t openStarted[128][16]; /* open notes by channel, see NoteEnd */
    int *freeVoiceStack[128];
    int *activeVoiceList[128];
    int *freeVoiceBuf;
    int *activeVoiceBuf;
    int freeVoiceTop[128];
    int activeVoiceCount[128];
    uint8_t keyNotesPending[128]; /* its notes of this block are handled when it is rendered */
    uint8_t keyReclaimed[128]; /* finished voices of the key were already returned this block (during the note pass) */
    KeyVoiceRing keyRings[128];
    VoiceTiming *voiceTiming;
    VoiceLoop *voiceLoop;
    int splitKeys;         /* this block shares single keys between threads */
    uint32_t renderSerial; /* counts rendered blocks */
    uint32_t *voiceOwner; /* per voice: playIndex (= tag of the owning slot) while it plays, VOICE_DEAD once it has stopped.
                             Kept so that the note pass can tell which voices are alive without loading every voice. */

    /* Per-block event queues */
    NoteKick kicks[128][KMAX];
    int numKicks[128];
    PendingRetrig retrigs[128][RMAX];
    int numRetrigs[128];
    int keyMergedCount[128];
    NoteKick exciterHits[128][XMAX];
    int numExciterHits[128];
    float keySpreadTarget[128];

    /* Per-key Haas stereo decorrelator and transient exciter DSP state */
    float spreadBuf[128][SPREAD_LEN];
    int spreadIdx[128];
    float keySpread[128];
    float keySpreadLP[128];
    float transEnv[128];
    float transLP[128];

    /* Adaptive ring buffer target */
    int playBlocks;
    int primed;
    int playTarget;
    int leastTarget;
    int calmBlocks;
    unsigned lastUnderrunSeen;

    /* Block clock */
    long long sampleClock;
    unsigned blockSerial;
    int blockFrames;
    double blockStartPos;
    double blockSpeed;
    double blockEndPos;
    float blockEventLimit;
    double blockNoteLimit;  /* the same from the start of the block */

    /* Lookahead peak limiter */
    float limDelay[LA][2];
    float limNeed[LA + 1];
    double limGainSum;
    float limGainHist[LA];
    float limGain;
    LimiterRelease limRelease;
    int limDelayIdx;
    int limNeedIdx;
    int limGainIdx;
    int bypassLimiter;

    /* Lock-free single-producer/single-consumer output ring */
    float ring[RINGF * 2];
    PositionStamp stamps[NSTAMP];
    atomic_uint writePos;
    atomic_uint readPos;
    atomic_uint flushGen;
    atomic_uint flushPos;
    unsigned localReadPos;
    unsigned cbFlushGen;
    int cbHold; /* callbacks left that may wait for a lead, after a flush */
    double outputLatency;      /* seconds from the callback until its first sample is heard */
    atomic_uint heardSeq;      /* odd while the next four are written */
    _Atomic double heardPos;   /* song position of the first sample of the last device buffer ... */
    _Atomic double heardTime;  /* ... and when it is heard */
    atomic_int heardMoving;    /* whether the song was running there (a pause is heard later than it is made) */
    atomic_uint heardEpoch;
    atomic_uint underruns;

    /* Engine thread and command queue */
    SDL_Thread *engineThread;
    SDL_sem *needRenderSem;
    atomic_int quitFlag;
    int hasAudioDevice;
    SDL_mutex *cmdMutex;
    AudioCommand cmdQueue[256];
    int cmdCount;

    /* Parallel worker threads and scratch buffers */
    SDL_Thread *workerThreads[MAXWORK];
    SDL_sem *workerGo[MAXWORK];
    SDL_sem *workerDone;
    int numWorkers;
    /* The current job: next item in the low half, number of items above it, WORK_INGEST or 0 on top. One value, so a worker
     * that wakes up late sees either a finished job or the new one, never a mixture. */
    _Atomic uint64_t workTicket;
    atomic_int workItemsDone;
    int workerMixed[MAXWORK + 1]; /* this worker's mix belongs to the current block */
    int ingestKeys[128];
    int numIngestKeys;
    RenderWorkItem workItems[MAXWORKITEMS];
    int numWorkItems;
    int renderFrames;
    float mix[MAXWORK + 1][TSF_MIX_SIZE]; /* left, right and what goes to the effects, see TSF_MIX_STRIDE; [0]: the sum */
    float monoBuf[MAXWORK + 1][BLOCK];
    float keyMix[MAXWORK + 1][TSF_MIX_SIZE];
    float tailMix[MAXWORK + 1][TSF_MIX_SIZE]; /* crossfades that reach into the next block */
    int tailLen[MAXWORK + 1];

    int dense;      /* this block trades precision for speed, see DENSE_FROM */
    float mixLevel; /* loudness of the voices: RMS, drops at once and rises slowly */

    /* HUD statistics */
    atomic_int statActiveVoices;
    atomic_int statStampedNotes; /* sounding without a voice, see stamp.h */
    atomic_int statCpuLoad;      /* % of the time there is, * LOAD_SCALE: the average moves in small steps */
} audioEngine; /* what does not start as 0 is set in audioInitCore: with a value here all 18 MB of it would be in the executable */

/* ---------- sharing work between the audio thread and its workers ---------- */
#define WORK_INGEST (1ull << 63)
#define WORK_STAMP (1ull << 62)
#define WORK_MODES (WORK_INGEST | WORK_STAMP)

/* 128-byte aligned memory (two cache lines, the pair the hardware prefetcher fetches together); NULL when out of memory. */
static void *alignedAlloc(size_t size) {
#ifdef _WIN32
    return _aligned_malloc(size, 128);
#else
    void *p = NULL;
    return posix_memalign(&p, 128, size) ? NULL : p;
#endif
}

static void alignedFree(void *p) {
#ifdef _WIN32
    _aligned_free(p);
#else
    free(p);
#endif
}

/* Takes the next item of the current job; -1 if there is none left. */
static inline int claimWork(uint64_t *ticketOut) {
    uint64_t ticket = atomic_fetch_add(&audioEngine.workTicket, 1);
    uint32_t idx = (uint32_t)ticket;
    *ticketOut = ticket;
    return idx < ((ticket & ~WORK_MODES) >> 32) ? (int)idx : -1;
}

/* Reports finished items. True for the one thread that completes the job (so never for one that did nothing). Only call it when claimWork has run dry: until all claimed items
 * are reported no new job can start. */
static inline int reportWork(uint64_t ticket, int numDone) {
    int total = (int)((ticket & ~WORK_MODES) >> 32);
    return numDone > 0 && atomic_fetch_add(&audioEngine.workItemsDone, numDone) + numDone == total;
}

static void publishWork(uint64_t mode, int numItems, int helpers) {
    atomic_store(&audioEngine.workItemsDone, 0);
    atomic_store(&audioEngine.workTicket, mode | (uint64_t)numItems << 32);
    if (helpers > numItems - 1) {
        helpers = numItems - 1;
    }
    if (helpers > audioEngine.numWorkers) {
        helpers = audioEngine.numWorkers;
    }
    for (int w = 0; w < helpers; w++) {
        SDL_SemPost(audioEngine.workerGo[w]);
    }
}

/* Decoded notes around each key's play position (a key is only ever advanced by one thread at a time). */
static NoteCursor audioNoteCursors[128];

#endif /* SHARKSYNTH_AUDIO_CONFIG_H */
