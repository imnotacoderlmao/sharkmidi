#include "midistorage.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
TickGroup* timingArr = NULL;
uint8_t* tmStream = NULL;
int64_t* tmAnchorTick = NULL;
int64_t* tmAnchorOff = NULL;
uint64_t* tmAnchorPos = NULL;
int64_t tmTotalBytes = 0;
static int64_t tmBlocks = 0, tmStreamBytes = 0;
uint64_t* noteAnchor = NULL;
uint8_t* eventArr = NULL;
TrackGroupArr trackGroups = {0};
SysExEvent* sysexArr = NULL;
TempoEvent* tempoArr = NULL;
TimeSigEvent* timesigArr = NULL; 
BendEvent* bendArr = NULL;
int64_t bendCount = 0;
uint64_t totalnotes = 0;
uint32_t ppq = 480;
uint32_t tempoCount = 0;
uint32_t sysexCount = 0;
uint32_t timesigCount = 0;  
int64_t maxTick = 0, activetickcount = 0;
const char* filename = "to load a midi, drag and drop one to the window";
int filename_len = 0;

// index of the last signature that starts at or before key, in ticks or, with by_measure, in measures
static uint32_t ts_find(int64_t key, int by_measure)
{
    uint32_t lo = 0, hi = timesigCount;
    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        int64_t at = by_measure ? timesigArr[mid].measure : timesigArr[mid].tick;
        if (at <= key) lo = mid + 1; else hi = mid;
    }
    return lo ? lo - 1 : 0;
}

int64_t TimeSig_MeasureAt(int64_t tick)
{
    if (tick < 0) tick = 0;
    if (!timesigCount)
        return tick / (ppq * 4);
    const TimeSigEvent* e = &timesigArr[ts_find(tick, 0)];
    return e->measure + (tick - e->tick) / e->measure_ticks;
}

int64_t TimeSig_MeasureStart(int64_t measure)
{
    if (measure < 0) measure = 0;
    if (!timesigCount)
        return measure * (ppq * 4);
    const TimeSigEvent* e = &timesigArr[ts_find(measure, 1)];
    return e->tick + (measure - e->measure) * e->measure_ticks;
}

#ifdef ZSTD_EVENTS
#include <zstd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <stdatomic.h>
#if !defined(_WIN32) && !defined(_WIN64)
#include <sys/mman.h>
#include <unistd.h>
#endif
#ifdef _OPENMP
#include <omp.h>
#endif
#ifndef ZSTD_EVENTS_LEVEL
#define ZSTD_EVENTS_LEVEL 3
#endif
#define EV_SLACK 64                         // bytes after a window that a decoder may look at (their content does not matter)
#define EV_DEFAULT_AHEAD 16                 // blocks a refill reads when the reader does not say

unsigned ev_gen = 1;
static uint8_t** cblk = NULL;               // cblk[i]: block i compressed
static uint32_t* csize = NULL;
static int64_t nblk = 0, totalBytes = 0;
static _Atomic uint64_t compressedBytes;
static _Atomic int64_t claimBlk;            // the blocks below this are taken by a thread to compress
static _Atomic int64_t finalBlk;            // the blocks below this are written and final

int Events_Present(void) { return cblk != NULL || eventArr != NULL; }

void Events_Free(void)
{
    for (int64_t i = 0; i < nblk; i++)
        free(cblk[i]);
    free(cblk);
    free(csize);
    cblk = NULL;
    csize = NULL;
    nblk = totalBytes = 0;
    compressedBytes = 0;
    ev_gen++; // the windows of the readers are of the file that is gone
}

// compresses block i of the raw stream into cblk[i], 0 when that failed (the block is then still raw, and Events_End tries again)
static int compress_block(ZSTD_CCtx* cctx, uint8_t* tmp, size_t bound, int64_t i)
{
    int64_t off = i << EV_BLOCK_SHIFT;
    size_t len = (size_t)(totalBytes - off < EV_BLOCK ? totalBytes - off : EV_BLOCK);
    if (!tmp || !cctx) return 0;
    size_t c = ZSTD_compressCCtx(cctx, tmp, bound, eventArr + off, len, ZSTD_EVENTS_LEVEL);
    if (ZSTD_isError(c) || c == 0) return 0;
    uint8_t* keep = (uint8_t*)malloc(c);
    if (!keep) return 0;
    memcpy(keep, tmp, c);
    cblk[i] = keep;
    csize[i] = (uint32_t)c;
    atomic_fetch_add_explicit(&compressedBytes, (uint64_t)c, memory_order_relaxed);
    return 1;
}

// the parser fills eventArr (bytes long, raw) and compresses what is finished while it goes, so the raw stream never has
// to exist whole in memory:
//   Events_Begin(bytes)   before the first byte is written. 0: no memory for the block table, the stream just stays raw
//   Events_Mark(n)        every byte below n is final (any thread, any time, the largest n counts)
//   Events_Work()         compresses the blocks that are final and not taken yet, and gives their memory back. any
//                         thread can call it, whenever it has nothing better to do: the blocks are shared out one at a time
//   Events_End()          all is written: compresses the rest, frees the raw stream
int Events_Begin(int64_t bytes)
{
    if (eventArr == NULL || bytes <= 0) return 0;
    Events_Free();
    int64_t n = (bytes + EV_BLOCK - 1) >> EV_BLOCK_SHIFT;
    cblk = (uint8_t**)calloc((size_t)n, sizeof(uint8_t*));
    csize = (uint32_t*)calloc((size_t)n, sizeof(uint32_t));
    if (!cblk || !csize)
    {
        free(cblk);
        free(csize);
        cblk = NULL;
        csize = NULL;
        return 0;
    }
    nblk = n;
    totalBytes = bytes;
    atomic_store(&claimBlk, 0);
    atomic_store(&finalBlk, 0);
    atomic_store(&compressedBytes, 0);
    return 1;
}

void Events_Mark(int64_t doneBytes)
{
    if (cblk == NULL) return;
    int64_t full = doneBytes >> EV_BLOCK_SHIFT;
    if (full > nblk - 1) full = nblk - 1; // the last block is for Events_End
    int64_t cur = atomic_load(&finalBlk);
    while (full > cur && !atomic_compare_exchange_weak(&finalBlk, &cur, full)) {}
}

void Events_Work(void)
{
    if (cblk == NULL) return;
    ZSTD_CCtx* cctx = NULL;
    uint8_t* tmp = NULL;
    size_t bound = ZSTD_compressBound(EV_BLOCK);
#if !defined(_WIN32) && !defined(_WIN64) && !defined(ZSTD_EVENTS_KEEP_RAW)
    const uintptr_t pg = (uintptr_t)sysconf(_SC_PAGESIZE);
#endif
    for (;;)
    {
        int64_t b = atomic_load(&claimBlk);
        if (b >= atomic_load(&finalBlk)) break;
        if (!atomic_compare_exchange_weak(&claimBlk, &b, b + 1)) continue;
        if (!cctx) { cctx = ZSTD_createCCtx(); tmp = (uint8_t*)malloc(bound); }
        if (!compress_block(cctx, tmp, bound, b)) continue;
#if !defined(_WIN32) && !defined(_WIN64) && !defined(ZSTD_EVENTS_KEEP_RAW)
        // the raw pages of the block go back to the system. a page that is shared with the block next to it stays
        uintptr_t s = ((uintptr_t)eventArr + ((uintptr_t)b << EV_BLOCK_SHIFT) + pg - 1) & ~(pg - 1);
        uintptr_t e = ((uintptr_t)eventArr + ((uintptr_t)(b + 1) << EV_BLOCK_SHIFT)) & ~(pg - 1);
        if (e > s)
            madvise((void*)s, e - s, MADV_DONTNEED);
#endif
    }
    ZSTD_freeCCtx(cctx);
    free(tmp);
}

int Events_End(void)
{
    if (cblk == NULL) return 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    size_t bound = ZSTD_compressBound(EV_BLOCK);
    int failed = 0;
    #ifdef _OPENMP
        #pragma omp parallel
    #endif
    {
        ZSTD_CCtx* cctx = ZSTD_createCCtx();
        uint8_t* tmp = (uint8_t*)malloc(bound);
        #ifdef _OPENMP
            #pragma omp for schedule(dynamic, 4)
        #endif
        for (int64_t i = 0; i < nblk; i++)
            if (cblk[i] == NULL && !compress_block(cctx, tmp, bound, i))
                failed = 1;
        ZSTD_freeCCtx(cctx);
        free(tmp);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (failed)
    {
        fprintf(stderr, "out of memory while compressing the events\n");
        exit(1); // blocks that are done were released from the raw stream, there is nothing to go back to
    }
    uint64_t total = atomic_load(&compressedBytes);
    printf("events compressed with zstd: %lld MB -> %lld MB (%.1f%%), the last %.2f s were after the parse\n", (long long)(totalBytes >> 20), (long long)(total >> 20),
           100.0 * (double)total / (double)totalBytes, (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9);
#ifndef ZSTD_EVENTS_KEEP_RAW
    free(eventArr);
    eventArr = NULL;
#endif
    ev_gen++;
    return 1;
}

// (re)fills the window for [from, to) and returns the base. a miss that goes backwards from the window reads the blocks
// before the range, one that goes forwards the blocks after it. blocks of the old window that are wanted again stay
const uint8_t* ev_refill(EvReader* r, int64_t from, int64_t to)
{
    if (cblk == NULL) return eventArr; // the compression failed and the stream is raw
    if (r->gen != ev_gen) // another file: nothing in the window is of use
    {
        r->n = 0;
        r->begin = r->end = 0;
        r->gen = ev_gen;
    }
    if (from < 0) from = 0;
    if (to > totalBytes) to = totalBytes;
    if (to < from) to = from;
    int64_t first = from >> EV_BLOCK_SHIFT;
    if (first >= nblk) first = nblk - 1;
    int64_t last = to > from ? ((to - 1) >> EV_BLOCK_SHIFT) : first;      // last block the range touches
    if (last >= nblk) last = nblk - 1;
    int64_t need = last - first + 1;
    int64_t ahead = r->winBlocks > 0 ? r->winBlocks : EV_DEFAULT_AHEAD;
    int64_t want = need > ahead ? need : ahead;
    int64_t b0 = first;
    int64_t b1 = first + want;                                           // exclusive
    if (r->n > 0 && from < r->begin) // backwards: the range is the end of the window
    {
        b1 = last + 1;
        b0 = b1 - want;
    }
    if (b1 > nblk) b1 = nblk;
    if (b0 < 0) b0 = 0;
    int64_t n = b1 - b0;
    if (n > r->cap)
    {
        free(r->win);
        r->win = NULL;
        r->n = 0;
        r->cap = n;
        r->win = (uint8_t*)calloc((size_t)(n << EV_BLOCK_SHIFT) + EV_SLACK, 1);
        if (!r->win) { fprintf(stderr, "out of memory for the event window\n"); exit(1); }
    }
    // keep what the old window has of [b0, b1)
    int64_t k0 = b0 > r->b0 ? b0 : r->b0;
    int64_t k1 = b1 < r->b0 + r->n ? b1 : r->b0 + r->n;
    if (r->n > 0 && k1 > k0)
    {
        if (b0 != r->b0)
            memmove(r->win + ((k0 - b0) << EV_BLOCK_SHIFT), r->win + ((k0 - r->b0) << EV_BLOCK_SHIFT), (size_t)(k1 - k0) << EV_BLOCK_SHIFT);
    }
    else
        k0 = k1 = b0;
    if (!r->dctx) r->dctx = ZSTD_createDCtx();
    for (int64_t b = b0; b < b1; b++)
    {
        if (b >= k0 && b < k1) continue;
        int64_t len = totalBytes - (b << EV_BLOCK_SHIFT);
        if (len > EV_BLOCK) len = EV_BLOCK;
        size_t got = ZSTD_decompressDCtx(r->dctx, r->win + ((b - b0) << EV_BLOCK_SHIFT), (size_t)len, cblk[b], csize[b]);
        if (ZSTD_isError(got) || (int64_t)got != len)
        {
            fprintf(stderr, "event block %lld is damaged\n", (long long)b);
            exit(1);
        }
    }
    r->b0 = b0;
    r->n = n;
    r->begin = b0 << EV_BLOCK_SHIFT;
    r->end = r->begin + (n << EV_BLOCK_SHIFT);
    if (r->end > totalBytes) r->end = totalBytes;
    r->base = r->win - r->begin; // out of the allocation on purpose, only [begin, end) of it is ever used
    return r->base;
}

void ev_reader_free(EvReader* r)
{
    free(r->win);
    if (r->dctx) ZSTD_freeDCtx((ZSTD_DCtx*)r->dctx);
    memset(r, 0, sizeof(*r));
}
#endif

static inline size_t tm_len(uint64_t v)
{
    return v ? (size_t)(70 - __builtin_clzll(v)) / 7 : 1; // bits / 7, rounded up
}

static inline uint8_t* tm_put(uint8_t* p, uint64_t v)
{
    while (v >= 0x80) { *p++ = (uint8_t)(v | 0x80); v >>= 7; }
    *p++ = (uint8_t)v;
    return p;
}

void Timing_Compact(int64_t totalBytes)
{
    if (timingArr == NULL) return;
    timingArr[activetickcount] = (TickGroup){INT64_MAX, totalBytes};
    const int64_t entries = activetickcount + 1;
    const int64_t blocks = (entries + TIMING_BLOCK - 1) >> TIMING_BLOCK_SHIFT;
    tmAnchorTick = (int64_t*)malloc((size_t)blocks * sizeof(int64_t));
    tmAnchorOff = (int64_t*)malloc((size_t)blocks * sizeof(int64_t));
    tmAnchorPos = (uint64_t*)malloc(((size_t)blocks + 1) * sizeof(uint64_t));
    if (!tmAnchorTick || !tmAnchorOff || !tmAnchorPos)
    {
        // no memory for the tables: keep the groups as they are is not possible for the readers, so this is the end
        fprintf(stderr, "out of memory for the tick group tables\n");
        exit(1);
    }
    // pass 1: the size of every block (a block's varints are the ones of its groups but the first). then pass 2 writes them,
    // so the stream is allocated at its exact size and both passes can run on all threads
    #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
    #endif
    for (int64_t b = 0; b < blocks; b++)
    {
        const int64_t first = b << TIMING_BLOCK_SHIFT;
        const int64_t last = first + TIMING_BLOCK < entries ? first + TIMING_BLOCK : entries;
        tmAnchorTick[b] = timingArr[first].tick;
        tmAnchorOff[b] = timingArr[first].event_offset;
        uint64_t bytes = 0;
        for (int64_t i = first + 1; i < last; i++)
            bytes += tm_len((uint64_t)(timingArr[i].tick - timingArr[i - 1].tick)) + tm_len((uint64_t)(timingArr[i].event_offset - timingArr[i - 1].event_offset));
        tmAnchorPos[b] = bytes; // the size for now, the position below
    }
    uint64_t pos = 0;
    for (int64_t b = 0; b < blocks; b++)
    {
        const uint64_t size = tmAnchorPos[b];
        tmAnchorPos[b] = pos;
        pos += size;
    }
    tmAnchorPos[blocks] = pos;
    tmStream = (uint8_t*)malloc((size_t)pos + 16); // a decoder never reads past the last varint, the spare bytes are for safety
    if (!tmStream)
    {
        fprintf(stderr, "out of memory for the tick groups\n");
        exit(1);
    }
    #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
    #endif
    for (int64_t b = 0; b < blocks; b++)
    {
        const int64_t first = b << TIMING_BLOCK_SHIFT;
        const int64_t last = first + TIMING_BLOCK < entries ? first + TIMING_BLOCK : entries;
        uint8_t* p = tmStream + tmAnchorPos[b];
        for (int64_t i = first + 1; i < last; i++)
        {
            p = tm_put(p, (uint64_t)(timingArr[i].tick - timingArr[i - 1].tick));
            p = tm_put(p, (uint64_t)(timingArr[i].event_offset - timingArr[i - 1].event_offset));
        }
    }
    tmBlocks = blocks;
    tmStreamBytes = (int64_t)pos;
    tmTotalBytes = totalBytes;
    free(timingArr);
    timingArr = NULL;
}

void Timing_Free(void)
{
    free(timingArr);
    free(tmStream);
    free(tmAnchorTick);
    free(tmAnchorOff);
    free(tmAnchorPos);
    timingArr = NULL;
    tmStream = NULL;
    tmAnchorTick = tmAnchorOff = NULL;
    tmAnchorPos = NULL;
    tmBlocks = tmStreamBytes = tmTotalBytes = 0;
}

int Timing_Present(void) { return tmStream != NULL; }

int64_t Timing_Bytes(void)
{
    return tmStream ? tmStreamBytes + tmBlocks * (int64_t)(2 * sizeof(int64_t) + sizeof(uint64_t)) : 0;
}

void Timing_Seek(TimingCursor* c, int64_t idx)
{
    const int64_t b = idx >> TIMING_BLOCK_SHIFT;
    c->idx = b << TIMING_BLOCK_SHIFT;
    c->tick = tmAnchorTick[b];
    c->off = tmAnchorOff[b];
    c->p = tmStream + tmAnchorPos[b];
    while (c->idx < idx)
        Timing_Next(c);
}

int64_t Timing_FindTick(int64_t tick)
{
    // blocks that start before tick: everything before the last of them is before tick too, so the answer is in that
    // block or is the start of the next
    int64_t lo = 0, hi = tmBlocks;
    while (lo < hi)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        if (tmAnchorTick[mid] < tick) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return 0;
    TimingCursor c;
    Timing_Seek(&c, (lo - 1) << TIMING_BLOCK_SHIFT);
    const int64_t end = lo << TIMING_BLOCK_SHIFT; // the next block's start (or past the entries)
    while (c.tick < tick && c.idx + 1 < end && c.idx < activetickcount)
        Timing_Next(&c);
    if (c.tick >= tick) return c.idx;
    return end <= activetickcount ? end : activetickcount;
}

int64_t Timing_OffsetAt(int64_t idx)
{
    if (idx >= activetickcount) return tmTotalBytes;
    TimingCursor c;
    Timing_Seek(&c, idx);
    return c.off;
}

TickGroup* Timing_Expand(void)
{
    TickGroup* a = (TickGroup*)malloc((size_t)(activetickcount + 1) * sizeof(TickGroup));
    if (!a) return NULL;
    TimingCursor c;
    Timing_Seek(&c, 0);
    for (int64_t i = 0; i <= activetickcount; i++)
    {
        a[i] = (TickGroup){c.tick, c.off};
        if (i < activetickcount) Timing_Next(&c);
    }
    return a;
}

// for 64 bytes of the stream, a bit per byte: whether its bit 7 is set (high), and whether it would be a note on as a status (on)
#ifdef __SSE2__
#include <emmintrin.h>
static inline void byte_masks(const uint8_t* p, uint64_t* high, uint64_t* on)
{
    *high = *on = 0;
    for (int i = 0; i < 4; i++)
    {
        const __m128i x = _mm_loadu_si128((const __m128i*)(p + 16 * i));
        const __m128i is = _mm_cmpeq_epi8(_mm_and_si128(x, _mm_set1_epi8((char)0xF0)), _mm_set1_epi8((char)0x90));
        *high |= (uint64_t)(uint32_t)_mm_movemask_epi8(x) << (16 * i);
        *on |= (uint64_t)(uint32_t)_mm_movemask_epi8(is) << (16 * i);
    }
}
#else
static inline void byte_masks(const uint8_t* p, uint64_t* high, uint64_t* on)
{
    *high = *on = 0;
    for (int i = 0; i < 64; i++)
    {
        *high |= (uint64_t)(p[i] >> 7) << i;
        *on |= (uint64_t)((p[i] & 0xF0) == 0x90) << i;
    }
}
#endif

// the note ons in [p, end), which are whole runs. a run ends with a byte that has bit 7 set and starts with one, its status, and nowhere
// else are there two of those in a row. so the statuses are found 64 bytes at a time, and the notes are the bytes from
// the status of a note on to the next status that is something else, without the two header bytes of every run
static int64_t count_note_ons(const uint8_t* p, const uint8_t* end)
{
    int64_t notes = 0;
    uint64_t afterHigh = 1, inside = 0; // of the byte before: it had bit 7 set, it was in a run of note ons
    for (; p < end; p += 64)
    {
        uint8_t tail[64];
        const uint8_t* from = p;
        uint64_t valid = ~(uint64_t)0;
        if (end - p < 64)
        {
            memset(tail, 0, sizeof(tail));
            memcpy(tail, p, (size_t)(end - p));
            from = tail;
            valid = ((uint64_t)1 << (end - p)) - 1;
        }
        uint64_t high, on;
        byte_masks(from, &high, &on);
        const uint64_t status = high & (high << 1 | afterHigh);
        const uint64_t starts = status & on;
        const uint64_t open = ~(status & ~on);          // where a run of note ons may go on
        const uint64_t seeds = starts | (inside & open); // the bytes it goes on from. the carry of the addition takes it up to the next gap
        const uint64_t in = open & (((seeds + open) ^ open) | seeds);
        notes += __builtin_popcountll(in & valid) - 2 * __builtin_popcountll(starts);
        afterHigh = high >> 63;
        inside = in >> 63;
    }
    return notes;
}

// noteAnchor[k]: note ons before tick group k * NOTE_ANCHOR_STRIDE. counted once the stream is complete (the parser does not keep
// the note ons of every group): a segment of STRIDE groups is whole runs, so it can be walked on its own, and the segments are
// shared out in contiguous parts so that every thread reads the stream forward (with ZSTD_EVENTS through its own window).
// needs the packed tick groups (a segment of STRIDE groups is a block of them, whose start offsets are in the tables)
void Notes_BuildAnchors(void)
{
    if (activetickcount <= 0 || noteAnchor == NULL || !Events_Present() || !Timing_Present()) return;
    const int64_t segs = ((activetickcount - 1) >> NOTE_ANCHOR_SHIFT) + 1;
    #ifdef _OPENMP
        #pragma omp parallel
    #endif
    {
        EvReader rd = {0};
#ifdef ZSTD_EVENTS
        rd.winBlocks = 8;
#endif
        #ifdef _OPENMP
            #pragma omp for schedule(static)
        #endif
        for (int64_t k = 0; k < segs; k++)
        {
            const int64_t g1 = (k + 1) << NOTE_ANCHOR_SHIFT;
            const int64_t from = tmAnchorOff[k];
            const int64_t to = g1 <= activetickcount ? tmAnchorOff[k + 1] : tmTotalBytes;
            const uint8_t* b = ev_base(&rd, from, to);
            noteAnchor[k] = (uint64_t)count_note_ons(b + from, b + to);
        }
        ev_reader_free(&rd);
    }
    uint64_t before = 0;
    for (int64_t k = 0; k < segs; k++)
    {
        const uint64_t seg = noteAnchor[k];
        noteAnchor[k] = before;
        before += seg;
    }
}

int64_t Notes_Before(int64_t idx)
{
    if (idx >= activetickcount) return (int64_t)totalnotes;
    const int64_t notes = (int64_t)noteAnchor[idx >> NOTE_ANCHOR_SHIFT];
    int64_t from = tmAnchorOff[idx >> NOTE_ANCHOR_SHIFT], to = Timing_OffsetAt(idx);
    // the playback thread and the one that draws both ask for this, each has its own reader
    static _Thread_local EvReader rd;
#ifdef ZSTD_EVENTS
    if (rd.winBlocks == 0) rd.winBlocks = 2;
#endif
    const uint8_t* b = ev_base(&rd, from, to);
    return notes + count_note_ons(b + from, b + to);
}
