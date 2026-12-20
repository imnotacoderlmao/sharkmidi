#ifndef stretch_hdr
#define stretch_hdr
#include <stdint.h>
#include <string.h>
#include "../parse/midistorage.h"
// stationary pages with equal measures: a page is StationaryBars measures, and with time signature changes inside it the measures
// are not equally long in ticks. this maps a tick to its place in the page so that every measure takes the same width. that
// map is piecewise linear, so it is worked out here, once per frame, into pieces: a piece is a start tick, the x there (-1 .. 1)
// and the x per tick, and the shader only picks the piece and does one multiply add, no division. a signature gives a piece of
// whole measures of mt ticks, then (when the next signature starts in the middle of a measure) a second one for that measure
// cut short, which counts as a measure, as in TimeSigEvent.measure
#define STRETCH_SEGS 16                    // time signatures a page can hold, more and the page is not stretched
#define STRETCH_PIECES (2 * STRETCH_SEGS)
typedef struct
{
    int n;                              // pieces, 0: not stretched (linear), also when the page has more than STRETCH_SEGS signatures
    int bars;                           // measures of the page
    int32_t pieceT[STRETCH_PIECES][4];  // x: start tick (the rest is padding for std140)
    float pieceF[STRETCH_PIECES][4];    // x: the x at the start, y: x per tick (the rest is padding for std140)
} Stretch;

static inline void stretch_piece(Stretch* s, int* n, int64_t tick, double pos, double ticks, double bars)
{
    s->pieceT[*n][0] = (int32_t)tick;
    s->pieceF[*n][0] = (float)(pos * (2.0 / bars) - 1.0);
    s->pieceF[*n][1] = (float)((2.0 / bars) / ticks);
    (*n)++;
}

// first: the measure the page starts at, pageStart / pageEnd: its start and end tick
static inline void stretch_build(Stretch* s, int64_t first, int64_t bars, int64_t pageStart, int64_t pageEnd)
{
    s->n = 0;
    s->bars = (int)bars;
    if (timesigCount == 0) return;
    uint32_t lo = 0, hi = timesigCount;
    while (lo < hi) { uint32_t mid = lo + (hi - lo) / 2; if (timesigArr[mid].tick <= pageStart) lo = mid + 1; else hi = mid; }
    uint32_t i = lo ? lo - 1 : 0;
    int n = 0;
    for (; i < timesigCount && n + 2 <= STRETCH_PIECES; i++)
    {
        const TimeSigEvent* e = &timesigArr[i];
        if (n > 0 && e->tick >= pageEnd) break;
        const int64_t t0 = n == 0 ? pageStart : e->tick;
        const int64_t mt = e->measure_ticks > 0 ? e->measure_ticks : 1;
        const double pos0 = n == 0 ? 0.0 : (double)(e->measure - first); // in measures from the page start
        stretch_piece(s, &n, t0, pos0, (double)mt, (double)bars);
        if (i + 1 < timesigCount)
        {
            const int64_t diff = timesigArr[i + 1].tick - t0;
            const int64_t full = diff / mt, rem = diff % mt;
            if (rem > 0) stretch_piece(s, &n, t0 + full * mt, pos0 + (double)full, (double)rem, (double)bars);
        }
    }
    if (i < timesigCount && timesigArr[i].tick < pageEnd) return; // more signatures than there is room for
    s->n = n;
}

// x in -1 .. 1 across the page, what the vertex shader does
static inline float stretch_x(const Stretch* s, int64_t tick)
{
    int g = 0;
    for (int k = 1; k < s->n; k++)
        if (tick >= s->pieceT[k][0]) g = k;
    return s->pieceF[g][0] + (float)(tick - s->pieceT[g][0]) * s->pieceF[g][1];
}

static inline int stretch_same(const Stretch* a, const Stretch* b)
{
    if (a->n != b->n) return 0;
    if (a->n == 0) return 1;
    return a->bars == b->bars && memcmp(a->pieceT, b->pieceT, (size_t)a->n * sizeof(a->pieceT[0])) == 0 && memcmp(a->pieceF, b->pieceF, (size_t)a->n * sizeof(a->pieceF[0])) == 0;
}
#endif
