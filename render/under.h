#ifndef under_hdr
#define under_hdr
// part of grid.h: the notes that come out again long after they started. there is a mark every UNDER_BYTES of the events, and nobody has to look
// at events before the last mark: what started since is found there. only when none of that sounds (anymore) on a key, a note from before the
// mark can be the one on top. those notes are in a list per key, each once for as long as it is like that, and that is rare. all there is of
// one is where its note on is in the events (the rest is read there) and up to where it is good
#ifdef __GLIBC__
    #include <sys/mman.h>
#endif
#ifndef UNDER_BYTES
#define UNDER_BYTES (64 << 10)
#endif
#define UNDER_TAKE 4                    // parts a thread takes at once, as many as a compressed block of the events has
typedef struct { int64_t on, to; } UnderNote;
static int64_t* unMark;         // where the marks are, always the start of a tick group. the first is 0
static int64_t unMarks;
static UnderNote* unNote[128];  // to goes up
static int64_t unCount[128];

static void under_free(void)
{
    free(unMark);
    unMark = NULL;
    unMarks = 0;
    for (int k = 0; k < 128; k++)
    {
        free(unNote[k]);
        unNote[k] = NULL;
        unCount[k] = 0;
    }
}

// the last mark before off, the first one for off 0
static inline int64_t under_mark(int64_t off)
{
    int64_t lo = 0, hi = unMarks;
    while (hi - lo > 1)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        if (unMark[mid] < off) lo = mid; else hi = mid;
    }
    return lo;
}

// a note from before the last mark before off (mark, a place in the events) that sounds at off, NULL when there is none. it is the newest one of them when nothing sounds
// that started after the mark. why the first one that is good for long enough is it: a newer one that sounds would have been in its place
static inline const UnderNote* under_note(int64_t mark, uint32_t key, int64_t off)
{
    int64_t lo = 0, hi = unCount[key];
    while (lo < hi)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        if (unNote[key][mid].to < off) lo = mid + 1; else hi = mid;
    }
    return lo < unCount[key] && unNote[key][lo].on < mark ? &unNote[key][lo] : NULL;
}

// ---- making it ------------------------------------------------------------------------------------------------------------
// the parts between two marks are gone over on their own, some at a time: that finds what each one starts and doesn't end, the note offs for notes
// from before it, and when nothing it started sounds on a key. then every key goes over the parts in order with a list of what sounds
#define UNDER_ON 0xFFFFFFFFu            // as an end: it sounds after the part too
// a tick can have millions of notes that are the same one again and again. so one of these is count notes of a slot that start at the same tick with the same
// velocity, with no other one of the key between them, or count note offs of a slot at the same tick
typedef struct { int64_t on; uint32_t slot, count; } UnderOpen; // on: where the note on is
typedef struct { uint32_t slot, end, next, count; } UnderOff; // end: from the mark. next: the one after it of the same slot + 1
typedef struct { uint32_t key, from, to; } UnderGap;   // the starts of tick groups, from the mark: at these nothing of the part sounds
typedef struct
{
    UnderOpen* open; UnderOff* off; UnderGap* gap; // by key, in the order of the events
    uint32_t openAt[129], offAt[129], gapAt[129];
    int64_t openCap, offCap, gapCap;
} UnderPart;
typedef struct { uint32_t slot, on, below, count; } UnderSeen; // below: the one under it in the slot + 1. count: 0 when it has ended. above that the velocity
#define UNDER_COUNT 0x1FFFFFF
typedef struct
{
    uint32_t* top;                      // per slot the newest note + 1
    uint32_t blocks;                    // it has slots for
    UnderSeen* seen; UnderOff* off; UnderGap* gap;
    int64_t seenCap, offCap, gapCap;
    EvReader reader;
} UnderThread;
typedef struct { uint32_t held, offs, ends; } UnderSlot; // of a key, track and channel. held: notes that sound. ends: the next note off of this part + 1, offs: how many there are
typedef struct
{
    UnderPart* part; UnderThread* thread;
    int64_t first, count, next, nextKey;
    int32_t* block;                     // track << 4 | channel to its slots, -1: no note so far
    uint32_t blocks, room;              // how many there are, and that state has room for
    pthread_mutex_t lock;
    UnderSlot* state;                   // room for each key, so that what a key needs is together
    UnderOpen* live[128]; int64_t lives[128], liveCap[128], noteCap[128];
} UnderWork;

static void* under_grow(void* p, int64_t* cap, int64_t need, size_t size)
{
    if (need <= *cap) return p;
    *cap = MAX(need, *cap + *cap / 2);
    p = realloc(p, (size_t)*cap * size);
    if (!p) grid_oom();
    return p;
}

// memory that is only needed while this is made. glibc keeps what other threads have freed, so there it is from the system. new memory is 0
static void* under_temp(void* p, size_t old, size_t size)
{
#ifdef __GLIBC__
    void* q = size ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : NULL;
    if (q == MAP_FAILED) grid_oom();
    if (old && size) memcpy(q, p, MIN(old, size));
    if (old) munmap(p, old);
#else
    uint8_t* q = (uint8_t*)realloc(p, size ? size : 1);
    if (!q) grid_oom();
    if (size > old) memset(q + old, 0, size - old);
    if (size == 0) { free(q); q = NULL; }
#endif
    return q;
}
static void* under_room(void* p, int64_t* cap, int64_t need, size_t size)
{
    if (need <= *cap) return p;
    const size_t old = (size_t)*cap * size;
    *cap = MAX(MAX(need, *cap + *cap / 2), (int64_t)(16384 / size));
    return under_temp(p, old, (size_t)*cap * size);
}
static void under_done(void* p, int64_t cap, size_t size) { if (p) under_temp(p, (size_t)cap * size, 0); }

static uint32_t* under_slots(uint32_t* a, uint32_t from, uint32_t to) { return (uint32_t*)under_temp(a, (size_t)from * 128 * sizeof(uint32_t), (size_t)to * 128 * sizeof(uint32_t)); }

static uint32_t __attribute__((noinline)) under_block(UnderWork* w, UnderThread* t, uint32_t channel)
{
    pthread_mutex_lock(&w->lock);
    if (w->block[channel] < 0)
        __atomic_store_n(&w->block[channel], (int32_t)w->blocks++, __ATOMIC_RELEASE);
    const uint32_t b = (uint32_t)w->block[channel], blocks = w->blocks;
    pthread_mutex_unlock(&w->lock);
    if (b >= t->blocks)
    {
        const uint32_t room = MAX(blocks, MIN(2 * t->blocks, (uint32_t)trackAmount * 16));
        t->top = under_slots(t->top, t->blocks, room);
        t->blocks = room;
    }
    return b;
}

static void under_part(UnderWork* w, UnderThread* t, UnderPart* u, int64_t from, int64_t to)
{
    memset(u->openAt, 0, sizeof(u->openAt));
    memset(u->offAt, 0, sizeof(u->offAt));
    memset(u->gapAt, 0, sizeof(u->gapAt));
    uint32_t n = 0, m = 0, gaps = 0;
    uint32_t sounds[128] = {0}, since[128] = {0}, newest[128] = {0}, ended[128] = {0}; // notes of the part, and when there are none, where the next group starts after the last one ended. the last one in seen and in off + 1
    TimingCursor time;
    TrackCursor group = {0};
    int64_t lo = 0, hi = tmBlocks;
    while (hi - lo > 1)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        if (tmAnchorOff[mid] <= from) lo = mid; else hi = mid;
    }
    Timing_Seek(&time, lo << TIMING_BLOCK_SHIFT);
    while (time.off < from) Timing_Next(&time);
    if (trackGroups.count > 0) tg_seek(&group, &trackGroups, from);
    const uint8_t* base = ev_base(&t->reader, from, to);
    for (int64_t at = from; at < to;)
    {
        const uint32_t here = (uint32_t)(at - from);
        Timing_Next(&time);
        const uint32_t next = (uint32_t)(time.off - from);
        if (here == 0) for (int k = 0; k < 128; k++) since[k] = next;
        while (at < time.off)
        {
            const int64_t stop = trackGroups.count > 0 ? group.end : time.off;
            const uint32_t track = trackGroups.count > 0 ? group.track : 0;
            const uint8_t *p = base + at, *end = base + stop;
            while (p < end)
            {
                uint32_t st, velocity;
                p = ev_head(p, &st, &velocity);
                if ((st & 0xE0) != 0x80)
                {
                    do p++; while (!(*p & 0x80));
                    continue;
                }
                const uint32_t channel = track << 4 | (st & 15);
                uint32_t b = (uint32_t)__atomic_load_n(&w->block[channel], __ATOMIC_ACQUIRE);
                if (UNLIKELY(b >= t->blocks)) b = under_block(w, t, channel); // -1 is a big number too
                const uint32_t slot0 = b * 128;
                uint32_t* const top = t->top;
                if ((st & 0xF0) == 0x90)
                    do {
                        const uint32_t key = *p++, slot = slot0 + key;
                        if (sounds[key]++ == 0 && since[key] <= here)
                        {
                            if (UNLIKELY(gaps == t->gapCap)) t->gap = under_room(t->gap, &t->gapCap, gaps + 1, sizeof(UnderGap));
                            t->gap[gaps++] = (UnderGap){key, since[key], here};
                            u->gapAt[key + 1]++;
                        }
                        const uint32_t i = top[slot];
                        UnderSeen* s = i ? &t->seen[i - 1] : NULL;
                        if (s && newest[key] == i && s->on >= here && s->count >> 25 == velocity && (s->count & UNDER_COUNT) < UNDER_COUNT)
                        {
                            s->count++;
                            continue;
                        }
                        if (UNLIKELY(n == t->seenCap)) t->seen = under_room(t->seen, &t->seenCap, (int64_t)n + 1, sizeof(UnderSeen));
                        t->seen[n] = (UnderSeen){slot, (uint32_t)(p - 1 - base - from), i, velocity << 25 | 1};
                        top[slot] = newest[key] = ++n;
                    } while (!(*p & 0x80));
                else
                    do {
                        const uint32_t key = *p++, slot = slot0 + key, i = top[slot];
                        if (i)
                        {
                            if (((--t->seen[i - 1].count) & UNDER_COUNT) == 0)
                            {
                                top[slot] = t->seen[i - 1].below;
                                if (i == n) n--;
                                else t->seen[i - 1].count = 0;
                            }
                            if (--sounds[key] == 0) since[key] = next;
                            continue;
                        }
                        const uint32_t last = ended[key];
                        if (last && t->off[last - 1].slot == slot && t->off[last - 1].end > here)
                        {
                            t->off[last - 1].count++;
                            continue;
                        }
                        if (UNLIKELY(m == t->offCap)) t->off = under_room(t->off, &t->offCap, (int64_t)m + 1, sizeof(UnderOff));
                        t->off[m] = (UnderOff){slot, (uint32_t)(p - 1 - base - from), 0, 1};
                        ended[key] = ++m;
                        u->offAt[key + 1]++;
                    } while (!(*p & 0x80));
            }
            at = stop;
            if (trackGroups.count > 0 && group.i + 1 < trackGroups.count) tg_next(&group);
        }
    }
    const uint32_t size = (uint32_t)(to - from);
    for (uint32_t k = 0; k < 128; k++)
        if (sounds[k] == 0 && since[k] <= size)
        {
            t->gap = under_room(t->gap, &t->gapCap, gaps + 1, sizeof(UnderGap));
            t->gap[gaps++] = (UnderGap){k, since[k], size};
            u->gapAt[k + 1]++;
        }
    UnderSeen* const seen = t->seen;
    uint32_t left = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        if (seen[i].count == 0) continue;
        t->top[seen[i].slot] = 0;
        u->openAt[(seen[i].slot & 127) + 1]++;
        seen[left++] = seen[i];
    }
    u->open = under_room(u->open, &u->openCap, left, sizeof(UnderOpen));
    u->off = under_room(u->off, &u->offCap, m, sizeof(UnderOff));
    u->gap = under_room(u->gap, &u->gapCap, gaps, sizeof(UnderGap));
    uint32_t openTo[128], offTo[128], gapTo[128];
    for (int k = 0; k < 128; k++)
    {
        openTo[k] = u->openAt[k + 1] += u->openAt[k];
        offTo[k] = u->offAt[k + 1] += u->offAt[k];
        gapTo[k] = u->gapAt[k + 1] += u->gapAt[k];
    }
    for (uint32_t i = left; i-- > 0;) u->open[--openTo[seen[i].slot & 127]] = (UnderOpen){from + seen[i].on, seen[i].slot, seen[i].count & UNDER_COUNT};
    for (uint32_t i = m; i-- > 0;) u->off[--offTo[t->off[i].slot & 127]] = t->off[i];
    for (uint32_t i = gaps; i-- > 0;) u->gap[--gapTo[t->gap[i].key]] = t->gap[i];
}

static void under_parts(void* ctx, int i, int parts)
{
    (void)parts;
    UnderWork* w = ctx;
    for (int64_t q; (q = parallel_next(&w->next, UNDER_TAKE)) < w->count;)
        for (int64_t p = q; p < MIN(q + UNDER_TAKE, w->count); p++)
            under_part(w, &w->thread[i], &w->part[p], unMark[w->first + p], w->first + p + 1 < unMarks ? unMark[w->first + p + 1] : tmTotalBytes);
}

static void under_key(UnderWork* w, uint32_t key)
{
    int64_t have = unCount[key];
    UnderSlot* const state = w->state + (size_t)key * w->room;
    for (int64_t p = 0; p < w->count; p++)
    {
        const UnderPart* u = &w->part[p];
        const int64_t mark = unMark[w->first + p], stop = w->first + p + 1 < unMarks ? unMark[w->first + p + 1] : tmTotalBytes;
        const UnderGap *gap = u->gap + u->gapAt[key], *gapEnd = u->gap + u->gapAt[key + 1];
        UnderOff* off = u->off + u->offAt[key];
        const int64_t offs = u->offAt[key + 1] - u->offAt[key], opens = u->openAt[key + 1] - u->openAt[key];
        // the note offs of a slot in a row, from the first: that one is for the newest note, the next one for the one under that
        int64_t left = 0; // notes that end in this part
        for (int64_t i = offs; i-- > 0;)
        {
            UnderSlot* const s = &state[off[i].slot >> 7];
            const uint32_t before = MIN(s->offs, s->held);
            s->offs += off[i].count;
            left += MIN(s->offs, s->held) - before;
            off[i].next = s->ends;
            s->ends = (uint32_t)i + 1;
        }
        UnderOpen* live = w->live[key];
        int64_t n = w->lives[key], at = n;
        // the notes from the newest one down. one is on top of the ones from before the part once all above it have ended, so only when it ends
        // later than those. last: when that was
        uint32_t last = 0;
        int64_t i = n - 1;
        for (; i >= 0 && (left > 0 || (last != UNDER_ON && gap < gapEnd)); i--)
        {
            UnderOpen o = live[i];
            uint32_t end = UNDER_ON;
            UnderSlot* const s = &state[o.slot >> 7];
            for (uint32_t e; o.count > 0 && (e = s->ends);)
            {
                UnderOff* f = &off[e - 1];
                const uint32_t ends = MIN(o.count, f->count);
                o.count -= ends;
                f->count -= ends;
                s->held -= ends;
                left -= ends;
                if (f->count == 0) s->ends = f->next;
                if (o.count == 0) end = f->end;
            }
            if (o.count > 0) live[--at] = o;
            if (end <= last || last == UNDER_ON) continue;
            while (gap < gapEnd && gap->to <= last) gap++;
            if (gap < gapEnd && gap->from <= end) // it is seen
            {
                const int64_t on = o.on, to = end == UNDER_ON ? stop : mark + end;
                if (have == 0 || unNote[key][have - 1].on != on)
                {
                    unNote[key] = under_grow(unNote[key], &w->noteCap[key], have + 1, sizeof(UnderNote));
                    unNote[key][have++].on = on;
                }
                unNote[key][have - 1].to = to;
            }
            last = end;
        }
        const int64_t from = i + 1; // nothing below this ended
        if (at > from) memmove(live + from, live + at, (size_t)(n - at) * sizeof(UnderOpen));
        n -= at - from;
        for (int64_t j = 0; j < offs; j++) state[off[j].slot >> 7].offs = state[off[j].slot >> 7].ends = 0; // the ones that are left had no note
        const UnderOpen* open = u->open + u->openAt[key];
        w->live[key] = live = under_room(live, &w->liveCap[key], n + opens, sizeof(UnderOpen));
        if (opens > 0) memcpy(live + n, open, (size_t)opens * sizeof(UnderOpen));
        for (int64_t j = 0; j < opens; j++) state[open[j].slot >> 7].held += open[j].count;
        w->lives[key] = n + opens;
    }
    unCount[key] = have;
}

static void under_keys(void* ctx, int i, int parts)
{
    (void)i; (void)parts;
    UnderWork* w = ctx;
    for (int64_t k; (k = parallel_next(&w->nextKey, 1)) < 128;) under_key(w, (uint32_t)k);
}

// for the file that is loaded
static void under_make(void)
{
    under_free();
    if (activetickcount <= 0 || tmTotalBytes <= 0) return;
    unMark = (int64_t*)malloc((size_t)(tmTotalBytes / UNDER_BYTES + 1) * sizeof(int64_t));
    if (!unMark) grid_oom();
    for (int64_t off = 0, b = 0; off < tmTotalBytes;)
    {
        unMark[unMarks++] = off;
        const int64_t next = off + UNDER_BYTES;
        while (b + 1 < tmBlocks && tmAnchorOff[b + 1] <= next) b++;
        TimingCursor c;
        Timing_Seek(&c, b << TIMING_BLOCK_SHIFT);
        while (c.off < next && c.idx < activetickcount) Timing_Next(&c);
        off = c.off;
    }
    UnderWork w = {.block = (int32_t*)malloc((size_t)MAX(trackAmount, 1) * 16 * sizeof(int32_t)), .lock = PTHREAD_MUTEX_INITIALIZER};
    const int threads = parallel_max(), most = UNDER_TAKE * threads;
    w.part = (UnderPart*)calloc((size_t)most, sizeof(UnderPart));
    w.thread = (UnderThread*)calloc((size_t)threads, sizeof(UnderThread));
    if (!w.block || !w.part || !w.thread) grid_oom();
#ifdef ZSTD_EVENTS
    for (int i = 0; i < threads; i++) w.thread[i].reader.winBlocks = 2; // what comes after that is for the other threads
#endif
    memset(w.block, 0xFF, (size_t)MAX(trackAmount, 1) * 16 * sizeof(int32_t));
    for (w.first = 0; w.first < unMarks; w.first += w.count)
    {
        // every thread has all the slots, in a file with very many channels that is a lot
        const int64_t fit = MAX(1, (int64_t)(256 << 20) / ((int64_t)MAX(w.blocks, 1) * 128 * (int64_t)sizeof(uint32_t)));
        w.count = MIN(most, unMarks - w.first);
        w.next = w.nextKey = 0;
        parallel_run((int)MIN(MIN(threads, (w.count + UNDER_TAKE - 1) / UNDER_TAKE), fit), under_parts, &w);
        if (w.blocks > w.room)
        {
            const uint32_t room = MAX(w.blocks, MIN(2 * w.room, (uint32_t)MAX(trackAmount, 1) * 16));
            UnderSlot* state = (UnderSlot*)under_temp(NULL, 0, (size_t)room * 128 * sizeof(UnderSlot));
            for (size_t k = 0; k < 128 && w.room; k++) memcpy(state + k * room, w.state + k * w.room, w.room * sizeof(UnderSlot));
            under_done(w.state, w.room, 128 * sizeof(UnderSlot));
            w.state = state;
            w.room = room;
        }
        parallel_run(threads, under_keys, &w);
    }
    for (int i = 0; i < threads; i++)
    {
        UnderThread* t = &w.thread[i];
        under_done(t->top, t->blocks, 128 * sizeof(uint32_t));
        under_done(t->seen, t->seenCap, sizeof(UnderSeen));
        under_done(t->off, t->offCap, sizeof(UnderOff));
        under_done(t->gap, t->gapCap, sizeof(UnderGap));
        ev_reader_free(&t->reader);
    }
    for (int i = 0; i < most; i++)
    {
        UnderPart* u = &w.part[i];
        under_done(u->open, u->openCap, sizeof(UnderOpen));
        under_done(u->off, u->offCap, sizeof(UnderOff));
        under_done(u->gap, u->gapCap, sizeof(UnderGap));
    }
    for (int k = 0; k < 128; k++)
    {
        under_done(w.live[k], w.liveCap[k], sizeof(UnderOpen));
        UnderNote* fits = (UnderNote*)realloc(unNote[k], ((size_t)unCount[k] + 1) * sizeof(UnderNote));
        if (fits) unNote[k] = fits;
    }
    free(w.part); free(w.thread); free(w.block);
    under_done(w.state, w.room, 128 * sizeof(UnderSlot));
    pthread_mutex_destroy(&w.lock);
}
#endif
