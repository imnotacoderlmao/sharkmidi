// feed.h - gives the synth its notes from eventArr. takes the place of song.h, notes.h and events.h of APlusMidiPlayer, with the same
// names, so that the rest of the synth reads notes the way it always did.
//
// the synth wants to know when a note ends at the moment it starts, eventArr only has the note offs. so a thread of its own goes through
// the events twice at the same time:
//   the ahead pass   runs FEED_AHEAD seconds in front. it lists when each key of each channel is let go (offs), and copies the controller events
//   the note pass    makes a slice for every block the synth will render: its notes sorted by key, each with the end the ahead pass has found. black midis
//                    start hundreds of the same note at the same moment, these are put together (see Note)
// the n-th note on of a channel and key ends at its n-th note off, so the offs are plain queues, and offs at the same moment are one entry.
// a note that is longer than the ahead pass can see is "open": it goes on until a late off is delivered in the slice where it ends
#ifndef SHARKSYNTH_FEED_H
#define SHARKSYNTH_FEED_H
#include "input.h"
#ifdef __GLIBC__
    #include <malloc.h>
#endif
#include "../../parse/midistorage.h"
#include "../sound.h"

#define FEED_AHEAD 9.5              // seconds. stamps look 9 ahead (STAMP_LOOKAHEAD)
#define FEED_SLICES 96              // slices made in advance, about a second: a pile of notes that takes long to sort is ready before it is due
#define FEED_NOTES (12 << 20)       // ... but not more notes than this (8 bytes each)
#ifndef FEED_OFFS
#define FEED_OFFS (16 << 20)        // entries in the off queues at which the ahead pass waits (8 bytes each)
#endif
#define FEED_OFFS_LOW (4 << 20)     // when slices run out the ahead pass waits from these on already, if it is FEED_AHEAD_LOW seconds in front
#define FEED_AHEAD_LOW 1.0
#define FEED_STEP (64 << 10)        // bytes the ahead pass reads before it looks whether something else is wanted
#define FEED_CHECKPOINT (8 << 20)   // bytes of events between the states kept for seeking
#define FEED_PIECE (4 << 20)

// ---- the feeder ---------------------------------------------------------------------------------------------------------------
typedef struct { float sec; uint32_t count; } FeedOff;
typedef struct FeedOffChunk { struct FeedOffChunk* next; FeedOff off[63]; } FeedOffChunk;
typedef struct { FeedOffChunk *first, *last; uint32_t head, tail; } FeedOffQueue; // from head in the first chunk to tail in the last one. empty: no chunks
#define FEED_CHUNKS 2048            // are allocated at once, 1 MB
typedef struct FeedChunks { struct FeedChunks* next; FeedOffChunk chunks[FEED_CHUNKS]; } FeedChunks;

typedef struct { TimingCursor at; EvReader reader; int segment; double sec; } FeedPass; // at: the group that comes next, sec: when

// what a channel is set to, 255: not set
typedef struct
{
    uint8_t cc[128];
    uint8_t program, programMsb, programLsb, pressure; // the bank counts when the program is chosen
    ParamNumber param;
    uint16_t bend;
    uint16_t params[CP_NUM];    // PARAM_UNSET: not set
    uint8_t keyPressure[128];   // 0: none
} FeedChannel;

typedef struct
{
    int64_t group;              // before this tick group
    uint32_t sounding[2048];    // note ons without an off yet, by channel << 7 | key
    FeedChannel channels[16];
    uint16_t master[MP_NUM];    // PARAM_UNSET: not set
    DrumParams drums;
} FeedState;

static struct
{
    SDL_Thread* thread;
    SDL_cond *wake, *idled;
    int quit;

    // under the lock
    unsigned request, gen;      // gen: the request that is being worked on
    int64_t wantTick;           // -1: stop
    FeedSlice *head, *tail;
    int numSlices;
    int64_t numNotes;

    // the feeder's own
    int running;
    FeedPass ahead, notes;
    double startSec;
    int64_t sliceIndex;
    uint32_t sysex;
    int sysexSegment;
    uint32_t sounding[2048];    // ahead pass: note ons whose off has not come
    uint32_t skip[2048];        // offs of notes from before the start, they come first
    uint32_t openAhead[2048];   // notes that were given out open, and whose off the ahead pass has not met
    uint32_t openHeld[2048];    // ... and whose off was not delivered
    FeedOffQueue offs[2048];
    int64_t numOffs;
    FeedOffChunk* spareChunks;
    FeedChunks* chunks;         // all there are
    struct { Note* notes; uint32_t num, cap; } keys[128]; // the notes of the slice that is made
    FeedLate* late;
    size_t lateHead, lateTail, lateCap;
    FeedState** states;
    int numStates, capStates;
} feed;

static double feed_sec(int* segment, int64_t tick)
{
    const TempoSegment* s = feedSong.segments;
    int i = *segment;
    while (i + 1 < feedSong.numSegments && s[i + 1].tick <= tick) i++;
    *segment = i;
    return s[i].sec + (double)(tick - s[i].tick) * s[i].secPerTick;
}

static int feed_segment_at(int64_t tick)
{
    int lo = 0, hi = feedSong.numSegments - 1;
    while (lo < hi)
    {
        const int mid = (lo + hi + 1) / 2;
        if (feedSong.segments[mid].tick <= tick) lo = mid; else hi = mid - 1;
    }
    return lo;
}

static void feed_pass_set(FeedPass* p, int64_t group)
{
    Timing_Seek(&p->at, group);
    p->segment = 0;
    p->sec = INFINITY;
    if (p->at.tick == INT64_MAX) return;
    p->segment = feed_segment_at(p->at.tick);
    p->sec = feed_sec(&p->segment, p->at.tick);
}

static inline void feed_pass_next(FeedPass* p)
{
    Timing_Next(&p->at);
    p->sec = p->at.tick == INT64_MAX ? INFINITY : feed_sec(&p->segment, p->at.tick);
}

// ---- many groups at once: there are files with hundreds of ticks in every sample ----
static inline double feed_segment_sec(const TempoSegment* s, int64_t tick) { return s->sec + (double)(tick - s->tick) * s->secPerTick; } // as in feed_sec

// the first tick that is not before sec, from a segment that is not after it on
static int64_t feed_tick_at(int segment, double sec)
{
    const TempoSegment* s = feedSong.segments + segment;
    while (segment + 1 < feedSong.numSegments && s[1].sec < sec) { s++; segment++; }
    int64_t t = s->tick + (sec > s->sec ? (int64_t)((sec - s->sec) / s->secPerTick) : 0);
    while (t > s->tick && feed_segment_sec(s, t - 1) >= sec) t--;
    while (feed_segment_sec(s, t) < sec) t++;
    return segment + 1 < feedSong.numSegments && t > s[1].tick ? s[1].tick : t;
}

// goes to the first group that is not before a tick
static void feed_pass_to(FeedPass* p, int64_t tick)
{
    if (p->at.tick >= tick) return;
    int64_t block = (p->at.idx >> TIMING_BLOCK_SHIFT) + 1;
    const int64_t next = block;
    while (block < tmBlocks && tmAnchorTick[block] < tick) block++;
    if (block > next) Timing_Seek(&p->at, (block - 1) << TIMING_BLOCK_SHIFT);
    while (p->at.tick < tick) Timing_Next(&p->at);
    p->sec = p->at.tick == INT64_MAX ? INFINITY : feed_sec(&p->segment, p->at.tick);
}

// ---- controller events ----
static int feed_events_waiting(void)
{
    uint64_t r = atomic_load_explicit(&input.evConsumed, memory_order_acquire);
    if (r < input.evStart) r = input.evStart;
    return (int)(atomic_load_explicit(&input.evWritten, memory_order_relaxed) - r);
}

// ---- the state at any tick, for seeking ----
static void feed_state_reset(FeedState* s, int system)
{
    memset(s->channels, 255, sizeof(s->channels));
    memset(s->master, 255, sizeof(s->master));
    memset(&s->drums, 255, sizeof(s->drums));
    s->master[MP_SYSTEM] = (uint16_t)system;
    for (int i = 0; i < 16; i++)
    {
        s->channels[i].bend = 8192;
        s->channels[i].param = (ParamNumber){0};
        memset(s->channels[i].keyPressure, 0, sizeof(s->channels[i].keyPressure));
    }
}

static void feed_channel_cc(FeedState* s, int ch, int cc, int value)
{
    FeedChannel* c = &s->channels[ch];
    if (cc >= 98 && cc <= 101) { param_select(&c->param, cc, value); return; }
    if (cc == 6 || cc == 38 || cc == 96 || cc == 97)
    {
        const int map = channel_drum_map(s->master[MP_SYSTEM], c->params, c->programMsb == 255 ? 0 : c->programMsb, ch);
        MidiEvent same;
        if (!param_data(&c->param, c->params, map, ch, cc, value, &same)) return;
        if (same.type == MIDI_EV_PARAM) c->params[same.cc] = same.value;
        else if (same.type == MIDI_EV_DRUM) s->drums.key[map - 1][same.cc][same.value >> 8] = (uint8_t)same.value;
        else c->cc[same.cc] = (uint8_t)same.value;
        return;
    }
    c->cc[cc] = (uint8_t)value;
    if (cc == 1 || cc == 5 || cc == 7 || cc == 10 || cc == 11) c->cc[cc + 32] = 255; // the coarse one clears the fine one
    else if (cc == 126 || cc == 127) c->params[CP_MONO] = cc == 126;
    else if (cc == 121) // the same ones as channelResetControllers
    {
        static const uint8_t gone[] = { 1, 33, 11, 43, 64, 65, 66, 67, 68, 69, 84 };
        for (size_t i = 0; i < sizeof(gone); i++) c->cc[gone[i]] = 255;
        c->param = (ParamNumber){0};
        c->pressure = 255;
        memset(c->keyPressure, 0, sizeof(c->keyPressure));
        c->bend = 8192;
    }
}

static void feed_program(FeedChannel* c, int program)
{
    c->program = (uint8_t)program;
    c->programMsb = c->cc[0];
    c->programLsb = c->cc[32];
}

// what a sysex sets
static FeedState* feedSink; // one thread
static void feed_state_event(float sec, int type, int ch, int cc, int value)
{
    (void)sec;
    if (type == MIDI_EV_SYS_RESET) feed_state_reset(feedSink, value);
    else if (type == MIDI_EV_CC) feed_channel_cc(feedSink, ch, cc, value);
    else if (type == MIDI_EV_PROGRAM) feed_program(&feedSink->channels[ch], value);
    else if (type == MIDI_EV_PARAM) feedSink->channels[ch].params[cc] = (uint16_t)value;
    else if (type == MIDI_EV_MASTER) feedSink->master[cc] = (uint16_t)value;
    else if (type == MIDI_EV_DRUM) feedSink->drums.key[ch - 1][cc][value >> 8] = (uint8_t)value;
}
static void feed_no_event(float sec, int type, int ch, int cc, int value) { (void)sec; (void)type; (void)ch; (void)cc; (void)value; }

// goes on with the state through the events in [p, end)
static void feed_scan(FeedState* s, const uint8_t* p, const uint8_t* end)
{
    while (p < end)
    {
        uint32_t st, third;
        p = ev_head(p, &st, &third);
        uint32_t* sounding = s->sounding + ((st & 15) << 7);
        FeedChannel* c = &s->channels[st & 15];
        switch (st & 0xF0)
        {
        case 0x80: do { const uint32_t key = *p++; sounding[key] -= sounding[key] > 0; } while (!(*p & 0x80)); break;
        case 0x90: do sounding[*p++]++; while (!(*p & 0x80)); break;
        case 0xB0: do feed_channel_cc(s, (int)(st & 15), *p++, (int)third); while (!(*p & 0x80)); break;
        case 0xC0: do feed_program(c, *p++); while (!(*p & 0x80)); break;
        case 0xA0: do c->keyPressure[*p++] = (uint8_t)third; while (!(*p & 0x80)); break;
        case 0xD0: do c->pressure = *p++; while (!(*p & 0x80)); break;
        case 0xE0: do c->bend = (uint16_t)(*p++ | third << 7); while (!(*p & 0x80)); break;
        default:   do p++; while (!(*p & 0x80)); break;
        }
    }
}

// fills s with the state before tick group `group`. what is passed on the way is kept in steps, so the next seek starts close by
static void feed_state_at(FeedState* s, int64_t group)
{
    int n = feed.numStates;
    while (n > 0 && feed.states[n - 1]->group > group) n--;
    if (n > 0) *s = *feed.states[n - 1];
    else
    {
        memset(s, 0, sizeof(*s));
        feed_state_reset(s, SYSTEM_ANY);
    }
    EvReader reader = {0};
    int64_t from = Timing_OffsetAt(s->group), kept = from;
    const int64_t end = Timing_OffsetAt(group);
    // sysex that set something and are in front of this group or a later one
    uint32_t sysex = 0;
    if (s->group > 0)
    {
        TimingCursor before;
        Timing_Seek(&before, s->group - 1);
        while (sysexArr[sysex].tick <= before.tick) sysex++;
    }
    int64_t sysexAt = -1; // the group the next one is in front of
    while (s->group < group)
    {
        for (; sysexAt <= s->group; sysex++)
        {
            if (sysexAt == s->group) { feedSink = s; sysex_events(sysexArr[sysex - 1].message, sysexArr[sysex - 1].size, 0.f, feed_state_event); }
            while (sysexArr[sysex].tick != INT64_MAX && !sysex_events(sysexArr[sysex].message, sysexArr[sysex].size, 0.f, feed_no_event)) sysex++;
            if (sysexArr[sysex].tick == INT64_MAX) { sysexAt = INT64_MAX; break; }
            sysexAt = Timing_FindTick(sysexArr[sysex].tick);
        }
        // up to a block start about a piece further on, or the end, or the next sysex
        int64_t to = group, block = (s->group >> TIMING_BLOCK_SHIFT) + 1;
        while (block < tmBlocks && tmAnchorOff[block] - from < FEED_PIECE) block++;
        if (block < tmBlocks && block << TIMING_BLOCK_SHIFT < to) to = block << TIMING_BLOCK_SHIFT;
        if (sysexAt < to) to = sysexAt;
        const int64_t off = to == group ? end : Timing_OffsetAt(to);
        const uint8_t* b = ev_base(&reader, from, off);
        feed_scan(s, b + from, b + off);
        s->group = to;
        from = off;
        const int64_t last = feed.numStates ? feed.states[feed.numStates - 1]->group : -1;
        if (from - kept >= FEED_CHECKPOINT && to > last)
        {
            if (feed.numStates == feed.capStates)
            {
                feed.capStates = feed.capStates * 2 + 64;
                feed.states = realloc(feed.states, (size_t)feed.capStates * sizeof(*feed.states));
                feed_need(feed.states);
            }
            FeedState* copy = malloc(sizeof(*copy));
            feed_need(copy);
            *copy = *s;
            feed.states[feed.numStates++] = copy;
            kept = from;
        }
        // a second look at a stretch that is known already starts from its last state, see above
    }
    ev_reader_free(&reader);
}

// the events that bring a synth that was just reset to the state
static void feed_chase(const FeedState* s, float sec)
{
    static const uint8_t order[] = { 1, 33, 5, 37, 7, 39, 8, 11, 43, 10, 42, 64, 65, 66, 67, 68, 69, 71, 72, 73, 74, 75, 76, 77, 78, 91, 93 }; // not 84, that was for one note
    for (int i = 0; i < MP_NUM; i++)
        if (s->master[i] != PARAM_UNSET) feed_event(sec, MIDI_EV_MASTER, 0, i, s->master[i]);
    for (int ch = 0; ch < 16; ch++)
    {
        const FeedChannel* c = &s->channels[ch];
        for (int i = 0; i < CP_NUM; i++)
            if (c->params[i] != PARAM_UNSET) feed_event(sec, MIDI_EV_PARAM, ch, i, c->params[i]);
        if (c->program != 255)
        {
            feed_event(sec, MIDI_EV_CC, ch, 0, c->programMsb == 255 ? 0 : c->programMsb);
            feed_event(sec, MIDI_EV_CC, ch, 32, c->programLsb == 255 ? 0 : c->programLsb);
            feed_event(sec, MIDI_EV_PROGRAM, ch, 0, c->program);
        }
        if (c->cc[0] != 255) feed_event(sec, MIDI_EV_CC, ch, 0, c->cc[0]);
        if (c->cc[32] != 255) feed_event(sec, MIDI_EV_CC, ch, 32, c->cc[32]);
        for (size_t i = 0; i < sizeof(order); i++)
            if (c->cc[order[i]] != 255) feed_event(sec, MIDI_EV_CC, ch, order[i], c->cc[order[i]]);
        if (c->param.kind)
        {
            feed_event(sec, MIDI_EV_CC, ch, c->param.kind == 1 ? 101 : 99, c->param.msb);
            feed_event(sec, MIDI_EV_CC, ch, c->param.kind == 1 ? 100 : 98, c->param.lsb);
        }
        if (c->bend != 8192) feed_event(sec, MIDI_EV_PITCH, ch, 0, c->bend);
        if (c->pressure != 255) feed_event(sec, MIDI_EV_PRESSURE, ch, 0, c->pressure);
        for (int key = 0; key < 128; key++)
            if (c->keyPressure[key]) feed_event(sec, MIDI_EV_KEY_PRESSURE, ch, key, c->keyPressure[key]);
    }
    for (int map = 0; map < DRUM_MAPS; map++)
        for (int key = 0; key < 128; key++)
            for (int i = 0; i < DP_NUM; i++)
                if (s->drums.key[map][key][i] != 255) feed_event(sec, MIDI_EV_DRUM, map + 1, key, i << 8 | s->drums.key[map][key][i]);
}

// ---- the ahead pass ----
static FeedOffChunk* feed_chunk_new(void)
{
    if (!feed.spareChunks)
    {
        FeedChunks* c = malloc(sizeof(*c));
        feed_need(c);
        c->next = feed.chunks;
        feed.chunks = c;
        for (int i = 0; i < FEED_CHUNKS; i++) { c->chunks[i].next = feed.spareChunks; feed.spareChunks = &c->chunks[i]; }
    }
    FeedOffChunk* c = feed.spareChunks;
    feed.spareChunks = c->next;
    c->next = NULL;
    return c;
}

static inline void feed_off_push(FeedOffQueue* q, float sec, uint32_t count)
{
    if (q->last)
    {
        FeedOff* last = &q->last->off[q->tail - 1];
        if (last->sec == sec) { last->count += count; return; }
    }
    if (!q->last || q->tail == 63)
    {
        FeedOffChunk* c = feed_chunk_new();
        if (q->last) q->last->next = c; else { q->first = c; q->head = 0; }
        q->last = c;
        q->tail = 0;
    }
    q->last->off[q->tail++] = (FeedOff){ sec, count };
    feed.numOffs++;
}

// the first one is used up
static inline void feed_off_pop(FeedOffQueue* q)
{
    feed.numOffs--;
    FeedOffChunk* c = q->first;
    if (++q->head < (c == q->last ? q->tail : 63)) return;
    q->first = c->next;
    q->head = 0;
    if (!q->first) q->last = NULL;
    c->next = feed.spareChunks;
    feed.spareChunks = c;
}

static void feed_offs_clear(void)
{
    memset(feed.offs, 0, sizeof(feed.offs));
    feed.numOffs = 0;
    feed.spareChunks = NULL;
    for (FeedChunks* c = feed.chunks; c; c = c->next)
        for (int i = 0; i < FEED_CHUNKS; i++) { c->chunks[i].next = feed.spareChunks; feed.spareChunks = &c->chunks[i]; }
}

static void feed_late_push(float sec, uint32_t ck)
{
    if (feed.lateTail == feed.lateCap)
    {
        if (feed.lateHead > feed.lateCap / 2)
        {
            memmove(feed.late, feed.late + feed.lateHead, (feed.lateTail - feed.lateHead) * sizeof(*feed.late));
            feed.lateTail -= feed.lateHead;
            feed.lateHead = 0;
        }
        else
        {
            feed.lateCap = feed.lateCap * 2 + 1024;
            feed.late = realloc(feed.late, feed.lateCap * sizeof(*feed.late));
            feed_need(feed.late);
        }
    }
    feed.late[feed.lateTail++] = (FeedLate){ sec, (uint16_t)ck };
}

// the end of the groups whose offs all get the same time as the one the pass is at, 0 when these are only a few
static int64_t feed_same_time(const FeedPass* a)
{
    const float sec = (float)a->sec;
    const int64_t block = (a->at.idx >> TIMING_BLOCK_SHIFT) + 1;
    int segment = a->segment;
    if (block >= tmBlocks || (float)feed_sec(&segment, tmAnchorTick[block]) != sec) return 0;
    double other = ((double)sec + (double)nextafterf(sec, INFINITY)) * 0.5; // from here on it is rounded up
    if ((float)other == sec) other = nextafter(other, INFINITY);
    const int64_t to = feed_tick_at(segment, other);
    return sysexArr[feed.sysex].tick < to ? 0 : to;
}

// the events of many groups that have the same time
static void feed_ahead_many(FeedPass* a, int64_t to)
{
    static uint32_t ons[2048], got[2048]; // what sounds and its ons, and the offs. what still sounds is the difference: so there is one number to change for an event
    const float sec = (float)a->sec;
    const int64_t from = a->at.off;
    // a block of groups at a time and no more than FEED_STEP: the reader keeps what it reads in memory
    int64_t block = (a->at.idx >> TIMING_BLOCK_SHIFT) + 1;
    while (block + 1 < tmBlocks && tmAnchorTick[block] < to && tmAnchorOff[block] - from < FEED_STEP) block++;
    feed_pass_to(a, block < tmBlocks && tmAnchorTick[block] < to ? tmAnchorTick[block] : to);
    const uint8_t* b = ev_base(&a->reader, from, a->at.off);
    const uint8_t *p = b + from, *end = b + a->at.off;
    uint32_t skips = 0;
    for (uint32_t ck = 0; ck < 2048; ck++) { ons[ck] = feed.sounding[ck]; skips |= feed.skip[ck]; }
    while (p < end)
    {
        const uint32_t s = *p++, ch = (s & 15) << 7;
        uint32_t *const on = ons + ch, *const off = got + ch;
        if (s < 0x90)
            do {
                const uint32_t key = *p++, n = off[key];
                if (__builtin_expect(skips != 0, 0) && feed.skip[ch | key]) { feed.skip[ch | key]--; continue; }
                if (__builtin_expect(n == on[key], 0)) continue;
                off[key] = n + 1;
            } while (!(*p & 0x80));
        else if (s < 0xA0 || s >= 0xF0)
        {
            p += s < 0xA0;
            do on[*p++]++; while (!(*p & 0x80));
        }
        else
        {
            const int third = *p++, c = (int)(s & 15);
            switch (s & 0xF0)
            {
            case 0xB0: do feed_event(sec, MIDI_EV_CC, c, *p++, third); while (!(*p & 0x80)); break;
            case 0xC0: do feed_event(sec, MIDI_EV_PROGRAM, c, 0, *p++); while (!(*p & 0x80)); break;
            case 0xA0: do feed_event(sec, MIDI_EV_KEY_PRESSURE, c, *p++, third); while (!(*p & 0x80)); break;
            case 0xD0: do feed_event(sec, MIDI_EV_PRESSURE, c, 0, *p++); while (!(*p & 0x80)); break;
            default:   do feed_event(sec, MIDI_EV_PITCH, c, 0, *p++ | third << 7); while (!(*p & 0x80)); break;
            }
        }
    }
    for (uint32_t ck = 0; ck < 2048; ck++)
    {
        uint32_t n = got[ck];
        feed.sounding[ck] = ons[ck] - n;
        if (!n) continue;
        got[ck] = 0;
        for (; n && feed.openAhead[ck]; n--) { feed.openAhead[ck]--; feed_late_push(sec, ck); }
        if (n) feed_off_push(&feed.offs[ck], sec, n);
    }
}

static void feed_ahead(double until)
{
    static int many; // there was much at the same time lately
    FeedPass* a = &feed.ahead;
    const int64_t begin = a->at.off;
    while (a->sec < until && a->at.off - begin < FEED_STEP)
    {
        const float sec = (float)a->sec; // good enough for the ends of notes, those are in ms
        for (; sysexArr[feed.sysex].tick <= a->at.tick; feed.sysex++)
            sysex_events(sysexArr[feed.sysex].message, sysexArr[feed.sysex].size, (float)feed_sec(&feed.sysexSegment, sysexArr[feed.sysex].tick), feed_event);
        if (many || !(a->at.idx & (TIMING_BLOCK - 1)))
        {
            const int64_t to = feed_same_time(a);
            many = to != 0;
            if (many) { feed_ahead_many(a, to); continue; }
        }
        const int64_t from = a->at.off;
        feed_pass_next(a);
        const uint8_t* b = ev_base(&a->reader, from, a->at.off);
        const uint8_t *p = b + from, *end = b + a->at.off;
        while (p < end)
        {
            uint32_t st, third;
            p = ev_head(p, &st, &third);
            const int ch = st & 15;
            const uint32_t base = (uint32_t)ch << 7;
            switch (st & 0xF0)
            {
            case 0x80:
                do {
                    const uint32_t ck = base | *p++;
                    if (feed.skip[ck]) feed.skip[ck]--;
                    else if (feed.sounding[ck])
                    {
                        feed.sounding[ck]--;
                        if (feed.openAhead[ck]) { feed.openAhead[ck]--; feed_late_push(sec, ck); }
                        else feed_off_push(&feed.offs[ck], sec, 1);
                    }
                } while (!(*p & 0x80));
                break;
            case 0x90: do feed.sounding[base | *p++]++; while (!(*p & 0x80)); break;
            case 0xB0: do feed_event(sec, MIDI_EV_CC, ch, *p++, (int)third); while (!(*p & 0x80)); break;
            case 0xC0: do feed_event(sec, MIDI_EV_PROGRAM, ch, 0, *p++); while (!(*p & 0x80)); break;
            case 0xA0: do feed_event(sec, MIDI_EV_KEY_PRESSURE, ch, *p++, (int)third); while (!(*p & 0x80)); break;
            case 0xD0: do feed_event(sec, MIDI_EV_PRESSURE, ch, 0, *p++); while (!(*p & 0x80)); break;
            case 0xE0: do feed_event(sec, MIDI_EV_PITCH, ch, 0, (int)(*p++ | third << 7)); while (!(*p & 0x80)); break;
            default:   do p++; while (!(*p & 0x80)); break;
            }
        }
    }
    atomic_store_explicit(&input.known, a->sec, memory_order_release);
}

// ---- the note pass ----
// the synth plays all notes of a key within KMIN samples as one: at the time of the first, as loud as all of them together, for as long as the longest. so
// when there are more than the setting `limit` allows the quieter ones are not passed on, others get their loudness and the loudest one their length.
// the drum channel counts apart: with many fonts it is silent, and must not take the room of what is heard
#ifndef FEED_DENSE
#define FEED_DENSE (512 << 10)      // bytes of events in a block from which on that is done, with fewer the feeder has the time to pass on all
#endif
static struct
{
    uint32_t first, loudest;    // numbers of notes in feed.keys
    uint16_t channels;          // that have notes left out whose offs are still in the queue
    uint16_t num;
    uint8_t velocity;           // notes that were passed on, the loudest one's
    float lost, end;            // loudness (power) of the ones left out, and when the last of them ends
} feedKeys[256];                // drum channel << 7 | key
#define FEED_KEY(ck) (((ck) >> 7 == 9) << 7 | ((ck) & 127))
static uint32_t feedOwed[2048]; // notes left out whose off is still in the queue
static float feedPower[128];    // of a velocity

// takes the offs of the notes that were left out from the queue
__attribute__((noinline)) static void feed_owed(uint32_t ck)
{
    FeedOffQueue* q = &feed.offs[ck];
    uint32_t left = feedOwed[ck];
    float end = 0.f;
    feedOwed[ck] = 0;
    while (left && q->first)
    {
        FeedOff* off = &q->first->off[q->head];
        const uint32_t some = off->count < left ? off->count : left;
        end = off->sec;
        left -= some;
        if (!(off->count -= some)) feed_off_pop(q);
    }
    feed.skip[ck] += left; // the ahead pass has not met them yet
    if (end > feedKeys[FEED_KEY(ck)].end) feedKeys[FEED_KEY(ck)].end = end;
}

// makes a note louder by at most `power`, returns what is left of that
static float feed_louder(Note* n, float power)
{
    const float one = feedPower[noteVelocity(n)];
    const int before = noteCount(n);
    const float count = (float)before + power / one;
    n->meta = (n->meta & ~(127u * NOTE_ONE)) | note_count_code(count < NOTE_COUNT_EXACT ? floorf(count) : count) * NOTE_ONE;
    return power - (float)(noteCount(n) - before) * one;
}

// gives the notes that were passed on what was left out
__attribute__((noinline)) static void feed_give(uint32_t k, double pos)
{
    const uint32_t key = k & 127;
    for (uint32_t ch = feedKeys[k].channels; ch; ch &= ch - 1)
        if (feedOwed[(uint32_t)__builtin_ctz(ch) << 7 | key]) feed_owed((uint32_t)__builtin_ctz(ch) << 7 | key);
    // from the loudest one down each gets as many times its own as fits, and the quietest one what is left
    Note* notes = feed.keys[key].notes;
    float left = feedKeys[k].lost;
    for (int above = 128; left > 0.f;)
    {
        Note *next = NULL, *lower = NULL;
        for (uint32_t i = feedKeys[k].first; i < feed.keys[key].num; i++)
        {
            Note* n = &notes[i];
            const int v = noteVelocity(n);
            if (v >= above || FEED_KEY((uint32_t)noteChannel(n) << 7) != (k & 128)) continue;
            if (!next || v > noteVelocity(next)) { lower = next; next = n; }
            else if (v < noteVelocity(next)) lower = n;
        }
        if (!next) break;
        above = noteVelocity(next);
        left = feed_louder(next, lower ? left : left + 0.5f * feedPower[above]);
    }
    Note* n = &notes[feedKeys[k].loudest];
    uint32_t ms = n->meta & NOTE_DURATION_MAX;
    if (ms != NOTE_DURATION_MAX)
    {
        const float d = (float)(feedKeys[k].end - (pos + n->at)) * 1000.f + 0.5f;
        if (d > (float)ms) ms = d >= (float)(NOTE_DURATION_MAX - 1) ? NOTE_DURATION_MAX - 1 : (uint32_t)d;
    }
    n->meta = (n->meta & ~NOTE_DURATION_MAX) | ms;
    feedKeys[k].channels = 0;
    feedKeys[k].lost = 0.f;
    feedKeys[k].end = 0.f;
}

static inline double feed_slice_pos(int64_t index) { return feed.startSec + (double)(index * BLOCK) / RATE; }

static uint32_t feedNewest[2048];     // the last note of a channel and key in the slice, its number + 1
typedef struct { double sec; float at, end; uint32_t ms; } FeedWhen; // a moment. end, ms: the off that was seen last, and how long it is until then

// a note for the slice. what: see NOTE_META. returns whether it is one of its own, and not one more of the last one
static inline __attribute__((always_inline)) int feed_note(uint32_t ck, uint32_t what, FeedWhen* w)
{
    const uint32_t key = ck & 127;
    FeedOffQueue* q = &feed.offs[ck];
    uint32_t ms = NOTE_DURATION_MAX;
    if (q->first)
    {
        FeedOff* off = &q->first->off[q->head];
        if (off->sec != w->end)
        {
            w->end = off->sec;
            const float d = (float)(w->end - w->sec) * 1000.f + 0.5f;
            w->ms = d < 1.f ? 1 : d >= (float)(NOTE_DURATION_MAX - 1) ? NOTE_DURATION_MAX - 1 : (uint32_t)d;
        }
        ms = w->ms;
        if (!--off->count) feed_off_pop(q);
        Note* same = feedNewest[ck] ? &feed.keys[key].notes[feedNewest[ck] - 1] : NULL;
        if (same && same->at == w->at && ((same->meta ^ what) & NOTE_ALIKE) == 0 && same->meta < (NOTE_COUNT_EXACT - 1) * NOTE_ONE && (same->meta & NOTE_DURATION_MAX) != NOTE_DURATION_MAX)
        {
            const uint32_t longer = ms > (same->meta & NOTE_DURATION_MAX) ? ms - (same->meta & NOTE_DURATION_MAX) : 0;
            same->meta += NOTE_ONE + longer;
            return 0;
        }
    }
    else
    {
        feed.openAhead[ck]++;
        feed.openHeld[ck]++;
    }
    if (feed.keys[key].num == feed.keys[key].cap)
    {
        feed.keys[key].cap = feed.keys[key].cap * 2 + 256;
        feed.keys[key].notes = realloc(feed.keys[key].notes, feed.keys[key].cap * sizeof(Note));
        feed_need(feed.keys[key].notes);
    }
    feed.keys[key].notes[feed.keys[key].num++] = (Note){ w->at, what | ms };
    feedNewest[ck] = feed.keys[key].num;
    return 1;
}

// the notes of a slice, from the groups of `from` on up to the ones of n
static __attribute__((noinline)) void feed_notes_all(FeedPass from, const FeedPass* n, const uint8_t* b, double pos)
{
    while (from.at.idx < n->at.idx)
    {
        FeedWhen w = { from.sec, (float)(from.sec - pos), -1.f, 0 };
        const uint8_t* p = b + from.at.off;
        feed_pass_next(&from);
        const uint8_t* end = b + from.at.off;
        while (p < end)
        {
            uint32_t st, third;
            p = ev_head(p, &st, &third);
            if ((st & 0xF0) != 0x90)
            {
                do p++; while (!(*p & 0x80));
                continue;
            }
            const uint32_t base = (st & 15) << 7, what = NOTE_META(synthFullVelocity ? 127 : third, st & 15);
            do feed_note(base | *p++, what, &w); while (!(*p & 0x80));
        }
    }
}

static inline int feed_group(double sec, double pos) // which KMIN samples
{
    const float at = (float)(sec - pos);
    return at > 0.f ? (int)((double)at * RATE) / KMIN : 0;
}

// the same with no more than `most` notes of a key in KMIN samples. the time of a note is only looked up when it stays
static __attribute__((noinline)) void feed_notes_limited(FeedPass from, const FeedPass* n, const uint8_t* b, double pos, uint32_t most)
{
    static int8_t full[256]; // the velocity up to which notes are left out, -1: there is room
    memset(full, -1, sizeof(full));
    for (int k = 0; k < 256; k++) feedKeys[k].first = feedKeys[k].num = feedKeys[k].velocity = 0;
    while (from.at.idx < n->at.idx)
    {
        // up to where the next KMIN samples begin
        const int group = feed_group(from.sec, pos);
        int64_t to = feed_tick_at(from.segment, pos + (double)((group + 1) * KMIN) / RATE);
        int segment = from.segment;
        if (to <= from.at.tick) to = from.at.tick + 1;
        while (to > from.at.tick + 1 && (segment = from.segment, feed_group(feed_sec(&segment, to - 1), pos)) != group) to--;
        while (to < n->at.tick && (segment = from.segment, feed_group(feed_sec(&segment, to), pos)) == group) to++;
        FeedPass at = from; // the group of the last note that stayed, or one before it
        TimingCursor after = at.at; // the one behind that
        Timing_Next(&after);
        FeedWhen w = { from.sec, (float)(from.sec - pos), -1.f, 0 };
        feed_pass_to(&from, to < n->at.tick ? to : n->at.tick);
        const uint8_t *p = b + at.at.off, *end = b + from.at.off;
        while (p < end)
        {
            const uint32_t s = *p++;
            if (s < 0x90 || (s >= 0xA0 && s < 0xF0))
            {
                do p++; while (!(*p & 0x80));
                continue;
            }
            const uint32_t written = s < 0xA0 ? *p++ : 127, velocity = synthFullVelocity ? 127 : written, ch = s & 15, base = ch << 7, drums = (uint32_t)(ch == 9) << 7;
            const float power = feedPower[velocity];
            do {
                const uint32_t key = *p++, ck = base | key, k = drums | key;
                if ((int)velocity <= full[k] && feed.offs[ck].first)
                {
                    feedOwed[ck]++;
                    feedKeys[k].channels |= (uint16_t)(1u << ch);
                    feedKeys[k].lost += power;
                    continue;
                }
                if (feedOwed[ck]) feed_owed(ck);
                const int64_t off = p - 1 - b;
                if (after.off <= off)
                {
                    int64_t block = (after.idx >> TIMING_BLOCK_SHIFT) + 1;
                    const int64_t next = block;
                    while (block < tmBlocks && tmAnchorOff[block] <= off) block++;
                    if (block > next) Timing_Seek(&after, (block - 1) << TIMING_BLOCK_SHIFT);
                    do { at.at = after; Timing_Next(&after); } while (after.off <= off);
                    w.sec = feed_sec(&at.segment, at.at.tick);
                    w.at = (float)(w.sec - pos);
                    w.end = -1.f;
                }
                if (!feed_note(ck, NOTE_META(velocity, ch), &w)) continue;
                if (velocity > feedKeys[k].velocity) { feedKeys[k].velocity = (uint8_t)velocity; feedKeys[k].loudest = feed.keys[key].num - 1; }
                if (++feedKeys[k].num >= most) full[k] = (int8_t)feedKeys[k].velocity;
            } while (!(*p & 0x80));
        }
        for (int k = 0; k < 256; k++)
        {
            if (feedKeys[k].channels) feed_give((uint32_t)k, pos);
            feedKeys[k].first = feed.keys[k & 127].num;
            feedKeys[k].num = feedKeys[k].velocity = 0;
        }
        memset(full, -1, sizeof(full));
    }
}

static FeedSlice* feed_make_slice(void)
{
    const double pos = feed_slice_pos(feed.sliceIndex++);
    const double limit = pos + FEED_LIMIT;
    FeedPass* n = &feed.notes;
    FeedPass from = *n;
    if (n->sec < limit) feed_pass_to(n, feed_tick_at(n->segment, limit));
    const uint8_t* b = ev_base(&n->reader, from.at.off, n->at.off);

    memset(feedNewest, 0, sizeof(feedNewest));
    for (int key = 0; key < 128; key++) feed.keys[key].num = 0;
    const int most = limitnotes * KMIN;
    if (most > 0 && n->at.off - from.at.off >= FEED_DENSE) feed_notes_limited(from, n, b, pos, (uint32_t)most); else feed_notes_all(from, n, b, pos);

    uint32_t total = 0, first[129];
    for (int key = 0; key < 128; key++) { first[key] = total; total += feed.keys[key].num; }
    first[128] = total;
    FeedSlice* s = feed_slice_new(total);
    memcpy(s->first, first, sizeof(first));
    for (int key = 0; key < 128; key++)
        if (feed.keys[key].num) memcpy(s->notes + first[key], feed.keys[key].notes, feed.keys[key].num * sizeof(Note));
    s->gen = feed.gen;
    s->pos = pos;
    s->evStart = input.evStart;

    // open notes that end in here
    memset(s->lateFirst, 0, sizeof(s->lateFirst));
    if (feed.lateHead < feed.lateTail && feed.late[feed.lateHead].sec < limit)
    {
        static float at[2048];
        uint64_t used[32] = {0};
        int num = 0;
        for (; feed.lateHead < feed.lateTail && feed.late[feed.lateHead].sec < limit; feed.lateHead++)
        {
            const uint32_t ck = feed.late[feed.lateHead].ck;
            feed.openHeld[ck]--;
            if (used[ck >> 6] >> (ck & 63) & 1) continue;
            used[ck >> 6] |= 1ull << (ck & 63);
            at[ck] = feed.late[feed.lateHead].sec;
            num++;
        }
        s->late = malloc((size_t)num * sizeof(*s->late));
        feed_need(s->late);
        uint32_t k = 0;
        for (uint32_t key = 0; key < 128; key++)
        {
            s->lateFirst[key] = k;
            for (uint32_t ch = 0; ch < 16; ch++)
            {
                const uint32_t ck = ch << 7 | key;
                if (used[ck >> 6] >> (ck & 63) & 1) s->late[k++] = (LateOff){ at[ck], (uint16_t)key, (uint16_t)ch, feed.openHeld[ck] };
            }
        }
        s->lateFirst[128] = k;
    }
    return s;
}

// ---- the thread ----
// what only a midi that plays needs. with the lock held
static void feed_free(void)
{
    memset(feed.offs, 0, sizeof(feed.offs));
    feed.numOffs = 0;
    feed.spareChunks = NULL;
    for (FeedChunks *c = feed.chunks, *next; c; c = next) { next = c->next; free(c); }
    feed.chunks = NULL;
    for (int key = 0; key < 128; key++) { free(feed.keys[key].notes); feed.keys[key].notes = NULL; feed.keys[key].cap = 0; }
    for (FeedSlice *s = input.spare, *next; s; s = next) { next = s->next; free(s->notes); free(s); }
    input.spare = NULL;
    input.numSpare = 0;
#ifdef __GLIBC__
    malloc_trim(0); // it keeps what is freed otherwise
#endif
}

static void feed_begin(int64_t tick)
{
    static FeedState state;
    const int64_t group = Timing_FindTick(tick);
    feed_state_at(&state, group);
    int segment = feed_segment_at(tick);
    feed.startSec = feed_sec(&segment, tick);
    feed.sliceIndex = 0;
    memcpy(feed.skip, state.sounding, sizeof(feed.skip));
    memset(feed.sounding, 0, sizeof(feed.sounding));
    memset(feed.openAhead, 0, sizeof(feed.openAhead));
    memset(feed.openHeld, 0, sizeof(feed.openHeld));
    for (int i = 0; i < 128; i++) feedPower[i] = powf((float)i / 127.f, 4.f); // see velocityCurve
    feed_offs_clear();
    feed.lateHead = feed.lateTail = 0;
    feed_pass_set(&feed.ahead, group);
    feed_pass_set(&feed.notes, group);
#ifdef ZSTD_EVENTS
    feed.ahead.reader.winBlocks = feed.notes.reader.winBlocks = 4;
#endif
    input.evStart = atomic_load(&input.evWritten);
    feed.sysexSegment = 0;
    feed.sysex = 0;
    while (sysexArr[feed.sysex].tick < tick && Timing_FindTick(sysexArr[feed.sysex].tick) < group) feed.sysex++;
    if (group > 0) feed_chase(&state, (float)feed.startSec);
}

static int feed_thread(void* arg)
{
    (void)arg;
    SDL_LockMutex(input.lock);
    while (!feed.quit)
    {
        if (feed.request != feed.gen)
        {
            for (FeedSlice *s = feed.head, *next; s; s = next) { next = s->next; feed_slice_free(s); }
            feed.head = feed.tail = NULL;
            feed.numSlices = 0;
            feed.numNotes = 0;
            feed.gen = feed.request;
            const int64_t tick = feed.wantTick;
            feed.running = tick >= 0;
            if (!feed.running)
            {
                ev_reader_free(&feed.ahead.reader);
                ev_reader_free(&feed.notes.reader);
                feed_free();
                SDL_CondSignal(feed.idled);
                continue;
            }
            SDL_UnlockMutex(input.lock);
            feed_begin(tick);
            SDL_LockMutex(input.lock);
            continue;
        }
        if (!feed.running)
        {
            SDL_CondWait(feed.wake, input.lock);
            continue;
        }
        const int room = feed.numSlices == 0 || (feed.numSlices < FEED_SLICES && feed.numNotes < FEED_NOTES);
        const double limit = feed_slice_pos(feed.sliceIndex) + FEED_LIMIT;
        if (!room)
        {
            SDL_CondWait(feed.wake, input.lock);
            continue;
        }
        const int low = feed.numSlices < FEED_SLICES / 2;
        SDL_UnlockMutex(input.lock);
        // the ahead pass first, notes without a known end are the exception. only when there is no room for what it finds the slice has to do without
        const int more = feed.ahead.sec < limit + FEED_AHEAD && feed.numOffs < FEED_OFFS && feed_events_waiting() < (int)(FEED_EVENTS / 2)
                      && !(low && feed.numOffs >= FEED_OFFS_LOW && feed.ahead.sec >= limit + FEED_AHEAD_LOW);
        FeedSlice* made = NULL;
        if (feed.ahead.sec < limit) feed_ahead(limit);
        else if (more) feed_ahead(limit + FEED_AHEAD);
        else made = feed_make_slice();
        SDL_LockMutex(input.lock);
        if (!made) continue;
        if (feed.request != feed.gen) { feed_slice_free(made); continue; }
        if (feed.tail) feed.tail->next = made; else feed.head = made;
        feed.tail = made;
        feed.numSlices++;
        feed.numNotes += made->numNotes;
        while (input.numSpare > 4) // the biggest ones would stay forever
        {
            FeedSlice* s = input.spare;
            input.spare = s->next;
            input.numSpare--;
            free(s->notes);
            free(s);
        }
    }
    SDL_UnlockMutex(input.lock);
    return 0;
}

static int feedStart(void)
{
    feed.wake = SDL_CreateCond();
    feed.idled = SDL_CreateCond();
    feed.wantTick = -1;
    if (input_start() && feed.wake && feed.idled) feed.thread = SDL_CreateThread(feed_thread, "feed", NULL);
    return feed.thread != NULL;
}

// starts over at a tick, the slices of before are not given out any more. returns what to ask feedTake for
static unsigned feedRequest(int64_t tick)
{
    SDL_LockMutex(input.lock);
    feed.wantTick = tick;
    const unsigned gen = ++feed.request;
    SDL_CondSignal(feed.wake);
    SDL_UnlockMutex(input.lock);
    return gen;
}

// after this the feeder does not touch the midi any more
static void feedStop(void)
{
    SDL_LockMutex(input.lock);
    feed.wantTick = -1;
    feed.request++;
    SDL_CondSignal(feed.wake);
    while (feed.gen != feed.request) SDL_CondWait(feed.idled, input.lock);
    SDL_UnlockMutex(input.lock);
}

// the slice of the next block, NULL when it is not ready. `done` is given back
static FeedSlice* feedTake(unsigned gen, FeedSlice* done)
{
    SDL_LockMutex(input.lock);
    feed_slice_free(done);
    FeedSlice* s = feed.head;
    if (s && s->gen == gen)
    {
        feed.head = s->next;
        if (!feed.head) feed.tail = NULL;
        feed.numSlices--;
        feed.numNotes -= s->numNotes;
        s->next = NULL;
    }
    else s = NULL;
    SDL_CondSignal(feed.wake);
    SDL_UnlockMutex(input.lock);
    return s;
}

static void feedGive(FeedSlice* s)
{
    SDL_LockMutex(input.lock);
    feed_slice_free(s);
    SDL_UnlockMutex(input.lock);
}

// a midi is about to be played: its tempo map. only while the feeder is stopped
static void feedOpenMidi(void)
{
    for (int i = 0; i < feed.numStates; i++) free(feed.states[i]);
    feed.numStates = 0;
    TempoSegment* s = realloc(feedSong.segments, ((size_t)tempoCount + 2) * sizeof(*s));
    feed_need(s);
    int n = 0;
    s[n++] = (TempoSegment){ 0, 0.0, 0.5 / ppq };
    for (uint32_t i = 0; i < tempoCount && tempoArr[i].tick != INT64_MAX; i++)
    {
        const TempoSegment* last = &s[n - 1];
        const TempoSegment next = { tempoArr[i].tick, last->sec + (double)(tempoArr[i].tick - last->tick) * last->secPerTick,
                                    (tempoArr[i].microsec > 0 ? tempoArr[i].microsec : 1) * 1e-6 / ppq };
        if (next.tick == last->tick) s[n - 1] = next;
        else if (next.secPerTick != last->secPerTick) s[n++] = next; // some files have millions that change nothing
    }
    TempoSegment* fit = realloc(s, (size_t)n * sizeof(*s));
    if (fit) s = fit;
    feedSong.segments = s;
    feedSong.numSegments = n;
}

static double feedTickAt(double sec)
{
    int lo = 0, hi = feedSong.numSegments - 1;
    while (lo < hi)
    {
        const int mid = (lo + hi + 1) / 2;
        if (feedSong.segments[mid].sec <= sec) lo = mid; else hi = mid - 1;
    }
    const TempoSegment* s = &feedSong.segments[lo];
    return (double)s->tick + (sec - s->sec) / s->secPerTick;
}

#endif
