#include "midistorage.h"
#include "parallel.h"
#include "../misc/console.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
uint8_t* tmStream = NULL;
int64_t* tmAnchorTick = NULL;
int64_t* tmAnchorOff = NULL;
uint64_t* tmAnchorPos = NULL;
int64_t tmTotalBytes = 0;
int64_t tmBlocks = 0, tmStreamBytes = 0;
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
uint8_t trackPalette[256][3];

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

typedef struct { int64_t next; int failed; } EndWork;
static void compress_rest(void* ctx, int part, int parts)
{
    (void)part; (void)parts;
    EndWork* w = ctx;
    const size_t bound = ZSTD_compressBound(EV_BLOCK);
    ZSTD_CCtx* cctx = ZSTD_createCCtx();
    uint8_t* tmp = (uint8_t*)malloc(bound);
    for (int64_t i; (i = parallel_next(&w->next, 4)) < nblk;)
        for (const int64_t end = i + 4 < nblk ? i + 4 : nblk; i < end; i++)
            if (cblk[i] == NULL && !compress_block(cctx, tmp, bound, i))
                __atomic_store_n(&w->failed, 1, __ATOMIC_RELAXED);
    ZSTD_freeCCtx(cctx);
    free(tmp);
}

int Events_End(void)
{
    if (cblk == NULL) return 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    EndWork work = {0};
    parallel_run(parallel_max(), compress_rest, &work);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (work.failed)
    {
        Console_Fatal("out of memory while compressing the events"); // blocks that are done were released from the raw stream, there is nothing to go back to
    }
    uint64_t total = atomic_load(&compressedBytes);
    Console_Note("events compressed with zstd: %lld MB -> %lld MB (%.1f%%), the last %.2f s were after the parse\n", (long long)(totalBytes >> 20), (long long)(total >> 20),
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
        if (!r->win) Console_Fatal("out of memory for the event window");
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
            Console_Warn("event block %lld is damaged\n", (long long)b);
            exit(1);
        }
    }
    r->b0 = b0;
    r->n = n;
    r->begin = b0 << EV_BLOCK_SHIFT;
    r->end = r->begin + (n << EV_BLOCK_SHIFT);
    if (r->end > totalBytes) r->end = totalBytes;
    r->win[r->end - r->begin] = 0x80; // the last run ends here, see ev_base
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

void Timing_Free(void)
{
    free(tmStream);
    free(tmAnchorTick);
    free(tmAnchorOff);
    free(tmAnchorPos);
    tmStream = NULL;
    tmAnchorTick = tmAnchorOff = NULL;
    tmAnchorPos = NULL;
    tmBlocks = tmStreamBytes = tmTotalBytes = 0;
}

// ---- equal blocks once ------------------------------------------------------------------------------------------
// the pairs of the tick groups and of the track index are distances, so a part of the song that comes again is the same bytes again, and with it whole
// blocks of 256 pairs. each has an anchor that says where its pairs are, so all that are equal can have the same ones
typedef struct { const uint8_t* data; const char* pos; size_t stride; int64_t bytes, blocks; uint64_t* hash; } ShareWork;
static inline int64_t share_pos(const ShareWork* w, int64_t b) { return b < w->blocks ? *(const int64_t*)(w->pos + (size_t)b * w->stride) : w->bytes; }
static void share_hash(void* ctx, int part, int parts)
{
    const ShareWork* w = ctx;
    for (int64_t b = parallel_from(w->blocks, part, parts), end = parallel_from(w->blocks, part + 1, parts); b < end; b++)
    {
        const int64_t from = share_pos(w, b), bytes = share_pos(w, b + 1) - from;
        const uint8_t* p = w->data + from;
        uint64_t h = (uint64_t)bytes, x;
        for (int64_t i = 0; i < bytes; i += 8)
        {
            x = 0;
            memcpy(&x, p + i, (size_t)(bytes - i < 8 ? bytes - i : 8));
            h = (h ^ x) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 32;
        }
        w->hash[b] = h;
    }
}

// pos: the first of the anchors' positions in data, stride: the bytes from one to the next. returns how many bytes of data are left
static int64_t share_blocks(uint8_t* data, int64_t bytes, void* pos, size_t stride, int64_t blocks)
{
    int64_t size = 1;
    while (size < blocks * 2) size *= 2;
    ShareWork w = {data, pos, stride, bytes, blocks, malloc((size_t)blocks * sizeof(uint64_t))};
    int64_t* table = calloc((size_t)size, sizeof(int64_t)); // block + 1 by hash
    int32_t* length = malloc((size_t)blocks * sizeof(int32_t));
    int64_t left = bytes;
    if (w.hash && table && length) // without the memory for it all just stays as it is
    {
        parallel_run((int)(blocks < parallel_max() ? blocks : parallel_max()), share_hash, &w);
        left = 0;
        for (int64_t b = 0; b < blocks; b++) // what is kept moves to the front, never past what is still to be read
        {
            const int64_t from = share_pos(&w, b), n = share_pos(&w, b + 1) - from;
            int64_t to = -1;
            length[b] = (int32_t)n;
            int64_t s = (int64_t)(w.hash[b] & (uint64_t)(size - 1));
            for (; table[s] && to < 0; s = (s + 1) & (size - 1))
            {
                const int64_t other = table[s] - 1;
                if (w.hash[other] == w.hash[b] && length[other] == n && memcmp(data + share_pos(&w, other), data + from, (size_t)n) == 0) to = share_pos(&w, other);
            }
            if (to < 0)
            {
                table[s] = b + 1;
                to = left;
                if (to != from) memmove(data + to, data + from, (size_t)n);
                left += n;
            }
            *(int64_t*)((char*)pos + (size_t)b * stride) = to;
        }
    }
    free(w.hash);
    free(table);
    free(length);
    return left;
}

void Tables_Share(void)
{
    if (tmStream && tmBlocks > 1)
    {
        tmStreamBytes = share_blocks(tmStream, tmStreamBytes, tmAnchorPos, sizeof(*tmAnchorPos), tmBlocks);
        uint8_t* fits = realloc(tmStream, (size_t)tmStreamBytes + PAIR_MAX);
        if (fits) tmStream = fits;
    }
    if (trackGroups.data && trackGroups.count > TG_ANCHOR)
    {
        trackGroups.bytes = share_blocks(trackGroups.data, trackGroups.bytes, &trackGroups.anchors[0].pos, sizeof(TrackAnchor), (trackGroups.count + TG_ANCHOR - 1) / TG_ANCHOR);
        uint8_t* fits = realloc(trackGroups.data, (size_t)trackGroups.bytes + PAIR_MAX);
        if (fits) trackGroups.data = fits;
    }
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

// for 64 bytes of the stream, a bit per byte: whether it is a status (high), and whether it is one of note ons with (on) and without
// (on127) a third byte
#ifdef __SSE2__
#include <emmintrin.h>
static inline void byte_masks(const uint8_t* p, uint64_t* high, uint64_t* on, uint64_t* on127)
{
    *high = *on = *on127 = 0;
    for (int i = 0; i < 4; i++)
    {
        const __m128i x = _mm_loadu_si128((const __m128i*)(p + 16 * i)), kind = _mm_and_si128(x, _mm_set1_epi8((char)0xF0));
        *high |= (uint64_t)(uint32_t)_mm_movemask_epi8(x) << (16 * i);
        *on |= (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(kind, _mm_set1_epi8((char)0x90))) << (16 * i);
        *on127 |= (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(kind, _mm_set1_epi8((char)0xF0))) << (16 * i);
    }
}
#else
static inline void byte_masks(const uint8_t* p, uint64_t* high, uint64_t* on, uint64_t* on127)
{
    *high = *on = *on127 = 0;
    for (int i = 0; i < 64; i++)
    {
        *high |= (uint64_t)(p[i] >> 7) << i;
        *on |= (uint64_t)((p[i] & 0xF0) == 0x90) << i;
        *on127 |= (uint64_t)((p[i] & 0xF0) == 0xF0) << i;
    }
}
#endif

// the note ons in [p, end), which are whole runs: 64 bytes at a time, the bytes from the status of a note on to the next status that is
// something else, without the statuses and the third bytes
int64_t Notes_Count(const uint8_t* p, const uint8_t* end)
{
    int64_t notes = 0;
    uint64_t inside = 0; // the byte before was in a run of note ons
    for (; p < end; p += 64)
    {
        uint8_t tail[64];
        const uint8_t* from = p;
        if (end - p < 64)
        {
            memset(tail, 0x80, sizeof(tail));
            memcpy(tail, p, (size_t)(end - p));
            from = tail;
        }
        uint64_t high, on, on127;
        byte_masks(from, &high, &on, &on127);
        const uint64_t starts = on | on127;
        const uint64_t open = ~high | starts;            // where a run of note ons may go on
        const uint64_t seeds = starts | (inside & open); // the bytes it goes on from. the carry of the addition takes it up to the next gap
        const uint64_t in = open & (((seeds + open) ^ open) | seeds);
        notes += __builtin_popcountll(in & ~high) - __builtin_popcountll(on);
        inside = in >> 63;
    }
    return notes;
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
    return notes + Notes_Count(b + from, b + to);
}
