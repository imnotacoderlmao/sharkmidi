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

#define FEED_AHEAD 9.5              // seconds. stamps look 9 ahead (STAMP_LOOKAHEAD)
#define FEED_SLICES 96              // slices made in advance, about a second: a pile of notes that takes long to sort is ready before it is due
#define FEED_NOTES (12 << 20)       // ... but not more notes than this (8 bytes each)
#define FEED_OFFS (16 << 20)        // entries in the off queues at which the ahead pass waits (8 bytes each)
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

static inline void feed_off_push(FeedOffQueue* q, float sec)
{
    if (q->last)
    {
        FeedOff* last = &q->last->off[q->tail - 1];
        if (last->sec == sec) { last->count++; return; }
    }
    if (!q->last || q->tail == 63)
    {
        FeedOffChunk* c = feed_chunk_new();
        if (q->last) q->last->next = c; else { q->first = c; q->head = 0; }
        q->last = c;
        q->tail = 0;
    }
    q->last->off[q->tail++] = (FeedOff){ sec, 1 };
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

static void feed_ahead(double until)
{
    FeedPass* a = &feed.ahead;
    const int64_t begin = a->at.off;
    while (a->sec < until && a->at.off - begin < FEED_STEP)
    {
        const float sec = (float)a->sec; // good enough for the ends of notes, those are in ms
        for (; sysexArr[feed.sysex].tick <= a->at.tick; feed.sysex++)
            sysex_events(sysexArr[feed.sysex].message, sysexArr[feed.sysex].size, (float)feed_sec(&feed.sysexSegment, sysexArr[feed.sysex].tick), feed_event);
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
                        else feed_off_push(&feed.offs[ck], sec);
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
static inline double feed_slice_pos(int64_t index) { return feed.startSec + (double)(index * BLOCK) / RATE; }

static FeedSlice* feed_make_slice(void)
{
    const double pos = feed_slice_pos(feed.sliceIndex++);
    const double limit = pos + FEED_LIMIT;
    FeedPass* n = &feed.notes;
    FeedPass from = *n;
    while (n->sec < limit) feed_pass_next(n);
    const uint8_t* b = ev_base(&n->reader, from.at.off, n->at.off);

    static uint32_t newest[2048]; // the last note of a channel and key in here, its number + 1
    memset(newest, 0, sizeof(newest));
    for (int key = 0; key < 128; key++) feed.keys[key].num = 0;
    float lastEnd = -1.f;
    uint32_t lastMs = 0;
    while (from.at.idx < n->at.idx)
    {
        const double sec = from.sec;
        const float at = (float)(sec - pos);
        const uint8_t* p = b + from.at.off;
        feed_pass_next(&from);
        const uint8_t* end = b + from.at.off;
        lastEnd = -1.f;
        while (p < end)
        {
            uint32_t st, third;
            p = ev_head(p, &st, &third);
            if ((st & 0xF0) != 0x90)
            {
                do p++; while (!(*p & 0x80));
                continue;
            }
            const uint32_t base = (st & 15) << 7, meta = third << 17 | (st & 15) << 24;
            do {
                const uint32_t key = *p++, ck = base | key;
                FeedOffQueue* q = &feed.offs[ck];
                uint32_t ms = NOTE_DURATION_MAX;
                if (q->first)
                {
                    FeedOff* off = &q->first->off[q->head];
                    if (off->sec != lastEnd)
                    {
                        lastEnd = off->sec;
                        const float d = (float)(lastEnd - sec) * 1000.f + 0.5f;
                        lastMs = d < 1.f ? 1 : d >= (float)(NOTE_DURATION_MAX - 1) ? NOTE_DURATION_MAX - 1 : (uint32_t)d;
                    }
                    ms = lastMs;
                    if (!--off->count) feed_off_pop(q);
                    Note* same = newest[ck] ? &feed.keys[key].notes[newest[ck] - 1] : NULL;
                    if (same && same->at == at && ((same->meta ^ meta) & 0x0FFE0000u) == 0 && same->meta < 15u << 28 && (same->meta & NOTE_DURATION_MAX) != NOTE_DURATION_MAX)
                    {
                        const uint32_t longer = ms > (same->meta & NOTE_DURATION_MAX) ? ms - (same->meta & NOTE_DURATION_MAX) : 0;
                        same->meta += (1u << 28) + longer;
                        continue;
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
                feed.keys[key].notes[feed.keys[key].num++] = (Note){ at, meta | ms };
                newest[ck] = feed.keys[key].num;
            } while (!(*p & 0x80));
        }
    }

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
        SDL_UnlockMutex(input.lock);
        // the ahead pass first, notes without a known end are the exception. only when there is no room for what it finds the slice has to do without
        const int more = feed.ahead.sec < limit + FEED_AHEAD && feed.numOffs < FEED_OFFS && feed_events_waiting() < (int)(FEED_EVENTS / 2);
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
        if (next.tick == last->tick) s[n - 1] = next; else s[n++] = next;
    }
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
