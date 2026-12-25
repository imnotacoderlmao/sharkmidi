#ifndef grid_hdr
#define grid_hdr
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../misc/util.h"
#include "../misc/console.h"
#include "../parse/midistorage.h"
#include "../parse/parallel.h"
#include "../parse/parser.h"
// the picture of notes that are all in their own rows (no pitch bend) is 128 lanes, and a lane shows one colour in every column of
// pixels. so the picture is a grid of columns x 128 cells, and this is the decoder that makes it straight from the events, a
// column at a time. it keeps no notes: of the ones that start in a column only the newest of the key is seen, and in a dense file that is
// nearly none of them. (the GPU side is in renderer.c, grid_render)
#define GRID_TICKS 0xFFFFFF

static void grid_oom(void)
{
    Console_Fatal("out of memory for the notes on the screen");
}

// ---- what sounds ---------------------------------------------------------------------------------------------------------
// per (track, channel) that plays a block of 128 keys. its number * 128 + the key is the slot of a key. bent notes (renderer.c)
// use the blocks too, only one of the two is at work at a time.
// the notes lie over each other as in Piano From Above: every note on is a note, also when the key of the channel sounds already, and it
// is on top of all that started before it. of the same tick the later track is on top. a note off ends the newest note of its slot, so
// the notes of a slot are a stack, and one is known by its place in it: it sounds as long as the stack has not got lower than that
typedef struct
{
    uint32_t channel;   // track << 4 | channel
    uint8_t color;      // the palette has room for 16 tracks, the ones after that repeat colours
    uint8_t last, src;  // bent notes: the key of the last note, and the one CC 84 named for the next. 0xFF is none
} GridBlock;
static GridBlock* gkInfo;
static uint32_t gkBlocks;
static int32_t* gkChan;         // track << 4 | channel to its block, -1: none yet
static int64_t gkTracks;

// a place in the events and all that sounds there. there is one that goes on from frame to frame, and more of them only while a big view
// is made by several threads
#define GRID_OPEN 4096
typedef struct
{
    uint32_t slot, start;
    uint32_t place;             // in the stack of the slot, from 1 << 8, and below that the velocity
} GridOpen;
typedef struct BackPlace BackPlace;
typedef struct
{
    // per slot
    uint32_t* held;             // notes that sound, the height of the stack
    uint32_t* extra;            // note offs without a note: sweep, backwards.h. bent notes: the number of the newest note
    uint32_t* limit;            // go_next: how high up the next note can be, NO_LIMIT when nothing is being looked at
    uint32_t blocks, cap;       // blocks it has slots for
    TimingCursor time;          // the next tick group
    TrackCursor group;          // the entry of the track index that is next
    int64_t at;                 // when it starts inside of the tick: where
    EvReader reader;
    uint64_t notes;             // notes started
    BackPlace* back;            // backwards.h
    uint32_t column;            // the same: numbers the columns, for extra
    // per key the notes that started, oldest first. nothing is taken out when a note ends, that is only looked at when a column is
    // written, or when the list is full. it may get longer (full) when there are really that many
    int32_t count[128], full[128];
    GridOpen open[128][GRID_OPEN];
    GridOpen newest[128];       // sweep: the last one of each list, when it may have ended. place 0: none
} Decoder;
static Decoder grid;

// good for the last one of the list. further down there can be ended notes this is true for, when their slot has started new ones since
static inline int go_alive(const Decoder* d, GridOpen o) { return d->held[o.slot] >= o.place >> 8; }

// the same for all of a list, when it is gone through from the newest down: every note of a slot has to be lower in the stack than the one
// before. go_done for the same notes ends it
#define NO_LIMIT 0xFFFFFFFFu
static inline int go_next(Decoder* d, GridOpen o)
{
    const uint32_t place = o.place >> 8;
    if (place > d->held[o.slot] || place > d->limit[o.slot]) return 0;
    d->limit[o.slot] = place - 1;
    return 1;
}
static inline void go_done(Decoder* d, GridOpen o) { d->limit[o.slot] = NO_LIMIT; }

// takes the ended ones out
static int go_clean(Decoder* d, uint32_t key)
{
    GridOpen* l = d->open[key];
    const int n = d->count[key];
    int at = n;
    for (int i = n - 1; i >= 0; i--) // go_next without a branch, which ones ended is hard to predict
    {
        const GridOpen o = l[i];
        const uint32_t place = o.place >> 8, limit = d->limit[o.slot];
        const int sounds = (place <= d->held[o.slot]) & (place <= limit);
        d->limit[o.slot] = sounds ? place - 1 : limit;
        l[at - 1] = o; // over one that has been looked at, or the free place when none ended so far
        at -= sounds;
    }
    for (int i = at; i < n; i++) go_done(d, l[i]);
    if (at > 0) memmove(l, l + at, (size_t)(n - at) * sizeof(GridOpen));
    return d->count[key] = n - at;
}

// n notes sound: the list is cleaned when it has twice as many, but not all the time
static inline int go_full(int n)
{
    int full = 256;
    while (full < 2 * n && full < GRID_OPEN) full *= 2;
    return full;
}

static void __attribute__((noinline)) go_compact(Decoder* d, uint32_t key)
{
    const int n = go_clean(d, key), most = GRID_OPEN / 2;
    d->full[key] = go_full(n);
    if (n <= most) return;
    memmove(d->open[key], d->open[key] + n - most, most * sizeof(GridOpen)); // too many, the oldest go
    d->count[key] = most;
}

static inline void go_push(Decoder* d, uint32_t key, GridOpen o)
{
    if (UNLIKELY(d->count[key] >= d->full[key])) go_compact(d, key);
    d->open[key][d->count[key]++] = o;
}

static uint32_t* slots_grow(uint32_t* a, uint32_t blocks)
{
    a = (uint32_t*)realloc(a, (size_t)blocks * 128 * sizeof(uint32_t));
    if (!a) grid_oom();
    return a;
}

// room for the slots of all blocks there are
static void gk_room(Decoder* d, uint32_t blocks)
{
    if (blocks > d->cap)
    {
        if (!d->cap) d->cap = 256;
        while (d->cap < blocks) d->cap *= 2;
        d->held = slots_grow(d->held, d->cap);
        d->extra = slots_grow(d->extra, d->cap);
        d->limit = slots_grow(d->limit, d->cap);
    }
    if (blocks <= d->blocks) return;
    memset(d->held + (size_t)d->blocks * 128, 0, (size_t)(blocks - d->blocks) * 128 * sizeof(uint32_t));
    memset(d->limit + (size_t)d->blocks * 128, 0xFF, (size_t)(blocks - d->blocks) * 128 * sizeof(uint32_t));
    memset(d->extra + (size_t)d->blocks * 128, 0, (size_t)(blocks - d->blocks) * 128 * sizeof(uint32_t));
    d->blocks = blocks;
}

static uint32_t __attribute__((noinline)) gk_alloc(Decoder* d, uint32_t track, uint32_t channel)
{
    int32_t b;
    uint32_t blocks;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    {
        int32_t* at = &gkChan[((int64_t)track << 4) | channel];
        if (*at < 0)
        {
            gkInfo[gkBlocks] = (GridBlock){track << 4 | channel, (uint8_t)(((track & 15) << 4) | channel), 0xFF, 0xFF};
            __atomic_store_n(at, (int32_t)gkBlocks, __ATOMIC_RELEASE);
            __atomic_store_n(&gkBlocks, gkBlocks + 1, __ATOMIC_RELAXED); // back_columns reads it without the lock
        }
        b = *at;
        blocks = gkBlocks;
    }
    pthread_mutex_unlock(&lock);
    gk_room(d, blocks);
    return (uint32_t)b;
}

static void __attribute__((noinline)) gk_tracks(uint32_t track)
{
    int64_t n = gkTracks ? gkTracks : 16;
    while (n <= (int64_t)track) n *= 2;
    gkChan = (int32_t*)realloc(gkChan, (size_t)n * 16 * sizeof(int32_t));
    gkInfo = (GridBlock*)realloc(gkInfo, (size_t)n * 16 * sizeof(GridBlock));
    if (!gkChan || !gkInfo) grid_oom();
    for (int64_t i = gkTracks * 16; i < n * 16; i++)
        gkChan[i] = -1;
    gkTracks = n;
}

// the block of a (track, channel), made when it is not there yet. it can move the slots
static inline uint32_t gk_block(Decoder* d, uint32_t track, uint32_t channel)
{
    if (UNLIKELY(track >= (uint64_t)gkTracks)) gk_tracks(track);
    const uint32_t b = (uint32_t)__atomic_load_n(&gkChan[((int64_t)track << 4) | channel], __ATOMIC_ACQUIRE);
    return UNLIKELY(b >= d->blocks) ? gk_alloc(d, track, channel) : b; // -1 is a big number too
}

// nothing sounds
static void grid_silence(Decoder* d)
{
    if (d->held) memset(d->held, 0, (size_t)d->blocks * 128 * sizeof(uint32_t));
    memset(d->count, 0, sizeof(d->count));
}

static void decoder_free(Decoder* d)
{
    free(d->held);
    free(d->extra);
    free(d->limit);
    free(d->back);
    d->back = NULL;
    d->held = d->extra = d->limit = NULL;
    d->blocks = d->cap = 0;
    memset(d->count, 0, sizeof(d->count));
}

// the decoders of the other threads, see sweep
#define GRID_THREADS 8
static Decoder* gridHelp[GRID_THREADS];

// the file is gone, the next one has other tracks
static void grid_forget(void)
{
    decoder_free(&grid);
    for (int i = 0; i < GRID_THREADS; i++)
    {
        if (!gridHelp[i]) continue;
        decoder_free(gridHelp[i]);
        ev_reader_free(&gridHelp[i]->reader);
        free(gridHelp[i]);
        gridHelp[i] = NULL;
    }
    free(gkInfo);
    free(gkChan);
    gkInfo = NULL;
    gkChan = NULL;
    gkBlocks = 0;
    gkTracks = 0;
}

static inline int64_t offset_after(int64_t tick) { return Timing_OffsetAt(Timing_FindTick(tick + 1)); } // where the events after tick start

// ---- the walk over the events --------------------------------------------------------------------------------------------
static void walk_seek(Decoder* d, int64_t tick)
{
    d->at = 0;
    Timing_Seek(&d->time, Timing_FindTick(tick));
    if (trackGroups.count > 0 && d->time.idx < activetickcount) tg_seek(&d->group, &trackGroups, d->time.off);
}

// the decoder goes over all events, so what sounds is known without anything made before. only when it can't go on from where it is it has to start
// somewhere, and then it does not know the notes from before that. so it starts this many bytes of events before the view, for every thread
// that helps. at millions of ticks per second every frame is many views after the one before, those look back less than a single jump (a seek), and
// the first view that is not a jump anymore is made again
#ifndef SWEEP_BACK
#define SWEEP_BACK (2 << 20)
#define SWEEP_BACK_AGAIN (1 << 20)
#endif
static int walkJumps; // the frames before were jumps: 1 one, 2 more

// how many threads a sweep can have. each of them has all the slots
static int sweep_threads(void)
{
    const int n = gkBlocks > 4096 ? 1 : MIN(parallel_max(), GRID_THREADS);
    return n < 3 ? 1 : n; // the events are gone over twice then
}

// the last tick with events that start at or before off
static int64_t tick_before(int64_t off)
{
    int64_t lo = 0, hi = tmBlocks;
    while (hi - lo > 1)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        if (tmAnchorOff[mid] <= off) lo = mid; else hi = mid;
    }
    TimingCursor c;
    Timing_Seek(&c, lo << TIMING_BLOCK_SHIFT);
    int64_t tick = c.tick;
    while (c.idx < activetickcount && c.off <= off)
    {
        tick = c.tick;
        Timing_Next(&c);
    }
    return tick;
}

// the tick to start at to know what sounds at tick, or nearly
static int64_t walk_back(int64_t tick, int64_t bytes)
{
    const int64_t off = Timing_OffsetAt(Timing_FindTick(tick)) - bytes;
    return off <= 0 ? 0 : MIN(tick, tick_before(off));
}

// for a view that starts after all that d has seen: the tick to start again at, -1 when it is as good to just go on. the events between
// the two views are nearly all there are, and are not looked at then
static int64_t walk_jump(const Decoder* d, int64_t tick, int64_t bytes, int64_t again)
{
    const int64_t from = walk_back(tick, walkJumps ? again : bytes);
    if (d->time.tick >= from) return -1;
    walkJumps = walkJumps ? 2 : 1;
    return from;
}

// starts again at a tick. when that is before where d is, a note that started before it and still sounds where d is sounds there too, so it stays
static void walk_restart(Decoder* d, int64_t tick)
{
    const int back = d->time.tick >= tick;
    for (uint32_t k = 0; k < 128; k++)
    {
        const int n = back ? go_clean(d, k) : 0;
        int keep = 0;
        while (keep < n && d->open[k][keep].start < tick) keep++; // oldest first
        d->count[k] = keep;
    }
    if (d->held) memset(d->held, 0, (size_t)d->blocks * 128 * sizeof(uint32_t));
    for (int k = 0; k < 128; k++)
        for (int i = 0; i < d->count[k]; i++) d->held[d->open[k][i].slot] = d->open[k][i].place >> 8; // the last one of a slot is the highest
    walk_seek(d, tick);
}

// gives fn the events up to and with tick upto, those of one track at one tick at a time. without a track index all are of track 0. it stops at the
// place stop in the events, which can be inside of a tick, but not of a track
typedef void (*EventsFn)(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick);
static inline __attribute__((always_inline)) void walk_until(Decoder* d, int64_t upto, int64_t stop, EventsFn fn)
{
    while (d->time.tick <= upto && d->time.idx < activetickcount)
    {
        const uint32_t tick = (uint32_t)d->time.tick;
        int64_t at = MAX(d->time.off, d->at);
        if (at >= stop) return;
        Timing_Next(&d->time);
        const int64_t end = MIN(d->time.off, stop);
        const uint8_t* base = ev_base(&d->reader, at, end);
        if (trackGroups.count == 0)
        {
            fn(d, base + at, base + end, 0, tick);
            continue;
        }
        while (at < end) // a group is of one tick, so the groups of the tick fill it exactly
        {
            fn(d, base + at, base + d->group.end, d->group.track, tick);
            at = d->group.end;
            if (d->group.i + 1 < trackGroups.count) tg_next(&d->group);
        }
    }
}
static inline __attribute__((always_inline)) void walk_to(Decoder* d, int64_t upto, EventsFn fn) { walk_until(d, upto, INT64_MAX, fn); }

// ---- the columns --------------------------------------------------------------------------------------------------------
// a ring of gcW columns, the same as the texture has. a column has the ticks after the one of the column before up to its own, the last one before its middle. it
// shows the newest note that started in it, also when that has ended already, so that short notes are seen too. else what sounds at its tick
typedef struct
{
    // the two notes that are seen most, without transparency it is only the one on top. they can be lit, and are found again after a
    // zoom: colour index << 24 | start tick (modulo GRID_TICKS, plus one), 0 is none
    uint32_t id[2];
    uint8_t color[4];   // what the lane looks like (the last byte is spare)
    uint8_t part[2];    // how much of the colour is of each of the two, 255 is all
    uint8_t ended;      // the note on top has ended, the next column does not have it
    uint8_t spare;
} GridCell;
typedef struct { uint32_t of[2], place[2]; } GridSlots;
static int gcW;
static GridCell* gcCell;        // 128 per column, what goes to the texture
static GridSlots* gcSlot;       // the slots of the notes of every cell, and their places in them
static int64_t* gcTick;
static uint64_t* gcNotes;       // notes started up to the column, for the count on the screen
static uint8_t gridPalette[256][3];
static int gridTransparency;    // what the columns are made with

static void cols_resize(int W)
{
    if (gcW == W) return;
    free(gcCell); free(gcSlot); free(gcTick); free(gcNotes);
    gcCell = NULL; gcSlot = NULL; gcTick = NULL; gcNotes = NULL;
    gcW = W;
    if (W == 0) return;
    gcCell = (GridCell*)calloc((size_t)W * 128, sizeof(GridCell));
    gcSlot = (GridSlots*)calloc((size_t)W * 128, sizeof(GridSlots));
    gcTick = (int64_t*)calloc((size_t)W, sizeof(int64_t));
    gcNotes = (uint64_t*)calloc((size_t)W, sizeof(uint64_t));
    if (!gcCell || !gcSlot || !gcTick || !gcNotes) grid_oom();
}

// the tick the note of an id started at, seen from a tick at or after it
static inline int64_t cell_start(uint32_t id, int64_t from)
{
    const int64_t s = (int64_t)(id & 0xFFFFFF) - 1;
    return from - ((from % GRID_TICKS) - s + GRID_TICKS) % GRID_TICKS;
}

static inline uint32_t cell_id(GridOpen o) { return ((uint32_t)gkInfo[o.slot >> 7].color << 24) | (o.start % GRID_TICKS + 1); }

static inline void cell_note(GridCell* cell, GridSlots* slot, int i, GridOpen o, float part)
{
    cell->id[i] = cell_id(o);
    cell->part[i] = (uint8_t)(part * 255.0f + 0.5f);
    slot->of[i] = o.slot;
    slot->place[i] = o.place;
}

// a cell with transparency: the notes of the key over each other, the newest on top. a note lets through what its velocity leaves. ends: the newest one has ended, but is seen
static void cell_blend(Decoder* d, GridCell* cell, GridSlots* slot, uint32_t key, int n, int ends)
{
    float sum[3] = {0}, through = 1.0f, best[2] = {0};
    GridOpen note[2] = {{0, 0, 0}, {0, 0, 0}};
    int i = n - 1, ended = 0;
    for (; i >= 0 && through > 1.0f / 256.0f; i--)
    {
        const GridOpen o = d->open[key][i];
        if (!(ends && i == n - 1) && !go_next(d, o)) { ended++; continue; }
        const float part = through * (float)((o.place & 0x7F) + 1) / 128.0f;
        const uint8_t* c = gridPalette[gkInfo[o.slot >> 7].color];
        for (int k = 0; k < 3; k++) sum[k] += part * (float)c[k];
        through -= part;
        if (part > best[0]) { best[1] = best[0]; note[1] = note[0]; best[0] = part; note[0] = o; }
        else if (part > best[1]) { best[1] = part; note[1] = o; }
    }
    while (++i < n) go_done(d, d->open[key][i]);
    if (ended > 16) go_clean(d, key);
    for (int k = 0; k < 3; k++) cell->color[k] = (uint8_t)(sum[k] + 0.5f);
    for (int k = 0; k < 2; k++)
        if (best[k] > 0.0f) cell_note(cell, slot, k, note[k], best[k]);
}

// before: the tick of the column before. returns if there is a note that has ended already
static int col_write(Decoder* d, int row, int64_t before)
{
    GridCell* cell = gcCell + (size_t)row * 128;
    GridSlots* slot = gcSlot + (size_t)row * 128;
    int ended = 0;
    for (int k = 0; k < 128; k++)
    {
        int n = d->count[k];
        cell[k] = (GridCell){0};
        const int ends = n > 0 && !go_alive(d, d->open[k][n - 1]) && (int64_t)d->open[k][n - 1].start > before;
        if (!ends)
            while (n > 0 && !go_alive(d, d->open[k][n - 1])) n--; // the ended ones on top are of no use anymore
        d->count[k] = n;
        if (n == 0 || before >= maxTick) continue;
        if (gridTransparency)
            cell_blend(d, &cell[k], &slot[k], (uint32_t)k, n, ends);
        else
        {
            cell_note(&cell[k], &slot[k], 0, d->open[k][n - 1], 1.0f);
            memcpy(cell[k].color, gridPalette[cell[k].id[0] >> 24], 3);
        }
        cell[k].ended = (uint8_t)ends;
        ended |= ends;
    }
    return ended;
}

// the events of one track at one tick. early: what sounded before is not known, the note offs that are for that are counted
static inline __attribute__((always_inline)) void slot_events(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick, const int early)
{
    while (p < end)
    {
        uint32_t st, velocity;
        p = ev_head(p, &st, &velocity);
        if ((st & 0xE0) != 0x80) // not a note
        {
            do p++; while (!(*p & 0x80));
            continue;
        }
        const uint32_t block = gk_block(d, track, st & 0x0F); // first: it can move them
        uint32_t* held = d->held + (size_t)block * 128;
        const uint8_t* first = p;
        if ((st & 0xF0) == 0x90)
        {
            do {
                const uint32_t key = *p++;
                go_push(d, key, (GridOpen){block * 128 + key, tick, ++held[key] << 8 | velocity});
            } while (!(*p & 0x80));
            d->notes += (uint64_t)(p - first);
        }
        else
            do {
                const uint32_t key = *p++;
                if (early) d->extra[block * 128 + key] += held[key] == 0;
                held[key] -= held[key] > 0;
            } while (!(*p & 0x80));
    }
}
static inline __attribute__((always_inline)) void grid_events(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick) { slot_events(d, p, end, track, tick, 0); }

// goes on with the events up to the tick of the last of the n columns from row on (gcTick says which they are) and writes them. before: the tick of the column
// before those
static void decode_columns(Decoder* d, int row, int n, int64_t before)
{
    int last = -1; // the column before, when this call wrote it and all of it still sounds
    for (; n > 0; n--, before = gcTick[row], row = row + 1 == gcW ? 0 : row + 1)
    {
        const int64_t idx = d->time.idx;
        walk_to(d, gcTick[row], grid_events);
        if (last >= 0 && d->time.idx == idx && gcTick[row] < maxTick) // nothing happened since
        {
            memcpy(gcCell + (size_t)row * 128, gcCell + (size_t)last * 128, 128 * sizeof(GridCell));
            memcpy(gcSlot + (size_t)row * 128, gcSlot + (size_t)last * 128, 128 * sizeof(GridSlots));
            last = row;
        }
        else
            last = col_write(d, row, before) ? -1 : row;
        gcNotes[row] = d->notes;
    }
}

#define GRID_AT(c) ((c) % gcW)
// ---- many events by several threads ----------------------------------------------------------------------------------------
// the events are cut in parts of about as many bytes. a quick pass finds what each part starts, and how much it ends of what was there before.
// those are put one after the other, then it is known what sounds at the start of every part and at the end, and all parts that have columns
// can write them at once. it is the same as if one had done it
#ifndef GRID_PART
#define GRID_PART (256 << 10) // bytes of events that are worth a thread
#endif
#ifndef GRID_SHARE
#define GRID_SHARE (2 << 20)  // and to share them at all
#endif

static inline __attribute__((always_inline)) void early_events(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick) { slot_events(d, p, end, track, tick, 1); }

// how many notes of the slots [from, to) sound where every part starts (held), and how many of those are left after it (extra). after that all of it is in
// the held of the first part
static void parts_slots(Decoder** part, int parts, size_t from, size_t to)
{
    uint32_t* const all = part[0]->held;
    for (int i = 1; i < parts; i++)
    {
        uint32_t *const held = part[i]->held, *const extra = part[i]->extra;
        for (size_t s = from; s < to; s++)
        {
            const uint32_t before = all[s], left = before - MIN(before, extra[s]);
            all[s] = left + held[s];
            held[s] = before;
            extra[s] = left;
        }
    }
}

typedef struct
{
    Decoder* part[GRID_THREADS];
    int64_t at[GRID_THREADS + 1];   // where every part starts in the events. a tick can be in more than one
    int col[GRID_THREADS + 1];      // its first column. it has the ones that end in it
    int64_t upto, before;           // before: the tick of the column before the first
    int row, parts;
} PartsWork;

// where a part can start at or after off: at the next track, or tick
static int64_t part_start(int64_t off)
{
    if (trackGroups.count == 0) return Timing_OffsetAt(Timing_FindTick(tick_before(off)));
    TrackCursor c;
    tg_seek(&c, &trackGroups, off);
    return c.end;
}

static void part_seek(Decoder* d, int64_t at)
{
    walk_seek(d, tick_before(at));
    d->at = at;
    if (trackGroups.count > 0) tg_seek(&d->group, &trackGroups, at);
}

#define PART_OPEN (GRID_OPEN / 2)
static int parts_newest(GridOpen* l, int n, GridOpen o) // o was the last one of the list, it is not in there anymore when it has ended
{
    if (o.place == 0 || (n > 0 && !memcmp(&l[n - 1], &o, sizeof(o)))) return n;
    l[n] = o;
    return n + 1;
}

// gives every part that has columns what sounds of a key when it starts, and the first one what sounds after the last. the first one has what sounds at the end of
// its part, the others what the quick pass found. of too many the oldest go
static void parts_connect(const PartsWork* w, uint32_t key)
{
    Decoder* const all = w->part[0];
    GridOpen lists[2][PART_OPEN + GRID_OPEN], *next = lists[1];
    int n = MIN(all->count[key], PART_OPEN);
    const GridOpen* now = all->open[key] + all->count[key] - n;
    GridOpen newest = all->newest[key]; // a column can start in one part and end in the next one
    for (int i = 1; i < w->parts; i++)
    {
        Decoder* d = w->part[i];
        const uint32_t* left = d->extra;
        int m = 0;
        for (int k = 0; k < n; k++)
        {
            next[m] = now[k];
            m += now[k].place >> 8 <= left[now[k].slot];
        }
        const GridOpen* own = d->open[key];
        for (int k = 0; k < d->count[key]; k++)
        {
            next[m] = own[k];
            next[m++].place += left[own[k].slot] << 8;
        }
        if (w->col[i + 1] > w->col[i])
        {
            memcpy(d->open[key], now, (size_t)n * sizeof(GridOpen));
            d->count[key] = parts_newest(d->open[key], n, newest);
            d->full[key] = go_full(n);
        }
        if (d->newest[key].place)
        {
            newest = d->newest[key];
            newest.place += left[newest.slot] << 8;
        }
        n = MIN(m, PART_OPEN);
        now = next + m - n;
        next = lists[i & 1 ? 0 : 1];
    }
    memmove(all->open[key], now, (size_t)n * sizeof(GridOpen));
    all->count[key] = parts_newest(all->open[key], n, newest);
    all->full[key] = go_full(n);
}

static void parts_find(void* ctx, int i, int parts)
{
    (void)parts;
    const PartsWork* w = ctx;
    Decoder* d = w->part[i];
    if (i == 0) // what sounds is known here
    {
        decode_columns(d, w->row, w->col[1], w->before);
        walk_until(d, w->upto, w->at[1], grid_events);
    }
    else
    {
        grid_silence(d);
        if (d->extra) memset(d->extra, 0, (size_t)d->blocks * 128 * sizeof(uint32_t));
        d->notes = 0;
        part_seek(d, w->at[i]);
        walk_until(d, w->upto, w->at[i + 1], early_events);
    }
    for (uint32_t k = 0; k < 128; k++)
    {
        d->newest[k] = d->count[k] > 0 ? d->open[k][d->count[k] - 1] : (GridOpen){0};
        go_clean(d, k);
    }
}

static void parts_count(void* ctx, int i, int parts)
{
    PartsWork* w = ctx;
    parts_slots(w->part, w->parts, (size_t)parallel_from(gkBlocks, i, parts) * 128, (size_t)parallel_from(gkBlocks, i + 1, parts) * 128);
}

static void parts_join(void* ctx, int i, int parts)
{
    PartsWork* w = ctx;
    for (int64_t key = parallel_from(128, i, parts); key < parallel_from(128, i + 1, parts); key++) parts_connect(w, (uint32_t)key);
}

static void parts_decode(void* ctx, int i, int parts)
{
    (void)parts;
    const PartsWork* w = ctx;
    const int n = w->col[i + 1] - w->col[i];
    if (i == 0 || n == 0) return; // that is done
    part_seek(w->part[i], w->at[i]);
    decode_columns(w->part[i], GRID_AT(w->row + w->col[i]), n, w->col[i] ? gcTick[GRID_AT(w->row + w->col[i] - 1)] : w->before);
}

static int sweep_parallel(Decoder* d, int64_t upto, int row, int n, int64_t before)
{
    const int64_t from = d->time.off, bytes = offset_after(upto) - from;
    const int most = (int)MIN(sweep_threads(), bytes / GRID_PART);
    if (bytes < GRID_SHARE || most < 3) return 0;
    PartsWork w = {.part = {d}, .upto = upto, .before = before, .row = row};
    int parts = 1;
    w.at[0] = from;
    for (int i = 1; i < most; i++)
    {
        const int64_t at = part_start(from + bytes / most * i);
        if (at > w.at[parts - 1] && at < from + bytes) w.at[parts++] = at; // a track can have more than a part
    }
    if (parts < 3) return 0;
    w.parts = parts;
    w.at[parts] = from + bytes;
    w.col[parts] = n;
    for (int i = 1; i < parts; i++)
    {
        int lo = w.col[i - 1], hi = n;
        while (lo < hi)
        {
            const int mid = (lo + hi) / 2;
            if (offset_after(gcTick[GRID_AT(row + mid)]) <= w.at[i]) lo = mid + 1; else hi = mid;
        }
        w.col[i] = lo;
        if (!gridHelp[i]) gridHelp[i] = (Decoder*)calloc(1, sizeof(Decoder));
        if (!gridHelp[i]) grid_oom();
        w.part[i] = gridHelp[i];
    }
    if (trackAmount > gkTracks) gk_tracks((uint32_t)trackAmount - 1); // not while the threads run
    parallel_run(parts, parts_find, &w);
    const TimingCursor time = w.part[parts - 1]->time;
    const TrackCursor group = w.part[parts - 1]->group;
    for (int i = 0; i < parts; i++) gk_room(w.part[i], gkBlocks);
    parallel_run(parts, parts_count, &w);
    parallel_run(parts, parts_join, &w);
    for (int i = 1; i < parts; i++)
    {
        const uint64_t notes = w.part[i]->notes;
        w.part[i]->notes = d->notes;
        d->notes += notes;
    }
    if (w.col[1] < n) parallel_run(parts, parts_decode, &w);
    d->at = 0;
    d->time = time;
    d->group = group;
    return 1;
}

// d goes on with all events up to tick upto, and writes the n columns from row on on the way (gcTick says which they are, none is after upto). before: the tick of the
// column before those
static void sweep(Decoder* d, int64_t upto, int row, int n, int64_t before)
{
    if (sweep_parallel(d, upto, row, n, before)) return;
    decode_columns(d, row, n, before);
    walk_to(d, upto, grid_events);
}

#include "backwards.h"
#endif

