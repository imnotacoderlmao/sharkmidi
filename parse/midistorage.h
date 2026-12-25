#ifndef midistorage_hdr
#define midistorage_hdr
#include <stdint.h>
#include <stddef.h>
// eventArr is a byte stream, and every offset (the tick groups, the track index) is a position in it, in bytes.
// the events of one track at one tick (a group) are stored as runs of events that share a status and a third
// byte, which in black midi is nearly all of them:
//     status      the only byte with bit 7 set, so a run ends where the next one starts (one more is after the end of the stream)
//                 0x90 - 0xEF   as the event is stored, the third byte comes next (0 for the events that only have one data byte)
//                 0x80 - 0x8F   note offs, the third byte is always 64 and not there (a note on with velocity 0 is one of these)
//                 0xF0 - 0xFF   note ons of that channel with velocity 127, it is not there either
//     notes       one byte per event, 0x00 - 0x7F
// a run never crosses a group, so any group, and so any tick, starts a fresh run
typedef struct
{
    int64_t tick;
    int64_t event_offset; // in bytes
} TickGroup;

// the notes before a tick group are not stored per group, only before
// every NOTE_ANCHOR_STRIDE-th one. Notes_Before counts the rest from eventArr, at most STRIDE - 1 groups of it
#define NOTE_ANCHOR_SHIFT 8
#define NOTE_ANCHOR_STRIDE (1 << NOTE_ANCHOR_SHIFT)

// ---- pairs of small numbers ---------------------------------------------------------------------------------
// the tables that have an entry per group are bigger than the events in some files, so an entry is a pair of numbers in as few bytes as it
// takes: a byte with 4 bits of each, 15 means that the rest (what is over 15) follows as a LEB128 varint (7 bits per byte, bit 7 set
// when more follow), the one of the high half first
#define PAIR_MAX 21 // bytes of the longest pair
static inline const uint8_t* varint_get(const uint8_t* p, uint64_t* out)
{
    uint64_t v = *p++;
    if (__builtin_expect(v >= 0x80, 0))
    {
        v &= 0x7F;
        int shift = 7;
        uint8_t b;
        do { b = *p++; v |= (uint64_t)(b & 0x7F) << shift; shift += 7; } while (b & 0x80);
    }
    *out = v;
    return p;
}

static inline uint8_t* varint_put(uint8_t* p, uint64_t v)
{
    while (v >= 0x80) { *p++ = (uint8_t)(v | 0x80); v >>= 7; }
    *p++ = (uint8_t)v;
    return p;
}

static inline const uint8_t* pair_get(const uint8_t* p, uint64_t* high, uint64_t* low)
{
    uint64_t h = *p >> 4, l = *p & 15, v;
    p++;
    if (h == 15) { p = varint_get(p, &v); h += v; }
    if (l == 15) { p = varint_get(p, &v); l += v; }
    *high = h;
    *low = l;
    return p;
}

static inline uint8_t* pair_put(uint8_t* p, uint64_t high, uint64_t low)
{
    *p++ = (uint8_t)((high < 15 ? high : 15) << 4 | (low < 15 ? low : 15));
    if (high >= 15) p = varint_put(p, high - 15);
    if (low >= 15) p = varint_put(p, low - 15);
    return p;
}

// ---- the tick groups ----------------------------------------------------------------------------------------
// a file can have a billion ticks with events, so the groups (tick, start offset in eventArr) are packed, by the merge in the parser
// already: they are in blocks of TIMING_BLOCK, the first of a block as it is in the block tables, the others as a pair, the distance in
// ticks and in bytes from the group before it, both less 1. in most files that is 1 to 3 bytes
// there is one entry more than there are groups, the end: tick INT64_MAX, offset the size of the stream
//
// groups are read through a TimingCursor. it holds one group, Timing_Next steps to the next, Timing_Seek jumps to any
// (at most TIMING_BLOCK - 1 steps), Timing_FindTick finds a tick. a cursor is only good for what it was made from, a
// thread can have as many as it likes
#define TIMING_BLOCK_SHIFT NOTE_ANCHOR_SHIFT // the note anchors are on block starts, so Notes_Before starts from a table
#define TIMING_BLOCK (1 << TIMING_BLOCK_SHIFT)
typedef struct
{
    const uint8_t* p;   // the pair of the group after idx
    int64_t idx;
    int64_t tick;
    int64_t off;
} TimingCursor;
extern uint8_t* tmStream;
extern int64_t* tmAnchorTick;
extern int64_t* tmAnchorOff;
extern uint64_t* tmAnchorPos; // byte position in tmStream of the pair of the group after the block's first
extern int64_t tmBlocks, tmStreamBytes;
extern int64_t tmTotalBytes;  // size of the event stream

static inline void Timing_Next(TimingCursor* c)
{
    c->idx++;
    if (__builtin_expect(!(c->idx & (TIMING_BLOCK - 1)), 0)) // a block start is in the tables
    {
        const int64_t b = c->idx >> TIMING_BLOCK_SHIFT;
        c->tick = tmAnchorTick[b];
        c->off = tmAnchorOff[b];
        c->p = tmStream + tmAnchorPos[b];
        return;
    }
    uint64_t dt, doff;
    c->p = pair_get(c->p, &dt, &doff);
    c->tick += (int64_t)dt + 1;
    c->off += (int64_t)doff + 1;
}

// reads the head of a run: its status and third byte as they are in a midi message. returns where its notes start
static inline __attribute__((always_inline)) const uint8_t* ev_head(const uint8_t* p, uint32_t* st, uint32_t* third)
{
    const uint32_t s = *p++;
    if (s < 0x90) { *st = s; *third = 64; }
    else if (s >= 0xF0) { *st = s - 0x60; *third = 127; }
    else { *st = s; *third = *p++; }
    return p;
}

// walks the runs in [p, end) of eventArr: RUN is executed once per run, before its events, with the run's status and
// third byte in st and third, BODY once per event with its note in key (the event is st, key, third, as a midi message)
#define EV_RUNS(p, end, st, third, key, RUN, BODY)                             \
    do {                                                                       \
        const uint8_t* ev_p_ = (p);                                            \
        const uint8_t* ev_end_ = (end);                                        \
        while (ev_p_ < ev_end_)                                                \
        {                                                                      \
            uint32_t st, third;                                                \
            ev_p_ = ev_head(ev_p_, &st, &third);                               \
            RUN                                                                \
            do {                                                               \
                const uint32_t key = *ev_p_++;                                 \
                BODY                                                           \
            } while (!(*ev_p_ & 0x80));                                        \
        }                                                                      \
    } while (0)

// the track index: one entry per (tick, track) group, in event order, covering eventArr back to back: a pair of the track, as the
// distance from the one of the entry before it (zigzag: 0, -1, 1, -2 .. are 0, 1, 2, 3 ..), and the size of the group in bytes, less 1. a
// group can be in several pieces with an entry each. every TG_ANCHOR-th entry has an anchor for random access, and its track is the
// distance from 0. what is between two anchors is only there once when it is the same in several places, so data is not in order: at every anchor the
// reading goes on where that says. the pairs of the tick groups are kept in the same way
#define TG_ANCHOR 256
typedef struct
{
    int64_t off;        // where the group starts in eventArr
    int64_t pos;        // where the entry is in data
} TrackAnchor;
typedef struct 
{
    uint8_t* data;      // NULL: there is no index
    TrackAnchor* anchors;
    int64_t count;      // number of entries
    int64_t bytes;      // of data
} TrackGroupArr;
extern TrackGroupArr trackGroups;

// reads the index: it is at entry i, whose group is of track and ends at end
typedef struct
{
    const uint8_t* p;
    int64_t i, end;
    uint32_t track;
} TrackCursor;

static inline void tg_next(TrackCursor* c)
{
    if (__builtin_expect((++c->i & (TG_ANCHOR - 1)) == 0, 0))
    {
        c->p = trackGroups.data + trackGroups.anchors[c->i / TG_ANCHOR].pos;
        c->track = 0;
    }
    uint64_t z, size;
    c->p = pair_get(c->p, &z, &size);
    c->track += (uint32_t)(z >> 1) ^ (0u - (uint32_t)(z & 1));
    c->end += (int64_t)size + 1;
}

extern uint8_t* eventArr;
// ---- reading eventArr ---------------------------------------------------------------------------------------
// everything that reads the events goes through an EvReader: ev_base(&reader, from, to) returns a pointer b such that
// b[off] is the byte at offset off of the stream, for every off in [from, to), and at to is a byte with bit 7 set, the end of
// the last run (a decoder may look at a few more). b is only good until the next ev_base on the same reader, every thread has its own reader. a reader
// starts as {0}. ev_present() tells if a file is loaded
//
// with -DZSTD_EVENTS the stream is not kept raw: it is cut in blocks of EV_BLOCK bytes, each compressed with zstd, and
// ev_base decompresses the blocks around the range into the reader's window. eventArr is NULL then. without it
// eventArr is the stream, and all of this is eventArr + 0
#ifdef ZSTD_EVENTS
#define EV_BLOCK_SHIFT 18                   // 256 KiB of stream per block
#define EV_BLOCK (1 << EV_BLOCK_SHIFT)
typedef struct
{
    const uint8_t* base;                    // window - begin: base[off] for off in [begin, end)
    int64_t begin, end;                     // stream bytes the window holds, begin is a multiple of EV_BLOCK
    uint8_t* win;
    int64_t b0, n, cap;                     // first block in the window, blocks in it, blocks it has room for
    int winBlocks;                          // blocks a refill reads ahead (at least what the range needs)
    unsigned gen;                           // which loaded file the window is of
    void* dctx;
} EvReader;
extern unsigned ev_gen;
const uint8_t* ev_refill(EvReader* r, int64_t from, int64_t to);
static inline const uint8_t* ev_base(EvReader* r, int64_t from, int64_t to)
{
    if (__builtin_expect(from >= r->begin && to <= r->end && r->gen == ev_gen, 1))
        return r->base;
    return ev_refill(r, from, to);
}
void ev_reader_free(EvReader* r);
int Events_Present(void);
// compression while the parser writes the stream (see midistorage.c)
#define EV_ROOM (EV_BLOCK + (64 << 10) + 16) // bytes in buf: a block, and what can be written past its end before it is handed over
typedef struct
{
    uint8_t* buf;                           // for the one that writes
    uint8_t* packed;
    void* cctx;
} EvWriter;
int Events_Begin(int64_t bytes);
void Events_Put(EvWriter* w, const uint8_t* p, int64_t from, int64_t to);
void Events_End(void);
void ev_writer_free(EvWriter* w);
void Events_Free(void);
#else
typedef struct { int unused; } EvReader;
static inline const uint8_t* ev_base(EvReader* r, int64_t from, int64_t to) { (void)r; (void)from; (void)to; return eventArr; }
static inline void ev_reader_free(EvReader* r) { (void)r; }
static inline int Events_Present(void) { return eventArr != NULL; }
static inline void Events_Free(void) {}
#endif

// puts the cursor on the entry of the group that has offset
static inline void tg_seek(TrackCursor* c, const TrackGroupArr* tg, int64_t offset)
{
    int64_t low = 0, high = (tg->count - 1) / TG_ANCHOR;
    while (low < high) // the last anchor at or before offset
    {
        const int64_t mid = low + (high - low + 1) / 2;
        if (tg->anchors[mid].off <= offset) low = mid; else high = mid - 1;
    }
    *c = (TrackCursor){tg->data + tg->anchors[low].pos, low * TG_ANCHOR - 1, tg->anchors[low].off, 0};
    do tg_next(c); while (c->end <= offset && c->i + 1 < tg->count);
}

typedef struct 
{
    int64_t tick;
    int32_t microsec;
} TempoEvent;

// a time signature (meta event FF 58). measure and measure_ticks are filled in at load: measure is the number of the
// measure that starts at tick, measure_ticks the length of one measure from here. there is always an entry at tick 0
// (4/4 unless the file says otherwise)
typedef struct
{
    int64_t tick;
    int64_t measure;
    int32_t measure_ticks;
    uint8_t num, den_pow; // numerator, and the denominator as a power of two (2 is a quarter note)
} TimeSigEvent;

// an event that moves the pitch of a channel: a pitch bend (type 0, value is the 14 bit bend, 8192 is none) or one of the
// controllers that select and set the registered parameters bend range, fine and coarse tuning (101, 100, 6, 38), and the
// portamento ones (5 time, 65 on/off, 84 control: the key the next note glides from). type is the controller number, value its data byte. key is track << 4 | channel (track as in trackGroups, 16 bits), seq the order the
// parser found it in, which is the order of the events of a track at the same tick
typedef struct
{
    int64_t tick;
    uint32_t key;
    uint32_t seq;
    uint16_t value;
    uint8_t type;
} BendEvent;

typedef struct 
{
    int64_t tick;
    int32_t size;
    uint8_t* message;
} SysExEvent;


extern uint64_t* noteAnchor; // noteAnchor[k]: note ons before tick group k * NOTE_ANCHOR_STRIDE
extern uint8_t* eventArr;
extern SysExEvent* sysexArr;
extern TempoEvent* tempoArr;
extern TimeSigEvent* timesigArr;
extern BendEvent* bendArr;   // sorted by tick, pitch bends are rare so all of them are kept
extern int64_t bendCount;
extern uint64_t totalnotes;
extern uint32_t tempoCount;
extern uint32_t timesigCount;
extern uint32_t sysexCount;
extern uint32_t ppq;
extern int64_t maxTick, activetickcount;
extern const char* filename;
extern int filename_len;
extern uint8_t trackPalette[256][3]; // new ones for every file. (track % 16) << 4 | channel, the track is 0 without trackcolors
// note ons in the tick groups before idx (the whole file for idx >= activetickcount)
int64_t Notes_Before(int64_t idx);
// the note ons in [p, end), which has to be whole runs. the merge fills noteAnchor with it
int64_t Notes_Count(const uint8_t* p, const uint8_t* end);
// keeps what is the same in the tick groups and in the track index only once, when both are finished
void Tables_Share(void);
void Timing_Free(void);
int Timing_Present(void);
int64_t Timing_Bytes(void);                               // what the packed groups take
void Timing_Seek(TimingCursor* c, int64_t idx);           // idx 0 .. activetickcount (the end entry)
int64_t Timing_FindTick(int64_t tick);                    // first group at or after tick, activetickcount when there is none
int64_t Timing_OffsetAt(int64_t idx);                     // start offset of group idx, activetickcount is the end of the stream
TickGroup* Timing_Expand(void);                           // all groups and the end entry as an array of its own (free it), for tools
int64_t TimeSig_MeasureAt(int64_t tick);
int64_t TimeSig_MeasureStart(int64_t measure);
#endif