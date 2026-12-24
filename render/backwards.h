#ifndef backwards_hdr
#define backwards_hdr
// part of grid.h: columns for when there are too many events to go over them all. at some millions of notes per second nearly no note is
// ever seen, so a column is read backwards from its end instead: a note off is for the next note on of its slot that comes, and a note on
// that has none is the one on top of its key. then the key is done, and its events are not looked at anymore. what is left when all events
// of the column were read is as in the column before, or when its note ended, what is under it
//
// the bytes of the keys that are not done are searched 64 at a time, so what is not looked at costs nearly nothing. and it never goes back
// further than the last mark of under.h, which knows what sounds there. so it is what a decoder that went over all events gets
#define BACK_THROUGH (1.0f / 64.0f) // with transparency a key is done when no more than this is seen of what is under its notes

// a bit per key: bit key >> 4 of byte key & 15. the first bytes 64 at a time from at down that have a key of want: returns where they start,
// from when there are none. found: a bit for each that has one. high: for each that is a status
#define BACK_SCALAR(p, want, found, high)                                                        \
    for (int i_ = 0; i_ < 64; i_++)                                                              \
    {                                                                                            \
        found |= (uint64_t)(((uint32_t)want[(p)[i_] & 15] >> ((p)[i_] >> 4)) & 1) << i_;         \
        high |= (uint64_t)((p)[i_] >> 7) << i_;                                                  \
    }

static int64_t back_find_any(const uint8_t* base, int64_t at, int64_t from, const uint8_t* want, uint64_t* found, uint64_t* high)
{
    for (; at + 64 > from; at -= 64)
    {
        uint64_t f = 0, h = 0;
        BACK_SCALAR(base + at, want, f, h)
        if (!f) continue;
        *found = f;
        *high = h;
        return at;
    }
    return from;
}

#if defined(__x86_64__) && defined(__GNUC__)
#include <immintrin.h>
__attribute__((target("avx2")))
static int64_t back_find_avx2(const uint8_t* base, int64_t at, int64_t from, const uint8_t* want, uint64_t* found, uint64_t* high)
{
    const __m256i table = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i*)want));
    const __m256i bits = _mm256_setr_epi8(1, 2, 4, 8, 16, 32, 64, -128, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 4, 8, 16, 32, 64, -128, 0, 0, 0, 0, 0, 0, 0, 0);
    const __m256i low = _mm256_set1_epi8(15), zero = _mm256_setzero_si256();
    for (; at + 64 > from; at -= 64)
    {
        const __m256i a = _mm256_loadu_si256((const __m256i*)(base + at)), b = _mm256_loadu_si256((const __m256i*)(base + at + 32));
        const __m256i fa = _mm256_and_si256(_mm256_shuffle_epi8(table, a), _mm256_shuffle_epi8(bits, _mm256_and_si256(_mm256_srli_epi16(a, 4), low)));
        const __m256i fb = _mm256_and_si256(_mm256_shuffle_epi8(table, b), _mm256_shuffle_epi8(bits, _mm256_and_si256(_mm256_srli_epi16(b, 4), low)));
        if (_mm256_testz_si256(_mm256_or_si256(fa, fb), _mm256_or_si256(fa, fb))) continue;
        *found = ~((uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(fa, zero)) | (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(fb, zero)) << 32);
        *high = (uint64_t)(uint32_t)_mm256_movemask_epi8(a) | (uint64_t)(uint32_t)_mm256_movemask_epi8(b) << 32;
        return at;
    }
    return from;
}
#define back_find(...) (__builtin_cpu_supports("avx2") ? back_find_avx2(__VA_ARGS__) : back_find_any(__VA_ARGS__))
#else
#define back_find back_find_any
#endif

// where the events around a place are from: the tick groups of a block and the track groups after an anchor, unpacked
struct BackPlace
{
    int ticks, groups;              // 0: nothing in it yet
    int64_t tickOff[TIMING_BLOCK + 1], tick[TIMING_BLOCK];
    int64_t from, end[TG_ANCHOR];   // the groups are back to back
    uint32_t track[TG_ANCHOR];
    int64_t underOn[128];           // the last note of under.h of every key: where its note on is + 1, and what it is
    GridOpen under[128];
};

static int64_t back_tick(BackPlace* b, int64_t off)
{
    if (b->ticks == 0 || off < b->tickOff[0] || off >= b->tickOff[b->ticks])
    {
        int64_t lo = 0, hi = tmBlocks;
        while (hi - lo > 1)
        {
            const int64_t mid = lo + (hi - lo) / 2;
            if (tmAnchorOff[mid] <= off) lo = mid; else hi = mid;
        }
        TimingCursor c;
        Timing_Seek(&c, lo << TIMING_BLOCK_SHIFT);
        b->ticks = (int)MIN(TIMING_BLOCK, activetickcount - (lo << TIMING_BLOCK_SHIFT));
        for (int i = 0; i < b->ticks; i++)
        {
            b->tickOff[i] = c.off;
            b->tick[i] = c.tick;
            Timing_Next(&c);
        }
        b->tickOff[b->ticks] = c.off;
    }
    int lo = 0, hi = b->ticks;
    while (hi - lo > 1)
    {
        const int mid = (lo + hi) / 2;
        if (b->tickOff[mid] <= off) lo = mid; else hi = mid;
    }
    return b->tick[lo];
}

// returns the group that has off
static int back_group(BackPlace* b, int64_t off)
{
    if (trackGroups.count == 0) // all is of track 0, a block of ticks is as good as a group
    {
        back_tick(b, off);
        b->from = b->tickOff[0];
        b->end[0] = b->tickOff[b->ticks];
        b->track[0] = 0;
        b->groups = 1;
        return 0;
    }
    if (b->groups == 0 || off < b->from || off >= b->end[b->groups - 1])
    {
        int64_t lo = 0, hi = (trackGroups.count - 1) / TG_ANCHOR + 1;
        while (hi - lo > 1)
        {
            const int64_t mid = lo + (hi - lo) / 2;
            if (trackGroups.anchors[mid].off <= off) lo = mid; else hi = mid;
        }
        b->from = trackGroups.anchors[lo].off;
        TrackCursor c = {trackGroups.data + trackGroups.anchors[lo].pos, lo * TG_ANCHOR - 1, b->from, 0};
        b->groups = (int)MIN(TG_ANCHOR, trackGroups.count - lo * TG_ANCHOR);
        for (int i = 0; i < b->groups; i++)
        {
            tg_next(&c);
            b->end[i] = c.end;
            b->track[i] = c.track;
        }
    }
    int lo = 0, hi = b->groups - 1;
    while (lo < hi)
    {
        const int mid = (lo + hi) / 2;
        if (b->end[mid] > off) hi = mid; else lo = mid + 1;
    }
    return lo;
}

static BackPlace* back_place(Decoder* d)
{
    if (!d->back) d->back = (BackPlace*)calloc(1, sizeof(BackPlace));
    if (!d->back) grid_oom();
    return d->back;
}

static GridOpen under_open(Decoder* d, const UnderNote* u, uint32_t key)
{
    BackPlace* b = back_place(d);
    if (b->underOn[key] != u->on + 1)
    {
        const int g = back_group(b, u->on);
        const uint8_t* base = ev_base(&d->reader, b->from, b->end[g]);
        int64_t head = u->on;
        while (!(base[head] & 0x80)) head--;
        uint32_t st, velocity;
        ev_head(base + head, &st, &velocity);
        b->under[key] = (GridOpen){gk_block(d, b->track[g], st & 0x0F) * 128 + key, (uint32_t)back_tick(b, u->on), 1 << 8 | velocity};
        b->underOn[key] = u->on + 1;
    }
    return b->under[key];
}

// the notes started before a place, about: exact at the start of every block of ticks
static uint64_t back_notes(int64_t off)
{
    int64_t lo = 0, hi = tmBlocks;
    while (hi - lo > 1)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        if (tmAnchorOff[mid] <= off) lo = mid; else hi = mid;
    }
    const int more = lo + 1 < tmBlocks && ((lo + 1) << TIMING_BLOCK_SHIFT) < activetickcount;
    const uint64_t notes = noteAnchor[lo], next = more ? noteAnchor[lo + 1] : totalnotes;
    const int64_t bytes = (more ? tmAnchorOff[lo + 1] : tmTotalBytes) - tmAnchorOff[lo];
    return notes + (bytes > 0 ? (uint64_t)((double)(next - notes) * (double)(off - tmAnchorOff[lo]) / (double)bytes) : 0);
}

typedef struct
{
    uint8_t want[16];               // keys that are not done
    int left;                       // how many
    float through[128], sum[128][3], part[128][2];
} BackKeys;

static inline int back_wants(const BackKeys* b, uint32_t key) { return ((uint32_t)b->want[key & 15] >> (key >> 4)) & 1; }
static inline void back_done(BackKeys* b, uint32_t key)
{
    b->want[key & 15] &= (uint8_t)~(1u << (key >> 4));
    b->left--;
}

// one more note of a cell, under the ones it has. part: how much is seen of it when nothing is over it
static void back_under(BackKeys* b, GridCell* cell, GridSlots* slot, uint32_t key, uint32_t id, uint32_t of, uint32_t place, float part)
{
    part *= b->through[key];
    int i = part > b->part[key][0] ? 0 : part > b->part[key][1] ? 1 : 2;
    if (i == 2 || id == 0) return;
    if (i == 0)
    {
        b->part[key][1] = b->part[key][0];
        cell->id[1] = cell->id[0];
        slot->of[1] = slot->of[0];
        slot->place[1] = slot->place[0];
    }
    b->part[key][i] = part;
    cell->id[i] = id;
    slot->of[i] = of;
    slot->place[i] = place;
}

// the next note of a key down from the top
static inline void back_note(BackKeys* b, GridCell* cell, GridSlots* slots, uint32_t key, GridOpen o)
{
    if (!gridTransparency)
    {
        cell_note(&cell[key], &slots[key], 0, o, 1.0f);
        memcpy(cell[key].color, gridPalette[cell[key].id[0] >> 24], 3);
        back_done(b, key);
        return;
    }
    const float part = (float)((o.place & 0x7F) + 1) / 128.0f;
    const uint8_t* c = gridPalette[gkInfo[o.slot >> 7].color];
    back_under(b, &cell[key], &slots[key], key, cell_id(o), o.slot, o.place, part);
    for (int i = 0; i < 3; i++) b->sum[key][i] += b->through[key] * part * (float)c[i];
    b->through[key] *= 1.0f - part;
    if (b->through[key] < BACK_THROUGH) back_done(b, key);
}

// note offs of a slot that have not found their note, in extra: the column << 20 | how many
#define BACK_COLUMNS 0xFFF
static inline uint32_t back_ends(const Decoder* d, uint32_t slot) { return d->extra[slot] >> 20 == d->column ? d->extra[slot] & 0xFFFFF : 0; }

// the events in [stop, pos) from the last to the first
static void back_read(Decoder* d, BackKeys* b, GridCell* cell, GridSlots* slots, int64_t pos, int64_t stop)
{
    BackPlace* place = d->back;
    while (pos > stop && b->left > 0)
    {
        int g = back_group(place, pos - 1);
        const int64_t from = MAX(stop, place->from);
        const uint8_t* base = ev_base(&d->reader, place->from, pos);
        // the run of the last event
        int64_t head = INT64_MAX, first = 0;
        uint32_t slot0 = 0, velocity = 0;
        int kind = 0; // 1 note offs, 2 note ons
        uint8_t tail[128];
        while (pos > from && b->left > 0)
        {
            int64_t at = (pos - 1) & ~(int64_t)63;
            uint64_t found = 0, high = 0;
            if (pos - at < 64) // not all 64 are of the range, the rest may not even be there
            {
                memset(tail, 0x80, 64);
                memcpy(tail, base + at, (size_t)(pos - at));
                BACK_SCALAR(tail, b->want, found, high)
            }
            else
                at = back_find(base, at, from, b->want, &found, &high);
            if (at < from) found &= ~(uint64_t)0 << (from - at);
            while (found)
            {
                const int bit = 63 - __builtin_clzll(found);
                found &= ~((uint64_t)1 << bit);
                const int64_t q = at + bit;
                const uint32_t key = base[q];
                if (!back_wants(b, key)) continue; // done since
                if (q < head)
                {
                    const uint64_t before = high & (((uint64_t)1 << bit) - 1);
                    if (before) head = at + 63 - __builtin_clzll(before);
                    else for (head = at - 1; !(base[head] & 0x80); head--) {}
                    uint32_t st;
                    first = ev_head(base + head, &st, &velocity) - base;
                    kind = (st & 0xF0) == 0x80 ? 1 : (st & 0xF0) == 0x90 ? 2 : 0;
                    while (g > 0 && place->end[g - 1] > q) g--;
                    if (kind) slot0 = gk_block(d, place->track[g], st & 0x0F) * 128;
                }
                if (kind == 0 || q < first) continue; // not a note, or the third byte
                const uint32_t slot = slot0 + key, ends = back_ends(d, slot);
                if (kind == 1)
                {
                    d->extra[slot] = d->column << 20 | MIN(ends + 1, 0xFFFFF);
                    continue;
                }
                if (ends)
                {
                    d->extra[slot]--;
                    continue;
                }
                back_note(b, cell, slots, key, (GridOpen){slot, (uint32_t)back_tick(place, q), 1 << 8 | velocity});
            }
            pos = MAX(at, from);
        }
    }
}

// column row, of the events before right. last: the column before it, and left where that one ends. -1: there is none
static void back_column(Decoder* d, int row, int64_t right, int last, int64_t left)
{
    GridCell* cell = gcCell + (size_t)row * 128;
    GridSlots* slots = gcSlot + (size_t)row * 128;
    BackKeys b;
    memset(&b, 0, sizeof(b));
    memset(b.want, 0xFF, sizeof(b.want));
    b.left = 128;
    for (int k = 0; k < 128; k++) b.through[k] = 1.0f;
    memset(cell, 0, 128 * sizeof(GridCell));
    if (++d->column > BACK_COLUMNS)
    {
        memset(d->extra, 0, (size_t)d->blocks * 128 * sizeof(uint32_t));
        d->column = 1;
    }
    const int64_t mark = unMark[under_mark(right)], end = right;
    if (last >= 0 && mark < left)
    {
        back_read(d, &b, cell, slots, right, left);
        const GridCell* old = gcCell + (size_t)last * 128;
        const GridSlots* of = gcSlot + (size_t)last * 128;
        for (uint32_t k = 0; k < 128; k++)
        {
            if (!back_wants(&b, k) || (old[k].id[0] && back_ends(d, of[k].of[0]))) continue; // its note ended, look for what is under it
            back_done(&b, k);
            if (!gridTransparency)
            {
                cell[k] = old[k];
                slots[k] = of[k];
                continue;
            }
            for (int i = 0; i < 2; i++) back_under(&b, &cell[k], &slots[k], k, old[k].id[i], of[k].of[i], of[k].place[i], (float)old[k].part[i] / 255.0f);
            for (int i = 0; i < 3; i++) b.sum[k][i] += b.through[k] * (float)old[k].color[i];
        }
        right = left;
    }
    back_read(d, &b, cell, slots, right, mark);
    for (uint32_t k = 0; k < 128 && b.left > 0; k++)
    {
        const UnderNote* u = back_wants(&b, k) ? under_note(mark, k, end) : NULL;
        if (u) back_note(&b, cell, slots, k, under_open(d, u, k));
    }
    if (!gridTransparency) return;
    for (int k = 0; k < 128; k++)
    {
        for (int i = 0; i < 3; i++) cell[k].color[i] = (uint8_t)(MIN(b.sum[k][i], 255.0f) + 0.5f);
        for (int i = 0; i < 2; i++) cell[k].part[i] = (uint8_t)(b.part[k][i] * 255.0f + 0.5f);
    }
}

// the n columns from row on. after: the one before row is there. fresh: d did something else before
static void back_columns(Decoder* d, int row, int n, int after, int fresh)
{
    back_place(d);
    gk_room(d, gkBlocks); // also when it goes on: the column before can be of another thread, that found channels this one has not seen
    if (fresh)
    {
        if (d->extra) memset(d->extra, 0, (size_t)d->blocks * 128 * sizeof(uint32_t));
        d->column = 0;
    }
    int last = after ? (row ? row : gcW) - 1 : -1;
    int64_t left = after ? offset_after(gcTick[last]) : -1;
    for (; n > 0; n--, last = row, row = row + 1 == gcW ? 0 : row + 1)
    {
        const int64_t right = offset_after(gcTick[row]);
        gcNotes[row] = back_notes(right);
        if (gcTick[row] >= maxTick)
            memset(gcCell + (size_t)row * 128, 0, 128 * sizeof(GridCell));
        else if (right == left)
        {
            memcpy(gcCell + (size_t)row * 128, gcCell + (size_t)last * 128, 128 * sizeof(GridCell));
            memcpy(gcSlot + (size_t)row * 128, gcSlot + (size_t)last * 128, 128 * sizeof(GridSlots));
        }
        else
            back_column(d, row, right, last, left);
        left = right;
    }
}

typedef struct { int row, n, after, fresh; } BackWork;
static void back_part(void* ctx, int i, int parts)
{
    const BackWork* w = ctx;
    const int row = w->row, from = (int)((int64_t)w->n * i / parts), to = (int)((int64_t)w->n * (i + 1) / parts);
    back_columns(i ? gridHelp[i] : &grid, GRID_AT(from), to - from, i == 0 && w->after, i > 0 || w->fresh);
}

static void grid_backwards(int row, int n, int after, int fresh)
{
    const int parts = n < 256 || gkBlocks > 4096 ? 1 : MIN(parallel_max(), GRID_THREADS);
    if (parts > 1) // a new view
    {
        if (trackAmount > gkTracks) gk_tracks((uint32_t)trackAmount - 1); // not while the threads run
        for (int i = 1; i < parts; i++)
        {
            if (!gridHelp[i]) gridHelp[i] = (Decoder*)calloc(1, sizeof(Decoder));
            if (!gridHelp[i]) grid_oom();
        }
        parallel_run(parts, back_part, &(BackWork){row, n, after, fresh});
        return;
    }
    back_columns(&grid, row, n, after, fresh);
}
#endif
