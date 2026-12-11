#include "midistorage.h"
#include <stddef.h>
TickGroup* timingArr = NULL;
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

int64_t Notes_Before(int64_t idx)
{
    if (idx >= activetickcount) return (int64_t)totalnotes;
    int64_t notes = (int64_t)noteAnchor[idx >> NOTE_ANCHOR_SHIFT];
    int64_t from = timingArr[idx & ~(int64_t)(NOTE_ANCHOR_STRIDE - 1)].event_offset, to = timingArr[idx].event_offset;
    // the playback thread and the one that draws both ask for this, each has its own reader
    static _Thread_local EvReader rd;
#ifdef ZSTD_EVENTS
    if (rd.winBlocks == 0) rd.winBlocks = 2;
#endif
    const uint8_t* b = ev_base(&rd, from, to);
    const uint8_t* p = b + from;
    const uint8_t* end = b + to;
    EV_RUNS(p, end, st, third, key, , { notes += (st & 0xF0) == 0x90; (void)third; (void)key; });
    return notes;
}
