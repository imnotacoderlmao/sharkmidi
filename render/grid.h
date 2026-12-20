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
    uint8_t color;      // the palette has room for 16 tracks, the ones after that repeat colours
    uint8_t last, src;  // bent notes: the key of the last note, and the one CC 84 named for the next. 0xFF is none
} GridBlock;
static GridKey* gkKeys;
static GridBlock* gkInfo;
static uint32_t gkBlocks, gkBlockCap;
static int32_t* gkChan;         // track << 4 | channel to its block, -1: none yet
static int64_t gkTracks;

// per key the notes that started, oldest first. nothing is taken out when a note ends: an entry is good as long as its slot still
// has the same start and a count, and that is only looked at when a column is written
#define GRID_OPEN 256
typedef struct { uint32_t slot, start; } GridOpen;
static GridOpen goList[128][GRID_OPEN];
static int32_t goCount[128];

static inline int go_alive(GridOpen o) { return gkKeys[o.slot].start == o.start && KEY_SOUNDS(gkKeys[o.slot]); }

// takes the ended ones out
static int go_clean(uint32_t key)
{
    GridOpen* l = goList[key];
    int n = 0;
    for (int i = 0; i < goCount[key]; i++)
        if (go_alive(l[i])) l[n++] = l[i];
    return goCount[key] = n;
}

// a full list: if all of them still sound the older half goes
static void __attribute__((noinline)) go_compact(uint32_t key)
{
    const int n = go_clean(key), half = GRID_OPEN / 2;
    if (n <= half) return;
    memmove(goList[key], goList[key] + n - half, half * sizeof(GridOpen));
    goCount[key] = half;
}

static inline void go_push(uint32_t key, uint32_t slot, uint32_t start)
{
    if (UNLIKELY(goCount[key] == GRID_OPEN)) go_compact(key);
    goList[key][goCount[key]++] = (GridOpen){slot, start};
}

static int32_t __attribute__((noinline)) gk_alloc(uint32_t track, uint32_t channel)
{
    if (gkBlocks == gkBlockCap)
    {
        gkBlockCap = gkBlockCap ? gkBlockCap * 2 : 256;
        gkKeys = (GridKey*)realloc(gkKeys, (size_t)gkBlockCap * 128 * sizeof(GridKey));
        gkInfo = (GridBlock*)realloc(gkInfo, gkBlockCap * sizeof(GridBlock));
        if (!gkKeys || !gkInfo) grid_oom();
    }
    memset(gkKeys + (size_t)gkBlocks * 128, 0, 128 * sizeof(GridKey));
    gkInfo[gkBlocks] = (GridBlock){(uint8_t)(((track & 15) << 4) | channel), 0xFF, 0xFF};
    return gkChan[((int64_t)track << 4) | channel] = (int32_t)gkBlocks++;
}

static void __attribute__((noinline)) gk_tracks(uint32_t track)
{
    int64_t n = gkTracks ? gkTracks : 16;
    while (n <= (int64_t)track) n *= 2;
    gkChan = (int32_t*)realloc(gkChan, (size_t)n * 16 * sizeof(int32_t));
    if (!gkChan) grid_oom();
    for (int64_t i = gkTracks * 16; i < n * 16; i++)
        gkChan[i] = -1;
    gkTracks = n;
}

// the block of a (track, channel), made when it is not there yet
static inline uint32_t gk_block(uint32_t track, uint32_t channel)
{
    if (UNLIKELY(track >= (uint64_t)gkTracks)) gk_tracks(track);
    const int32_t b = gkChan[((int64_t)track << 4) | channel];
    return (uint32_t)(UNLIKELY(b < 0) ? gk_alloc(track, channel) : b);
}

// nothing sounds
static void grid_silence(void)
{
    if (gkKeys) memset(gkKeys, 0, (size_t)gkBlocks * 128 * sizeof(GridKey));
    memset(goCount, 0, sizeof(goCount));
}

// the file is gone, the next one has other tracks
static void grid_forget(void)
{
    free(gkKeys);
    free(gkInfo);
    free(gkChan);
    gkKeys = NULL;
    gkInfo = NULL;
    gkChan = NULL;
    gkBlocks = gkBlockCap = 0;
    gkTracks = 0;
    memset(goCount, 0, sizeof(goCount));
}

// ---- the walk over the events --------------------------------------------------------------------------------------------
// where in the events the decoder is, it goes on from there in the next frame
static EvReader walkReader;
static TimingCursor walkTime;     // the next tick group
static int64_t walkRun, walkRunEnd; // the run of the track index that is next, and where it ends

static void walk_seek(int64_t tick)
{
    Timing_Seek(&walkTime, Timing_FindTick(tick));
    walkRun = walkRunEnd = 0;
    if (trackGroups.count > 0 && walkTime.idx < activetickcount)
    {
        int64_t start;
        walkRun = tg_find(&trackGroups, walkTime.off, &start);
        walkRunEnd = start + trackGroups.runs[walkRun];
    }
}

// gives fn the events up to and with tick upto, those of one track at one tick at a time. without a track index all are of track 0
typedef void (*EventsFn)(const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick);
static inline __attribute__((always_inline)) void walk_to(int64_t upto, EventsFn fn)
{
    while (walkTime.tick <= upto && walkTime.idx < activetickcount)
    {
        const uint32_t tick = (uint32_t)walkTime.tick;
        int64_t at = walkTime.off;
        Timing_Next(&walkTime);
        const int64_t end = walkTime.off;
        const uint8_t* base = ev_base(&walkReader, at, end);
        if (trackGroups.count == 0)
        {
            fn(base + at, base + end, 0, tick);
            continue;
        }
        while (at < end) // a run of the index is of one tick, so the runs of the tick fill it exactly
        {
            fn(base + at, base + walkRunEnd, trackGroups.tracks[walkRun], tick);
            at = walkRunEnd;
            if (++walkRun < trackGroups.count) walkRunEnd += trackGroups.runs[walkRun];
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
static uint64_t gridNotes;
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

static inline void cell_note(GridCell* cell, GridSlots* slot, int i, GridOpen o, float part)
{
    cell->id[i] = ((uint32_t)gkInfo[o.slot >> 7].color << 24) | (o.start % GRID_TICKS + 1);
    cell->part[i] = (uint8_t)(part * 255.0f + 0.5f);
    cell->velocity[i] = (uint8_t)KEY_VELOCITY(gkKeys[o.slot]);
    slot->of[i] = o.slot;
}

// a cell with transparency: the first n notes of the key over each other, the newest on top. a note lets through what its velocity leaves
static void cell_blend(GridCell* cell, GridSlots* slot, uint32_t key, int n)
{
    float sum[3] = {0}, through = 1.0f, best[2] = {0};
    GridOpen note[2] = {{0, 0}, {0, 0}};
    for (int i = n - 1; i >= 0 && through > 1.0f / 256.0f; i--)
    {
        const GridOpen o = goList[key][i];
        if (!go_alive(o)) continue;
        const float part = through * (float)(KEY_VELOCITY(gkKeys[o.slot]) + 1) / 128.0f;
        const uint8_t* c = gridPalette[gkInfo[o.slot >> 7].color];
        for (int k = 0; k < 3; k++) sum[k] += part * (float)c[k];
        through -= part;
        if (part > best[0]) { best[1] = best[0]; note[1] = note[0]; best[0] = part; note[0] = o; }
        else if (part > best[1]) { best[1] = part; note[1] = o; }
    }
    for (int k = 0; k < 3; k++) cell->color[k] = (uint8_t)(sum[k] + 0.5f);
    for (int i = 0; i < 2; i++)
        if (best[i] > 0.0f) cell_note(cell, slot, i, note[i], best[i]);
}

static void col_write(int row, int64_t tick)
{
    GridCell* cell = gcCell + (size_t)row * 128;
    GridSlots* slot = gcSlot + (size_t)row * 128;
    for (int k = 0; k < 128; k++)
    {
        int n = goCount[k];
        while (n > 0 && !go_alive(goList[k][n - 1])) n--; // the ended ones on top are of no use anymore
        goCount[k] = n;
        cell[k] = (GridCell){0};
        if (n == 0 || tick >= maxTick) continue;
        if (gridTransparency)
        {
            if (n > 16) n = go_clean((uint32_t)k); // all of them are looked at
            cell_blend(&cell[k], &slot[k], (uint32_t)k, n);
            continue;
        }
        const GridOpen o = goList[k][n - 1];
        cell_note(&cell[k], &slot[k], 0, o, 1.0f);
        memcpy(cell[k].color, gridPalette[cell[k].id[0] >> 24], 3);
    }
}

// the events of one track at one tick
static inline __attribute__((always_inline)) void grid_events(const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick)
{
    while (p < end)
    {
        const uint32_t st = p[0], velocity = p[1];
        p += 2;
        uint8_t b;
        if ((st & 0xF0) == 0x90)
        {
            const uint32_t block = gk_block(track, st & 0x0F);
            GridKey* keys = gkKeys + (size_t)block * 128;
            uint64_t started = 0;
            do {
                b = *p++;
                const uint32_t key = b & 0x7F;
                const uint32_t held = keys[key].held;
                keys[key].held = held + KEY_ONE;
#ifndef DONT_OVERLAP_REMOVE
                if (held >= KEY_ONE) continue; // a note on of a key that sounds already is not a note
#endif
                started++;
                keys[key] = (GridKey){tick, ((held & ~0xFFu) + KEY_ONE) | velocity};
                go_push(key, block * 128 + key, tick);
            } while (!(b & 0x80));
            gridNotes += started;
        }
        else if ((st & 0xF0) == 0x80)
        {
            const uint32_t block = gk_block(track, st & 0x0F); // first: it can move gkKeys
            GridKey* keys = gkKeys + (size_t)block * 128;
            do {
                b = *p++;
                const uint32_t held = keys[b & 0x7F].held;
                keys[b & 0x7F].held = held - (held >= KEY_ONE ? KEY_ONE : 0);
            } while (!(b & 0x80));
        }
        else
            while (!(*p++ & 0x80)) {}
    }
}

// goes on with the events up to the tick of the last of the n columns from row on (gcTick says which they are) and writes them
static void grid_decode(int row, int n)
{
    int last = -1; // the column before, when this call wrote it
    for (; n > 0; n--, last = row, row = row + 1 == gcW ? 0 : row + 1)
    {
        const int64_t before = walkTime.idx;
        walk_to(gcTick[row], grid_events);
        if (last >= 0 && walkTime.idx == before && gcTick[row] < maxTick) // nothing happened since
        {
            memcpy(gcCell + (size_t)row * 128, gcCell + (size_t)last * 128, 128 * sizeof(GridCell));
            memcpy(gcSlot + (size_t)row * 128, gcSlot + (size_t)last * 128, 128 * sizeof(GridSlots));
        }
        else
            col_write(row, gcTick[row]);
        gcNotes[row] = gridNotes;
    }
}
#endif
