#ifndef midistorage_hdr
#define midistorage_hdr
#include <stdint.h>
#include <stddef.h>
// eventArr is a byte stream, and every event_offset (timingArr, the track index) is a position in it, in bytes.
// the events of one track at one tick (a group) are stored as runs of events that share a status and a third
// byte, which in black midi is nearly all of them:
//     status      0x80 - 0xEF, as the event is stored (a note on with velocity 0 is a note off with velocity 64)
//     third byte  0x00 - 0x7F (0 for the events that only have one data byte)
//     notes       one byte per event, 0x00 - 0x7F, bit 7 set on the last one of the run
// a run never crosses a group, so any group, and so any tick, starts a fresh run
typedef struct
{
    int64_t tick;
    int64_t event_offset; // in bytes
} TickGroup;

// the notes before a tick group are not stored per group (that was 8 of the 24 bytes of every group), only before
// every NOTE_ANCHOR_STRIDE-th one. Notes_Before counts the rest from eventArr, at most STRIDE - 1 groups of it
#define NOTE_ANCHOR_SHIFT 6
#define NOTE_ANCHOR_STRIDE (1 << NOTE_ANCHOR_SHIFT)

// ---- the tick groups ----------------------------------------------------------------------------------------
// the groups (tick, start offset in eventArr) are 16 bytes each as a TickGroup array, and in a file with a billion
// ticks that is more than the events. so once the merge is done they are kept packed (the parser builds a TickGroup array
// first and calls Timing_Compact, which frees it): groups in blocks of TIMING_BLOCK, the first of a block as it is in
// the block tables, the others as the distance from the group before it, tick and offset, each as a LEB128 varint (7 bits
// per byte, bit 7 set when more follow). a group in a file of constant deltas takes 2 or 3 bytes
// there is one entry more than there are groups, the end: tick INT64_MAX, offset the size of the stream
//
// groups are read through a TimingCursor. it holds one group, Timing_Next steps to the next, Timing_Seek jumps to any
// (at most TIMING_BLOCK - 1 steps), Timing_FindTick finds a tick. a cursor is only good for what it was made from, a
// thread can have as many as it likes
#define TIMING_BLOCK_SHIFT NOTE_ANCHOR_SHIFT // the note anchors are on block starts, so Notes_Before starts from a table
#define TIMING_BLOCK (1 << TIMING_BLOCK_SHIFT)
typedef struct
{
    const uint8_t* p;   // the varints of the group after idx
    int64_t idx;
    int64_t tick;
    int64_t off;
} TimingCursor;
extern uint8_t* tmStream;
extern int64_t* tmAnchorTick;
extern int64_t* tmAnchorOff;
extern uint64_t* tmAnchorPos; // byte position in tmStream of the varints of the group after the block's first
extern int64_t tmTotalBytes;  // size of the event stream

static inline const uint8_t* tm_get(const uint8_t* p, uint64_t* out)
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
    c->p = tm_get(tm_get(c->p, &dt), &doff);
    c->tick += (int64_t)dt;
    c->off += (int64_t)doff;
}

// walks the runs in [p, end) of eventArr: RUN is executed once per run, before its events, with the run's status and
// third byte in st and third, BODY once per event with its note in key (the event is st, key, third, as a midi message)
#define EV_RUNS(p, end, st, third, key, RUN, BODY)                             \
    do {                                                                       \
        const uint8_t* ev_p_ = (p);                                            \
        const uint8_t* ev_end_ = (end);                                        \
        while (ev_p_ < ev_end_)                                                \
        {                                                                      \
            const uint32_t st = ev_p_[0];                                      \
            const uint32_t third = ev_p_[1];                                   \
            ev_p_ += 2;                                                        \
            RUN                                                                \
            uint8_t ev_n_;                                                     \
            do {                                                               \
                ev_n_ = *ev_p_++;                                              \
                const uint32_t key = ev_n_ & 0x7F;                             \
                BODY                                                           \
            } while (!(ev_n_ & 0x80));                                         \
        }                                                                      \
    } while (0)

// the track index: one run per (tick, track) group, in event order, covering eventArr back to back. a run is 4 bytes, its
// size in bytes (runs) and the track it belongs to (tracks). a group that is too big for that is several runs. the start offset of a
// run is not stored, it is the sum of the sizes before it, so one anchor (the start offset of every TG_ANCHOR-th run) is kept
// for random access
#define TG_ANCHOR 64
typedef struct 
{
    uint16_t* runs;
    uint16_t* tracks;
    int64_t* anchors;   // anchors[i] = start offset of run i * TG_ANCHOR
    int64_t count;      // number of runs
} TrackGroupArr;

extern uint8_t* eventArr;
// ---- reading eventArr ---------------------------------------------------------------------------------------
// everything that reads the events goes through an EvReader: ev_base(&reader, from, to) returns a pointer b such that
// b[off] is the byte at offset off of the stream, for every off in [from, to) (and a few bytes after, a decoder may
// look ahead). b is only good until the next ev_base on the same reader, every thread has its own reader. a reader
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
int Events_Begin(int64_t bytes);
void Events_Mark(int64_t doneBytes);
void Events_Work(void);
int Events_End(void);
void Events_Free(void);
#else
typedef struct { int unused; } EvReader;
static inline const uint8_t* ev_base(EvReader* r, int64_t from, int64_t to) { (void)r; (void)from; (void)to; return eventArr; }
static inline void ev_reader_free(EvReader* r) { (void)r; }
static inline int Events_Present(void) { return eventArr != NULL; }
static inline void Events_Free(void) {}
#endif

// last run starting at or before targetOffset (0 when there is none), its start offset goes to *start
static inline int64_t tg_find(const TrackGroupArr* tg, int64_t targetOffset, int64_t* start)
{
    int64_t anchors = (tg->count + TG_ANCHOR - 1) / TG_ANCHOR;
    int64_t low = 0, high = anchors - 1, a = 0;
    while (low <= high)
    {
        int64_t mid = low + (high - low) / 2;
        if (tg->anchors[mid] <= targetOffset) { a = mid; low = mid + 1; }
        else high = mid - 1;
    }
    int64_t i = a * TG_ANCHOR, off = tg->anchors[a];
    int64_t end = i + TG_ANCHOR < tg->count ? i + TG_ANCHOR : tg->count;
    while (i + 1 < end && off + tg->runs[i] <= targetOffset)
        off += tg->runs[i++];
    *start = off;
    return i;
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


extern TickGroup* timingArr; // only while loading, then Timing_Compact frees it and it is NULL
extern uint64_t* noteAnchor; // noteAnchor[k]: note ons before tick group k * NOTE_ANCHOR_STRIDE
extern uint8_t* eventArr;
extern TrackGroupArr trackGroups;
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
// note ons in the tick groups before idx (the whole file for idx >= activetickcount)
int64_t Notes_Before(int64_t idx);
// fills noteAnchor from the finished stream (after Timing_Compact)
void Notes_BuildAnchors(void);
// packs timingArr (activetickcount groups and the end entry, set here from totalBytes), frees it
void Timing_Compact(int64_t totalBytes);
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