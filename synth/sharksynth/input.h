// input.h - what the synth reads its notes and events from: a slice for every block it renders, and a ring of controller events.
// something has to fill them, one of
//   feed.h   the midi that is loaded. looks ahead, so nearly all notes have an end when they start
//   live.h   what is sent in at this moment (the KDMAPI library). nothing is known in advance, all notes are open
// both have feedStart, feedRequest, feedTake and feedGive, which is what the audio thread calls
#ifndef SHARKSYNTH_INPUT_H
#define SHARKSYNTH_INPUT_H
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef SYNTH_LIVE
    #include "../../misc/console.h"
#endif

#define FEED_EVENTS (1u << 21)      // room for controller events, a power of two (12 bytes each, only touched when used)

#define NOTE_DURATION_MAX 0x3FFFu
#define NOTE_OPEN_SEC 1e9f

// at: seconds from the start of its block, up to a sample before it. so it is as exact after an hour as at the start of a song
// meta = duration (14 bits, milliseconds, NOTE_DURATION_MAX: open) | velocity (7 bits) << 14 | channel (4 bits) << 21 | count (7 bits) << 25
// count: how many notes like this one start at the same moment, see note_count_code. the duration is the one of the longest. open ones are always alone
typedef struct { float at; uint32_t meta; } Note;

#define NOTE_META(velocity, channel) ((uint32_t)(velocity) << 14 | (uint32_t)(channel) << 21)
#define NOTE_ALIKE (0x7FFu << 14)   // the velocity and the channel
static int synthFullVelocity; // every note is played as if its velocity was 127
#define NOTE_ONE (1u << 25)
static inline int noteVelocity(const Note* note) { return (int)((note->meta >> 14) & 127u); }
static inline int noteChannel(const Note* note) { return (int)((note->meta >> 21) & 15u); }
// up to 64 it is exact: code + 1. from there on it doubles every 16 codes, that is steps of 4.4% (0.19 dB), up to 1024
#define NOTE_COUNT_EXACT 64
static inline int noteCount(const Note* note)
{
    static const uint8_t step[16] = { 0, 3, 6, 9, 12, 15, 19, 23, 27, 31, 35, 39, 44, 49, 54, 59 };
    const int code = (int)(note->meta >> 25);
    return code < NOTE_COUNT_EXACT ? code + 1 : (NOTE_COUNT_EXACT + step[code & 15]) << (code - NOTE_COUNT_EXACT) / 16;
}
static inline uint32_t note_count_code(float count)
{
    if (count < NOTE_COUNT_EXACT + 0.5f) return count < 1.5f ? 0 : (uint32_t)(count - 0.5f);
    const int code = NOTE_COUNT_EXACT + (int)(16.f * log2f(count / NOTE_COUNT_EXACT) + 0.5f);
    return (uint32_t)(code < 127 ? code : 127);
}
static inline int noteOpen(const Note* note) { return (note->meta & NOTE_DURATION_MAX) == NOTE_DURATION_MAX; }
static inline float noteEndSec(const Note* note, double blockPos)
{
    return noteOpen(note) ? NOTE_OPEN_SEC : (float)(blockPos + note->at + (note->meta & NOTE_DURATION_MAX) * 0.001);
}

// when a note ends. open ones are counted by channel and key: the n-th one to start is the n-th one to end
typedef struct { float sec; uint32_t order; } NoteEnd;

// open notes of a channel and key end in this block, the oldest ones: at sec, and after that `left` of all that have started, also in this block, are held
typedef struct { float sec; uint16_t key, channel; uint32_t left; } LateOff;

// the notes of a key in the current block
typedef struct
{
    const Note* notes;
    uint32_t len;
    const LateOff* late;
    uint32_t numLate;
} KeyTrack;

typedef struct { char unused; } NoteCursor;
static inline const Note* noteCursorAt(NoteCursor* cursor, const KeyTrack* key, uint32_t index) { (void)cursor; return &key->notes[index]; }

// index of the first note starting at or after sec, from the start of the block
static inline uint32_t findKeyStartIndex(NoteCursor* cursor, const KeyTrack* key, float sec)
{
    (void)cursor;
    uint32_t lo = 0, hi = key->len;
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (key->notes[mid].at < sec) lo = mid + 1; else hi = mid;
    }
    return lo;
}

enum MidiEventType
{
    MIDI_EV_CC        = 1,
    MIDI_EV_PROGRAM   = 2,
    MIDI_EV_PITCH     = 3,
    MIDI_EV_SYS_RESET = 4,
    MIDI_EV_PRESSURE  = 5,
    MIDI_EV_KEY_PRESSURE = 6, // cc: the key
    MIDI_EV_PARAM     = 7,    // these three: see params.h. a system reset has the SYSTEM_... as its value
    MIDI_EV_MASTER    = 8,
    MIDI_EV_DRUM      = 9
};

typedef struct
{
    struct { float sec; } time;
    uint16_t value;
    uint8_t type, channel, cc;
} MidiEvent;

#include "params.h"

typedef struct { uint64_t index; } EventReader;

typedef struct { int64_t tick; double sec, secPerTick; } TempoSegment;

typedef struct
{
    KeyTrack keys[128];
    int numEvents;              // always 1, there may be some
    TempoSegment* segments;
    int numSegments;
    const uint32_t* held;       // live input: how many notes are held, by channel << 7 | key. NULL when ends and events are known ahead
} Song;

typedef struct { float sec; uint16_t ck; } FeedLate;      // ck: channel << 7 | key

typedef struct FeedSlice
{
    struct FeedSlice* next;
    unsigned gen;               // of the request it is for
    double pos;                 // when the block starts
    uint64_t evStart;           // the first controller event of the request
    Note* notes;
    uint32_t numNotes, capNotes;
    uint32_t first[129];        // notes[first[key]] .. notes[first[key + 1]]
    LateOff* late;
    uint32_t lateFirst[129];
} FeedSlice;

static Song feedSong = { .numEvents = 1 };

static struct
{
    SDL_mutex* lock;
    FeedSlice* spare;           // under the lock
    int numSpare;
    MidiEvent* events;
    uint64_t evStart;           // the first one of the request
    _Atomic uint64_t evWritten, evConsumed;
    _Atomic double known;       // all controller events before this moment are there
    _Atomic int glides;         // notes may glide or cut each other off (portamento, mono), so the synth looks at the order they come in
} input;

#define feed_need(p) feed_check((p) != NULL)
static void feed_check(int ok)
{
    if (ok) return;
#ifdef SYNTH_LIVE
    fprintf(stderr, "out of memory for the notes of the synth\n");
    exit(1);
#else
    Console_Fatal("out of memory for the notes of the synth");
#endif
}

static void feed_event(float sec, int type, int channel, int cc, int value)
{
    const uint64_t w = atomic_load_explicit(&input.evWritten, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&input.evConsumed, memory_order_acquire);
    if (r < input.evStart) r = input.evStart;
    if (w - r >= FEED_EVENTS) return; // more than two million in a block, the ahead pass waits otherwise
    if ((type == MIDI_EV_CC && (cc == 84 || cc == 126 || ((cc == 65 || cc == 68) && value >= 64))) || (type == MIDI_EV_PARAM && cc == CP_MONO && value))
        atomic_store_explicit(&input.glides, 1, memory_order_relaxed);
    input.events[w & (FEED_EVENTS - 1)] = (MidiEvent){ { sec }, (uint16_t)value, (uint8_t)type, (uint8_t)channel, (uint8_t)cc };
    atomic_store_explicit(&input.evWritten, w + 1, memory_order_release);
}

static int eventReaderNextMidi(EventReader* reader, const TempoSegment* segments, int numSegments, MidiEvent* out)
{
    (void)segments;
    (void)numSegments;
    const uint64_t oldest = atomic_load_explicit(&input.evConsumed, memory_order_relaxed);
    if (reader->index < oldest) reader->index = oldest;
    if (reader->index >= atomic_load_explicit(&input.evWritten, memory_order_acquire)) return 0;
    *out = input.events[reader->index++ & (FEED_EVENTS - 1)];
    return 1;
}

// the reader from which on events are at or after sec
static EventReader eventReaderSeekBefore(const Song* song, float sec)
{
    (void)song;
    uint64_t lo = atomic_load_explicit(&input.evConsumed, memory_order_relaxed), hi = atomic_load_explicit(&input.evWritten, memory_order_acquire);
    while (lo < hi)
    {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (input.events[mid & (FEED_EVENTS - 1)].time.sec < sec) lo = mid + 1; else hi = mid;
    }
    return (EventReader){ lo };
}

#define FEED_LIMIT ((double)(BLOCK - 1) / RATE) // seconds from the start of a block that belong to it, see advanceSongBlock. the last sample is in the next one

static FeedSlice* feed_slice_new(uint32_t numNotes)
{
    SDL_LockMutex(input.lock);
    FeedSlice* s = input.spare;
    if (s) { input.spare = s->next; input.numSpare--; }
    SDL_UnlockMutex(input.lock);
    if (!s) { s = calloc(1, sizeof(*s)); feed_need(s); }
    if (s->capNotes < numNotes || s->capNotes / 2 > numNotes + 4096) // too small, or a waste
    {
        free(s->notes);
        s->capNotes = numNotes + numNotes / 4 + 256;
        s->notes = malloc(s->capNotes * sizeof(Note));
        feed_need(s->notes);
    }
    s->numNotes = numNotes;
    s->next = NULL;
    return s;
}

// with the lock held
static void feed_slice_free(FeedSlice* s)
{
    if (!s) return;
    free(s->late);
    s->late = NULL;
    s->next = input.spare;
    input.spare = s;
    input.numSpare++;
}

static int input_start(void)
{
    if (!input.lock) input.lock = SDL_CreateMutex();
    if (!input.events) input.events = malloc(FEED_EVENTS * sizeof(*input.events));
    return input.lock && input.events;
}
#endif
