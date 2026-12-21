#ifndef grid_hdr
#define grid_hdr
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../misc/util.h"
#include "../parse/midistorage.h"
// the picture of notes that are all in their own rows (no pitch bend) is 128 lanes, and a lane shows one colour in every column of
// pixels. so the picture is a grid of columns x 128 cells, and this is the decoder that makes it straight from the events, a
// column at a time. it keeps no notes: a note that does not sound in the middle of any column leaves no trace, which in a dense
// file is nearly all of them. (the GPU side is in renderer.c, grid_render)
#define GRID_TICKS 0xFFFFFF

static void grid_oom(void)
{
    fprintf(stderr, "out of memory for the notes on the screen\n");
    exit(1);
}

// ---- what sounds ---------------------------------------------------------------------------------------------------------
// per (track, channel) that plays a block of 128 keys. its number * 128 + the key is the slot of a key. bent notes (renderer.c)
// use the blocks too, only one of the two is at work at a time
typedef struct
{
    uint32_t start;     // the tick the note started. bent notes: its number
    uint32_t held;      // note ons without a note off, times KEY_ONE (the note ends with the last of them), and below that its velocity
} GridKey;
#define KEY_ONE 256u
#define KEY_SOUNDS(k) ((k).held >= KEY_ONE)
#define KEY_VELOCITY(k) ((k).held & 0x7F)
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
#define GRID_OPEN 256
typedef struct { uint32_t slot, start; } GridOpen;
typedef struct
{
    GridKey* keys;
    uint32_t* ended;            // only for net_events: note offs of a key that did not sound
    uint32_t blocks, cap;       // blocks it has keys for
    TimingCursor time;          // the next tick group
    TrackCursor group;          // the entry of the track index that is next
    EvReader reader;
    uint64_t notes;             // notes started
    // per key the notes that started, oldest first. nothing is taken out when a note ends: an entry is good as long as its slot
    // still has the same start and a count, and that is only looked at when a column is written
    int32_t count[128];
    GridOpen open[128][GRID_OPEN];
} Decoder;
static Decoder grid;

static inline int go_alive(const Decoder* d, GridOpen o) { return d->keys[o.slot].start == o.start && KEY_SOUNDS(d->keys[o.slot]); }

// takes the ended ones out
static int go_clean(Decoder* d, uint32_t key)
{
    GridOpen* l = d->open[key];
    int n = 0;
    for (int i = 0; i < d->count[key]; i++)
        if (go_alive(d, l[i])) l[n++] = l[i];
    return d->count[key] = n;
}

// a full list: if all of them still sound the older half goes
static void __attribute__((noinline)) go_compact(Decoder* d, uint32_t key)
{
    const int n = go_clean(d, key), half = GRID_OPEN / 2;
    if (n <= half) return;
    memmove(d->open[key], d->open[key] + n - half, half * sizeof(GridOpen));
    d->count[key] = half;
}

static inline void go_push(Decoder* d, uint32_t key, uint32_t slot, uint32_t start)
{
    if (UNLIKELY(d->count[key] == GRID_OPEN)) go_compact(d, key);
    d->open[key][d->count[key]++] = (GridOpen){slot, start};
}

// room for the keys of all blocks there are
static void gk_room(Decoder* d, uint32_t blocks)
{
    if (blocks > d->cap)
    {
        if (!d->cap) d->cap = 256;
        while (d->cap < blocks) d->cap *= 2;
        d->keys = (GridKey*)realloc(d->keys, (size_t)d->cap * 128 * sizeof(GridKey));
        d->ended = (uint32_t*)realloc(d->ended, (size_t)d->cap * 128 * sizeof(uint32_t));
        if (!d->keys || !d->ended) grid_oom();
    }
    if (blocks <= d->blocks) return;
    memset(d->keys + (size_t)d->blocks * 128, 0, (size_t)(blocks - d->blocks) * 128 * sizeof(GridKey));
    memset(d->ended + (size_t)d->blocks * 128, 0, (size_t)(blocks - d->blocks) * 128 * sizeof(uint32_t));
    d->blocks = blocks;
}

static uint32_t __attribute__((noinline)) gk_alloc(Decoder* d, uint32_t track, uint32_t channel)
{
    int32_t b;
    uint32_t blocks;
#ifdef _OPENMP
    #pragma omp critical(gk_blocks)
#endif
    {
        int32_t* at = &gkChan[((int64_t)track << 4) | channel];
        if (*at < 0)
        {
            gkInfo[gkBlocks] = (GridBlock){track << 4 | channel, (uint8_t)(((track & 15) << 4) | channel), 0xFF, 0xFF};
            __atomic_store_n(at, (int32_t)gkBlocks++, __ATOMIC_RELEASE);
        }
        b = *at;
        blocks = gkBlocks;
    }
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

// the block of a (track, channel), made when it is not there yet. it can move d->keys
static inline uint32_t gk_block(Decoder* d, uint32_t track, uint32_t channel)
{
    if (UNLIKELY(track >= (uint64_t)gkTracks)) gk_tracks(track);
    const uint32_t b = (uint32_t)__atomic_load_n(&gkChan[((int64_t)track << 4) | channel], __ATOMIC_ACQUIRE);
    return UNLIKELY(b >= d->blocks) ? gk_alloc(d, track, channel) : b; // -1 is a big number too
}

// nothing sounds
static void grid_silence(Decoder* d)
{
    if (d->keys) memset(d->keys, 0, (size_t)d->blocks * 128 * sizeof(GridKey));
    memset(d->count, 0, sizeof(d->count));
}

static void decoder_free(Decoder* d)
{
    free(d->keys);
    free(d->ended);
    d->keys = NULL;
    d->ended = NULL;
    d->blocks = d->cap = 0;
    memset(d->count, 0, sizeof(d->count));
}

// the decoders of the other threads, see decode_parallel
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

// ---- the walk over the events --------------------------------------------------------------------------------------------
static void walk_seek(Decoder* d, int64_t tick)
{
    Timing_Seek(&d->time, Timing_FindTick(tick));
    if (trackGroups.count > 0 && d->time.idx < activetickcount) tg_seek(&d->group, &trackGroups, d->time.off);
}

// at millions of ticks per second a frame is many views after the one before, and nearly all events are between the two. they are not
// looked at then: the decoder starts again with silence, some bytes of events before the view. a note that started before that and
// still sounds is not seen, so a single jump (a seek) looks back further than when every frame is one
#ifndef JUMP_BYTES
#define JUMP_BYTES (4 << 20)
#define JUMP_BYTES_AGAIN (64 << 10)
#endif
static int walkJumps; // the frame before was all new too

// for a view that starts at tick, after all that d has seen: the tick to start again at, -1 when it is as good to just go on
static int64_t walk_jump(const Decoder* d, int64_t tick)
{
    const int64_t from = Timing_OffsetAt(Timing_FindTick(tick)) - (walkJumps ? JUMP_BYTES_AGAIN : JUMP_BYTES);
    walkJumps = 1;
    if (d->time.off >= from) return -1;
    int64_t lo = 0, hi = tmBlocks; // the last block that starts at or before from
    while (hi - lo > 1)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        if (tmAnchorOff[mid] <= from) lo = mid; else hi = mid;
    }
    TimingCursor c;
    Timing_Seek(&c, lo << TIMING_BLOCK_SHIFT);
    while (c.off < from) Timing_Next(&c);
    return MIN(c.tick, tick);
}

// gives fn the events up to and with tick upto, those of one track at one tick at a time. without a track index all are of track 0
typedef void (*EventsFn)(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick);
static inline __attribute__((always_inline)) void walk_to(Decoder* d, int64_t upto, EventsFn fn)
{
    while (d->time.tick <= upto && d->time.idx < activetickcount)
    {
        const uint32_t tick = (uint32_t)d->time.tick;
        int64_t at = d->time.off;
        Timing_Next(&d->time);
        const int64_t end = d->time.off;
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

// ---- the columns --------------------------------------------------------------------------------------------------------
// a ring of gcW columns, the same as the texture has. a column shows what sounds at its tick, the last one before its middle
typedef struct
{
    // the two notes that are seen most, without transparency it is only the one on top. they can be lit, and are found again after a
    // zoom: colour index << 24 | start tick (modulo GRID_TICKS, plus one), 0 is none
    uint32_t id[2];
    uint8_t color[4];   // what the lane looks like (the last byte is spare)
    uint8_t part[2];    // how much of the colour is of each of the two, 255 is all
    uint8_t velocity[2];
} GridCell;
typedef struct { uint32_t of[2]; } GridSlots;
static int gcW;
static GridCell* gcCell;        // 128 per column, what goes to the texture
static GridSlots* gcSlot;       // the slots of the notes of every cell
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

static inline void cell_note(const Decoder* d, GridCell* cell, GridSlots* slot, int i, GridOpen o, float part)
{
    cell->id[i] = ((uint32_t)gkInfo[o.slot >> 7].color << 24) | (o.start % GRID_TICKS + 1);
    cell->part[i] = (uint8_t)(part * 255.0f + 0.5f);
    cell->velocity[i] = (uint8_t)KEY_VELOCITY(d->keys[o.slot]);
    slot->of[i] = o.slot;
}

// a cell with transparency: the first n notes of the key over each other, the newest on top. a note lets through what its velocity leaves
static void cell_blend(const Decoder* d, GridCell* cell, GridSlots* slot, uint32_t key, int n)
{
    float sum[3] = {0}, through = 1.0f, best[2] = {0};
    GridOpen note[2] = {{0, 0}, {0, 0}};
    for (int i = n - 1; i >= 0 && through > 1.0f / 256.0f; i--)
    {
        const GridOpen o = d->open[key][i];
        if (!go_alive(d, o)) continue;
        const float part = through * (float)(KEY_VELOCITY(d->keys[o.slot]) + 1) / 128.0f;
        const uint8_t* c = gridPalette[gkInfo[o.slot >> 7].color];
        for (int k = 0; k < 3; k++) sum[k] += part * (float)c[k];
        through -= part;
        if (part > best[0]) { best[1] = best[0]; note[1] = note[0]; best[0] = part; note[0] = o; }
        else if (part > best[1]) { best[1] = part; note[1] = o; }
    }
    for (int k = 0; k < 3; k++) cell->color[k] = (uint8_t)(sum[k] + 0.5f);
    for (int i = 0; i < 2; i++)
        if (best[i] > 0.0f) cell_note(d, cell, slot, i, note[i], best[i]);
}

static void col_write(Decoder* d, int row, int64_t tick)
{
    GridCell* cell = gcCell + (size_t)row * 128;
    GridSlots* slot = gcSlot + (size_t)row * 128;
    for (int k = 0; k < 128; k++)
    {
        int n = d->count[k];
        while (n > 0 && !go_alive(d, d->open[k][n - 1])) n--; // the ended ones on top are of no use anymore
        d->count[k] = n;
        cell[k] = (GridCell){0};
        if (n == 0 || tick >= maxTick) continue;
        if (gridTransparency)
        {
            if (n > 16) n = go_clean(d, (uint32_t)k); // all of them are looked at
            cell_blend(d, &cell[k], &slot[k], (uint32_t)k, n);
            continue;
        }
        const GridOpen o = d->open[k][n - 1];
        cell_note(d, &cell[k], &slot[k], 0, o, 1.0f);
        memcpy(cell[k].color, gridPalette[cell[k].id[0] >> 24], 3);
    }
}

// the events of one track at one tick
static inline __attribute__((always_inline)) void grid_events(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick)
{
    while (p < end)
    {
        uint32_t st, velocity;
        p = ev_head(p, &st, &velocity);
        if ((st & 0xF0) == 0x90)
        {
            const uint32_t block = gk_block(d, track, st & 0x0F);
            GridKey* keys = d->keys + (size_t)block * 128;
            uint64_t started = 0;
            do {
                const uint32_t key = *p++;
                const uint32_t held = keys[key].held;
                keys[key].held = held + KEY_ONE;
#ifndef DONT_OVERLAP_REMOVE
                if (held >= KEY_ONE) continue; // a note on of a key that sounds already is not a note
#endif
                started++;
#ifdef DONT_OVERLAP_REMOVE
                const int again = held && keys[key].start == tick; // the same note once more, it is in the list
#else
                const int again = 0;
#endif
                keys[key] = (GridKey){tick, ((held & ~0xFFu) + KEY_ONE) | velocity};
                if (!again) go_push(d, key, block * 128 + key, tick);
            } while (!(*p & 0x80));
            d->notes += started;
        }
        else if ((st & 0xF0) == 0x80)
        {
            const uint32_t block = gk_block(d, track, st & 0x0F); // first: it can move them
            GridKey* keys = d->keys + (size_t)block * 128;
            do {
                const uint32_t key = *p++, held = keys[key].held;
                keys[key].held = held - (held >= KEY_ONE ? KEY_ONE : 0);
            } while (!(*p & 0x80));
        }
        else
            do p++; while (!(*p & 0x80));
    }
}

// goes on with the events up to the tick of the last of the n columns from row on (gcTick says which they are) and writes them
static void decode_columns(Decoder* d, int row, int n)
{
    int last = -1; // the column before, when this call wrote it
    for (; n > 0; n--, last = row, row = row + 1 == gcW ? 0 : row + 1)
    {
        const int64_t before = d->time.idx;
        walk_to(d, gcTick[row], grid_events);
        if (last >= 0 && d->time.idx == before && gcTick[row] < maxTick) // nothing happened since
        {
            memcpy(gcCell + (size_t)row * 128, gcCell + (size_t)last * 128, 128 * sizeof(GridCell));
            memcpy(gcSlot + (size_t)row * 128, gcSlot + (size_t)last * 128, 128 * sizeof(GridSlots));
        }
        else
            col_write(d, row, gcTick[row]);
        gcNotes[row] = d->notes;
    }
}

#ifdef _OPENMP
#include <omp.h>
#include "../parse/parser.h"
// ---- a big view by several threads ----------------------------------------------------------------------------------------
// after a zoom or a seek all columns are new, and in a dense file that is millions of events. the columns are cut in parts of about as many
// events. what sounds at the start of a part is worked out first: a quick pass finds what each part does to every key, and those are put
// one after the other. then all parts can be decoded at once, and it is the same as if one had done it
#ifndef GRID_PART
#define GRID_PART (256 << 10) // bytes of events that are worth a thread
#endif

// only what the events do to the keys, when nothing sounds at first
static inline __attribute__((always_inline)) void net_events(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick)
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
        const uint32_t block = gk_block(d, track, st & 0x0F);
        GridKey* keys = d->keys + (size_t)block * 128;
        uint32_t* ended = d->ended + (size_t)block * 128;
        do {
            const uint32_t key = *p++, held = keys[key].held;
            if ((st & 0xF0) == 0x80)
            {
                if (held >= KEY_ONE) keys[key].held = held - KEY_ONE;
                else ended[key]++;
                continue;
            }
            keys[key].held = held + KEY_ONE;
#ifndef DONT_OVERLAP_REMOVE
            if (held >= KEY_ONE) continue;
#endif
            keys[key] = (GridKey){tick, ((held & ~0xFFu) + KEY_ONE) | velocity};
        } while (!(*p & 0x80));
    }
}

// a key that was as in says, after a part that did net to it. in's notes are ended by the note offs the part had too many. when
// those are enough the key was silent at that moment, and from there on it went as it did in the part
static inline GridKey key_after(GridKey in, GridKey net, uint32_t ended)
{
    const uint32_t left = in.held / KEY_ONE > ended ? in.held - ended * KEY_ONE : 0;
#ifdef DONT_OVERLAP_REMOVE
    if (net.held) return (GridKey){net.start, net.held + (left & ~0xFFu)}; // the newest note counts
    return (GridKey){in.start, left};
#else
    return left ? (GridKey){in.start, left + (net.held & ~0xFFu)} : net;
#endif
}

// the lists of the notes that sound, from the keys. notes of the same tick are in the order of their tracks, as in the events
static void open_from_keys(Decoder* d)
{
    memset(d->count, 0, sizeof(d->count));
    for (uint32_t slot = 0; slot < d->blocks * 128; slot++)
    {
        if (!KEY_SOUNDS(d->keys[slot])) continue;
        GridOpen* l = d->open[slot & 127];
        int* n = &d->count[slot & 127];
        const uint32_t start = d->keys[slot].start, channel = gkInfo[slot >> 7].channel;
        int at = *n;
        while (at > 0 && (l[at - 1].start > start || (l[at - 1].start == start && gkInfo[l[at - 1].slot >> 7].channel > channel))) at--;
        if (*n == GRID_OPEN / 2) // the oldest goes
        {
            if (at == 0) continue;
            at--;
            memmove(l, l + 1, (size_t)at * sizeof(GridOpen));
        }
        else
        {
            memmove(l + at + 1, l + at, (size_t)(*n - at) * sizeof(GridOpen));
            ++*n;
        }
        l[at] = (GridOpen){slot, start};
    }
}

static inline int64_t offset_after(int64_t tick) { return Timing_OffsetAt(Timing_FindTick(tick + 1)); }
#define GRID_AT(c) ((row + (c)) % gcW)

static int decode_parallel(int row, int n)
{
    const int64_t from = grid.time.off, bytes = offset_after(gcTick[GRID_AT(n - 1)]) - from;
    int parts = (int)MIN(MIN(omp_get_max_threads(), GRID_THREADS), bytes / GRID_PART);
    if (parts < 3 || gkBlocks > 4096) return 0; // every thread has all the keys
    int first[GRID_THREADS + 1] = {0};
    first[parts] = n;
    for (int i = 1; i < parts; i++)
    {
        int lo = first[i - 1] + 1, hi = n - 1; // the first column that is at or after the cut
        while (lo < hi)
        {
            const int mid = (lo + hi) / 2;
            if (offset_after(gcTick[GRID_AT(mid - 1)]) - from < bytes * i / parts) lo = mid + 1; else hi = mid;
        }
        if (lo >= n) return 0;
        first[i] = lo;
    }
    if (trackAmount > gkTracks) gk_tracks((uint32_t)trackAmount - 1); // not while the threads run
    Decoder* part[GRID_THREADS] = {&grid};
    for (int i = 1; i < parts; i++)
    {
        if (!gridHelp[i]) gridHelp[i] = (Decoder*)calloc(1, sizeof(Decoder));
        if (!gridHelp[i]) grid_oom();
        part[i] = gridHelp[i];
    }

    #pragma omp parallel for schedule(static, 1) num_threads(parts)
    for (int i = 0; i < parts - 1; i++) // of the last one it is not needed
    {
        Decoder* d = part[i];
        if (i == 0) { decode_columns(d, row, first[1]); continue; } // what sounds is known here
        if (d->keys) memset(d->keys, 0, (size_t)d->blocks * 128 * sizeof(GridKey));
        if (d->ended) memset(d->ended, 0, (size_t)d->blocks * 128 * sizeof(uint32_t));
        walk_seek(d, gcTick[GRID_AT(first[i] - 1)] + 1);
        walk_to(d, gcTick[GRID_AT(first[i + 1] - 1)], net_events);
    }
    for (int i = 0; i < parts; i++) gk_room(part[i], gkBlocks);
    #pragma omp parallel for schedule(static) num_threads(parts)
    for (uint32_t b = 0; b < gkBlocks; b++)
        for (uint32_t slot = b * 128; slot < (b + 1) * 128; slot++)
        {
            GridKey k = grid.keys[slot];
            for (int i = 1; i < parts; i++)
            {
                const GridKey net = part[i]->keys[slot];
                part[i]->keys[slot] = k;
                k = key_after(k, net, part[i]->ended[slot]);
            }
        }
    #pragma omp parallel for schedule(static, 1) num_threads(parts)
    for (int i = 1; i < parts; i++)
    {
        Decoder* d = part[i];
        open_from_keys(d);
        d->notes = 0;
        walk_seek(d, gcTick[GRID_AT(first[i] - 1)] + 1);
        decode_columns(d, GRID_AT(first[i]), first[i + 1] - first[i]);
    }
    for (int i = 1; i < parts; i++)
    {
        for (int c = first[i]; c < first[i + 1]; c++) gcNotes[GRID_AT(c)] += grid.notes;
        grid.notes += part[i]->notes;
    }
    // it goes on from where the last one is
    Decoder* d = part[parts - 1];
    const struct { GridKey* keys; uint32_t* ended; uint32_t blocks, cap; } old = {grid.keys, grid.ended, grid.blocks, grid.cap};
    grid.keys = d->keys; grid.ended = d->ended; grid.blocks = d->blocks; grid.cap = d->cap; // the sizes too: it may have found new blocks
    d->keys = old.keys; d->ended = old.ended; d->blocks = old.blocks; d->cap = old.cap;
    memcpy(grid.count, d->count, sizeof(grid.count));
    for (int k = 0; k < 128; k++) memcpy(grid.open[k], d->open[k], (size_t)grid.count[k] * sizeof(GridOpen));
    grid.time = d->time;
    grid.group = d->group;
    return 1;
}
#endif

static void grid_decode(int row, int n)
{
#ifdef _OPENMP
    if (n >= 64 && decode_parallel(row, n)) return;
#endif
    decode_columns(&grid, row, n);
}
#endif
