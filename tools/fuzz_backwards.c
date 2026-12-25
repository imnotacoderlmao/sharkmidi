// fuzz_backwards: are render/grid.h and render/backwards.h right? makes random midis, loads them with the real parser and compares every cell with
// a simple model that keeps all notes. no window, GPU or sound needed. see fuzz_backwards.sh
//
// forwards all of it has to be the same, with transparency too, whether one thread does it or many, and from wherever it starts: only a note from before that can
// be missing, and not when it was known. backwards one can be missing that started further back than it looks. anything else is a bug. a midi
// that finds one is made as small as it gets and printed, and the seed makes it again
//
// backwards with transparency the columns are only nearly the same by design. the first column of a view has to be right but for what is under
// BACK_THROUGH, for the others it is only counted how far off they are
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "parse/parser.h"
#define TIMER_IMPL
#include "playback/timer.h"
static long long backBytes = 1 << 18, backFirst = 1 << 22, gridPart = 1 << 18; // small ones, so that small midis have all cases
#define BACK_BYTES backBytes
#define BACK_BYTES_FIRST backFirst
#define GRID_PART gridPart
#define GRID_SHARE 0
#include "render/grid.h"

// what the parser expects from the player, and a console that says nothing
int64_t playednotes = 0;
const char* AddCommas(int64_t num);
void Playback_StopAndWait(void) {}
void Console_Block(const char* fmt, ...) { (void)fmt; }
void Console_Note(const char* fmt, ...) { (void)fmt; }
void Console_NoteAs(const char* tag, const char* fmt, ...) { (void)tag; (void)fmt; }
void Console_Warn(const char* fmt, ...) { (void)fmt; }
void Console_Status(const char* fmt, ...) { (void)fmt; }
void Console_Bar(const uint16_t* pieces, int count, const uint8_t (*colors)[3]) { (void)pieces; (void)count; (void)colors; }
void Console_Fatal(const char* fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    abort();
}

static uint64_t rngState;
static uint64_t rng(void) // splitmix64
{
    uint64_t z = (rngState += 0x9E3779B97F4A7C15u);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9u;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBu;
    return z ^ (z >> 31);
}
static int below(int n) { return (int)(rng() % (uint64_t)n); }
static int between(int a, int b) { return a + below(b - a + 1); }
static int chance(int percent) { return below(100) < percent; }

static void* need(void* p) { if (!p) grid_oom(); return p; }

// ---- a random midi ------------------------------------------------------------------------------------------------------
typedef struct { uint32_t tick; uint16_t track; uint8_t st, a, b; } Ev; // in the order of the ticks
typedef struct
{
    Ev* ev;
    int n, tracks, trackcolors, transparency;
    // the view: columns in all, of the ring, of the first step and of the ones after it. the tick of column c is start + c * num / den
    int total, width, step0, step, forwardFirst, wrapNumbers;
    int64_t start, num, den;
    int64_t backBytes, backFirst, gridPart, lookBack;
} Case;

static Case make_case(uint64_t seed, int transparency)
{
    rngState = seed * 0x2545F4914F6CDD1Du + 1;
    Case c = {0};
    static const int sizes[] = {12, 60, 400, 3000, 30000, 300000};
    const int size = below(200) == 0 ? 5 : below(20) == 0 ? 4 : below(4);
    const int n = between(1, sizes[size]);
    c.ev = need(malloc((size_t)(n + 1) * sizeof(Ev)));
    c.tracks = chance(70) ? between(1, 5) : between(1, 60);
    c.trackcolors = chance(80);
    c.transparency = transparency < 0 ? chance(25) : transparency;
    const int channels = chance(60) ? between(1, 3) : 16, keys = chance(50) ? between(1, 4) : chance(50) ? between(5, 20) : 128;
    const int key0 = below(128 - keys + 1);
    const int offs = chance(60) ? 50 : between(5, 90);           // percent of the notes that are note offs
    const int others = chance(50) ? 0 : between(1, 30);          // and of all events that are something else
    const int gap = chance(30) ? 0 : chance(70) ? between(1, 4) : between(5, 600); // how often the tick goes on
    const int fixed = chance(40), trill = chance(30);
    uint32_t tick = (uint32_t)(chance(50) ? 0 : below(1000));
    int left = 0, tk = 0, tc = 0, tt = 0;
    for (int i = 0; i < n; i++)
    {
        if (gap ? chance(60) : below(50) == 0) tick += (uint32_t)between(1, gap ? gap : 3);
        Ev e = {tick, (uint16_t)below(c.tracks), 0, 0, 0};
        const int ch = below(channels), key = key0 + below(keys);
        if (left > 0) // on, off, on, off of one key, over whatever sounds there
        {
            e = (Ev){tick, (uint16_t)tt, (uint8_t)((left & 1 ? 0x80 : 0x90) | tc), (uint8_t)tk, 100};
            left--;
        }
        else if (chance(others))
        {
            static const uint8_t kinds[] = {0xA0, 0xB0, 0xC0, 0xD0, 0xE0};
            e.st = (uint8_t)(kinds[below(5)] | ch);
            e.a = (uint8_t)(e.st >> 4 == 0xB ? 7 : below(128));
            e.b = (uint8_t)below(128);
        }
        else
        {
            const int off = chance(offs);
            e.st = (uint8_t)((off && chance(80) ? 0x80 : 0x90) | ch);
            e.a = (uint8_t)key;
            e.b = (uint8_t)(off ? (e.st >= 0x90 ? 0 : below(128)) : fixed ? 127 : between(1, 127));
            if (trill && !off && below(200) == 0) { left = 2 * between(20, 80); tk = key; tc = below(channels); tt = below(c.tracks); }
        }
        c.ev[c.n++] = e;
    }
    c.width = chance(70) ? between(16, 120) : between(256, 700);
    c.total = chance(50) ? c.width : between(c.width, 3 * c.width);
    c.step0 = between(1, c.width);
    if (chance(60)) c.step0 = c.width;
    c.step = chance(50) ? between(1, 15) : between(1, c.width - 1); // never the whole ring: the column before is still needed, as in renderer.c
    c.forwardFirst = chance(25);
    c.wrapNumbers = below(10) == 0;
    const int64_t end = (int64_t)tick + 1;
    c.start = chance(50) ? -(int64_t)below(20) : (int64_t)(rng() % (uint64_t)end) - 5;
    c.den = between(1, 64);
    static const int limits[] = {0, 1, 8, 60, 500, 5000, 1 << 18};
    c.backBytes = limits[below(7)];
    c.backFirst = c.backBytes + limits[below(7)];
    c.gridPart = 1 + limits[below(6)];
    c.lookBack = limits[below(7)];
    c.num = chance(70) ? MAX(1, (end - c.start) * c.den / c.total) : between(1, 200);
    return c;
}

static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }

static void write_midi(const Case* c, const char* path)
{
    FILE* f = fopen(path, "wb");
    if (!f) { perror(path); exit(2); }
    const uint8_t head[14] = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, (uint8_t)(c->tracks >> 8), (uint8_t)c->tracks, 0, 96};
    fwrite(head, 1, 14, f);
    uint8_t* buf = need(malloc((size_t)c->n * 8 + 16));
    for (int t = 0; t < c->tracks; t++)
    {
        uint8_t* p = buf + 8;
        uint32_t last = 0, st = 0;
        for (int i = 0; i < c->n; i++)
        {
            const Ev e = c->ev[i];
            if (e.track != t) continue;
            const uint32_t d = e.tick - last;
            for (int s = 28; s > 0; s -= 7) if (d >> s) *p++ = (uint8_t)(d >> s | 0x80);
            *p++ = d & 0x7F;
            if (e.st != st) *p++ = e.st;
            *p++ = e.a;
            if ((e.st & 0xE0) != 0xC0) *p++ = e.b;
            st = e.st;
            last = e.tick;
        }
        memcpy(p, "\x00\xFF\x2F\x00", 4);
        p += 4;
        memcpy(buf, "MTrk", 4);
        put32(buf + 4, (uint32_t)(p - buf - 8));
        fwrite(buf, 1, (size_t)(p - buf), f);
    }
    free(buf);
    if (fclose(f)) { perror(path); exit(2); }
}

// ---- the model ------------------------------------------------------------------------------------------------------------
// every note event of the stream, linked up. no limits and nothing clever
typedef struct
{
    int64_t off, tick;
    uint32_t channel;           // track << 4 | channel
    int32_t slotBelow, keyBelow; // note ons: the one before it that sounded in the slot, and the one before it of the key
    int32_t nth;                // of the events of its key
    uint8_t key, velocity, on, alive;
} Note;
static Note* note;
static int64_t notes, noteCap, modelOff;
static int32_t endAlive[128];   // how many notes of a key sound after the last column, the decoder only keeps so many
static int64_t* noteOns;        // how many of the notes before each one are note ons

static void model_events(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick)
{
    (void)d;
    const uint8_t* start = p;
    while (p < end)
    {
        uint32_t st, velocity;
        p = ev_head(p, &st, &velocity);
        do {
            const uint32_t key = *p++;
            if ((st & 0xE0) != 0x80) continue; // not a note
            if (notes == noteCap)
            {
                noteCap = noteCap ? 2 * noteCap : 4096;
                note = need(realloc(note, (size_t)noteCap * sizeof(Note)));
            }
            note[notes++] = (Note){.off = modelOff + (p - 1 - start), .tick = tick, .channel = track << 4 | (st & 15), .slotBelow = -1, .keyBelow = -1,
                                   .key = (uint8_t)key, .velocity = (uint8_t)velocity, .on = (st & 0xF0) == 0x90};
        } while (!(*p & 0x80));
    }
    modelOff += end - start;
}

static int64_t* viewTick;       // per column of the view
static int64_t* viewRight;      // the events before this are what it shows
static int64_t viewBefore;      // the tick of the column before the first one
static int32_t* top;            // per cell the note on top, -1: none. the last one that started in the column, else what sounds at its end
static int32_t* before;         // per cell the events of the key before viewRight
typedef struct { float color[3]; int32_t deepest; } Blend; // deepest: the last note that is needed for it
static Blend* blend;

static void model_make(const Case* c, int columns)
{
    static Decoder walk;
    notes = modelOff = 0;
    walk_seek(&walk, 0);
    walk_to(&walk, INT64_MAX - 1, model_events);
    noteOns = need(realloc(noteOns, (size_t)(notes + 1) * sizeof(int64_t)));
    noteOns[0] = 0;
    for (int64_t i = 0; i < notes; i++) noteOns[i + 1] = noteOns[i] + note[i].on;
    const int64_t slots = ((int64_t)MAX(trackAmount, 1) << 4) * 128;
    int32_t* slotTop = need(malloc((size_t)slots * sizeof(int32_t)));
    for (int64_t i = 0; i < slots; i++) slotTop[i] = -1;
    int32_t keyTop[128], count[128] = {0};
    for (int k = 0; k < 128; k++) keyTop[k] = -1;
    viewTick = need(realloc(viewTick, (size_t)columns * sizeof(int64_t)));
    viewRight = need(realloc(viewRight, (size_t)columns * sizeof(int64_t)));
    top = need(realloc(top, (size_t)columns * 128 * sizeof(int32_t)));
    before = need(realloc(before, (size_t)columns * 128 * sizeof(int32_t)));
    blend = need(realloc(blend, (size_t)columns * 128 * sizeof(Blend)));
    int64_t at = 0;
    viewBefore = c->start - 1 - c->num / c->den;
    for (int col = 0; col < columns; col++)
    {
        const int64_t last = col ? viewTick[col - 1] : viewBefore;
        int32_t newest[128];
        for (int k = 0; k < 128; k++) newest[k] = -1;
        viewTick[col] = c->start + col * c->num / c->den;
        for (; at < notes && note[at].tick <= viewTick[col]; at++)
        {
            Note* n = &note[at];
            int32_t* slot = &slotTop[(int64_t)n->channel * 128 + n->key];
            n->nth = count[n->key]++;
            if (n->on)
            {
                n->alive = 1;
                n->slotBelow = *slot;
                n->keyBelow = keyTop[n->key];
                *slot = keyTop[n->key] = (int32_t)at;
                if (n->tick > last) newest[n->key] = (int32_t)at;
            }
            else if (*slot >= 0)
            {
                note[*slot].alive = 0;
                *slot = note[*slot].slotBelow;
            }
        }
        viewRight[col] = offset_after(viewTick[col]);
        for (int k = 0; k < 128; k++)
        {
            while (keyTop[k] >= 0 && !note[keyTop[k]].alive) keyTop[k] = note[keyTop[k]].keyBelow;
            const int ends = newest[k] >= 0 && !note[newest[k]].alive;
            const int32_t t = last >= maxTick ? -1 : ends ? newest[k] : keyTop[k];
            const int cell = col * 128 + k;
            top[cell] = t;
            before[cell] = count[k];
            Blend b = {{0}, -1};
            if (c->transparency)
            {
                float through = 1.0f;
                for (int32_t i = t; i >= 0 && through >= BACK_THROUGH; i = note[i].keyBelow)
                {
                    if (!note[i].alive && !(ends && i == t)) continue;
                    const float part = through * (float)(note[i].velocity + 1) / 128.0f;
                    const uint8_t* color = gridPalette[(note[i].channel & 0xFF)];
                    for (int j = 0; j < 3; j++) b.color[j] += part * (float)color[j];
                    through -= part;
                    b.deepest = i;
                }
            }
            blend[cell] = b;
        }
    }
    memset(endAlive, 0, sizeof(endAlive));
    for (int64_t i = 0; i < notes; i++) endAlive[note[i].key] += note[i].alive;
    free(slotTop);
}

static int64_t ons_before(int64_t off)
{
    int64_t lo = 0, hi = notes;
    while (lo < hi)
    {
        const int64_t mid = (lo + hi) / 2;
        if (note[mid].off < off) lo = mid + 1; else hi = mid;
    }
    return noteOns[lo];
}

static uint32_t note_id(int32_t i) { return i < 0 ? 0 : (note[i].channel & 0xFF) << 24 | (uint32_t)(note[i].tick % GRID_TICKS + 1); }

// ---- the comparison ---------------------------------------------------------------------------------------------------------
static struct
{
    int64_t cells, sound, forward;
    int64_t missing, sweeps, parallel;                          // missing: started before what it looks at
    int64_t blendForward, blendFirst, blendSkipped, blendLater, blendOff[4];  // blendOff: off by more than 5, 16, 64, 128
} total, quiet;

typedef struct { int found, col, key; uint32_t want, got; char what[96]; } Bug;

static void bug(Bug* b, const char* what, int col, int key, uint32_t want, uint32_t got)
{
    if (b->found) return;
    *b = (Bug){1, col, key, want, got, ""};
    snprintf(b->what, sizeof(b->what), "%s", what);
}

// column col of the view, from row of the ring. first: backwards.h had no column before it
static void check_column(const Case* c, int col, int row, int first, Bug* b)
{
    for (int k = 0; k < 128; k++)
    {
        const GridCell* cell = &gcCell[(size_t)row * 128 + (size_t)k];
        const GridSlots* slot = &gcSlot[(size_t)row * 128 + (size_t)k];
        const int at = col * 128 + k;
        const int32_t t = top[at];
        total.cells++;
        total.sound += t >= 0;
        if (c->transparency)
        {
            float off = 0.0f;
            for (int i = 0; i < 3; i++) off = MAX(off, __builtin_fabsf((float)cell->color[i] - blend[at].color[i]));
            if (!first)
            {
                total.blendLater++;
                static const float steps[4] = {5, 16, 64, 128};
                for (int i = 0; i < 4; i++) total.blendOff[i] += off > steps[i];
                continue;
            }
            const int32_t deep = blend[at].deepest;
            if (deep >= 0 && note[deep].off < viewRight[col] - BACK_BYTES_FIRST) { total.blendSkipped++; continue; } // it does not look at all of them
            total.blendFirst++;
            if (off > 255.0f * BACK_THROUGH + 1.5f) bug(b, "wrong colour with transparency", col, k, note_id(t), cell->id[0]);
            continue;
        }
        const uint32_t want = note_id(t), got = cell->id[0];
        if (got == want)
        {
            if (t >= 0 && (gkInfo[slot->of[0] >> 7].channel != note[t].channel || (slot->of[0] & 127) != (uint32_t)k || (slot->place[0] & 127) != note[t].velocity))
                bug(b, "the right id, but the slot or velocity of another note", col, k, want, got);
            const uint8_t none[3] = {0};
            if (memcmp(cell->color, t >= 0 ? gridPalette[want >> 24] : none, 3)) bug(b, "the right id, but the wrong colour", col, k, want, got);
        }
        else if (got == 0 && note[t].off < viewRight[col] - (first ? BACK_BYTES_FIRST : BACK_BYTES)) total.missing++;
        else bug(b, got == 0 ? "a note is missing" : want ? "the wrong note is on top" : "a note that does not sound", col, k, want, got);
    }
}

// a note that is known from after the view can be ended by the note off of one over it in its slot, when that is not known
static int ended_for(int32_t i, int64_t off)
{
    for (int64_t k = i + 1; k < notes && note[k].off < off; k++)
        if (note[k].on && !note[k].alive && note[k].channel == note[i].channel && note[k].key == note[i].key) return 1;
    return 0;
}

// column col as the decoder that goes forwards made it. it started at off, middle: with what sounds after the last column and started before that
static void check_forwards(const Case* c, int col, int row, int64_t off, int middle, Bug* b)
{
    for (int k = 0; k < 128; k++)
    {
        const int at = col * 128 + k;
        const GridCell* cell = &gcCell[(size_t)row * 128 + (size_t)k];
        const int32_t t = top[at], deep = blend[at].deepest;
        const uint32_t want = note_id(t), got = cell->id[0];
        total.forward++;
        if (c->transparency)
        {
            if (deep >= 0 && note[deep].off < off) { total.blendSkipped++; continue; }
            float d = 0.0f;
            for (int i = 0; i < 3; i++) d = MAX(d, __builtin_fabsf((float)cell->color[i] - blend[at].color[i]));
            total.blendForward++;
            if (d > 255.0f * BACK_THROUGH + 1.5f) bug(b, middle ? "wrong colour from the middle" : "wrong colour forwards", col, k, want, got);
        }
        else if (want != got)
        {
            // what started before off is only known when it still sounds after the last column. then the newest one that is known is on top
            int32_t i = middle ? t : -2;
            while (i >= 0 && got != note_id(i) && note[i].off < off && (!note[i].alive || endAlive[k] > GRID_OPEN / 2 || ended_for(i, off))) i = note[i].keyBelow;
            if (i >= -1 && got == note_id(i)) total.missing++;
            else bug(b, middle ? "forwards from the middle is not what the model has" : "forwards is not what the model has", col, k, want, got);
        }
    }
    const int64_t ons = MAX(0, ons_before(viewRight[col]) - ons_before(off));
    if (gcNotes[row] != (uint64_t)ons) bug(b, "the number of notes is wrong", col, 0, (uint32_t)ons, (uint32_t)gcNotes[row]);
}

// both ways to look for keys have to find the same
static void check_find(Bug* b)
{
#if defined(__x86_64__) && defined(__GNUC__)
    if (!__builtin_cpu_supports("avx2")) return;
    static uint8_t bytes[1024];
    for (int i = 0; i < 1024; i++) bytes[i] = (uint8_t)rng();
    for (int i = 0; i < 50; i++)
    {
        uint8_t want[16] = {0};
        for (int k = chance(50) ? 1 : below(128); k > 0; k--) { const int key = below(128); want[key & 15] |= (uint8_t)(1 << (key >> 4)); }
        const int64_t at = below(1024 - 63), from = below((int)at + 64);
        uint64_t f0 = 0, h0 = 0, f1 = 0, h1 = 0;
        const int64_t safe = MAX(from, 63); // it reads up to 63 bytes before from
        const int64_t r0 = back_find_any(bytes, at, safe, want, &f0, &h0), r1 = back_find_avx2(bytes, at, safe, want, &f1, &h1);
        if (r0 != r1 || f0 != f1 || h0 != h1) bug(b, "back_find_avx2 is not back_find_any", 0, 0, 0, 0);
    }
#else
    (void)b;
#endif
}

// the view of the case with the midi that is loaded
static Bug check_loaded(const Case* c)
{
    Bug b = {0};
    grid_forget();
    cols_resize(c->width);
    gridTransparency = c->transparency;
    for (int i = 0; i < 256; i++)
    {
        const uint8_t color[3] = {(uint8_t)i, (uint8_t)(255 - i), (uint8_t)(i * 73)};
        memcpy(gridPalette[i], color, 3);
    }
    model_make(c, c->total);
    backBytes = c->backBytes;
    backFirst = c->backFirst;
    gridPart = c->gridPart;

    // forwards, all of it, against the model
    grid_silence(&grid);
    walk_seek(&grid, 0);
    grid.notes = 0;
    for (int col = 0; col < c->total; col++)
    {
        const int row = col % c->width;
        gcTick[row] = viewTick[col];
        decode_columns(&grid, row, 1, col ? viewTick[col - 1] : viewBefore);
        check_forwards(c, col, row, 0, 0, &b);
    }
    // and from some bytes before the view, as grid_restart does, with what it knows from the end of it. by threads when it is worth it
    if (!b.found)
    {
        const int64_t from = walk_back(viewTick[0], c->lookBack), off = Timing_OffsetAt(Timing_FindTick(from));
        walk_restart(&grid, from);
        grid.notes = 0;
        if (from < viewTick[0] && chance(50)) sweep(&grid, viewTick[0] - 1, 0, 0, 0); // as the one at the cursor, without columns
        for (int col = 0; col < c->total;)
        {
            const int n = MIN(col == 0 ? c->step0 : c->step, c->total - col), row = col % c->width;
            for (int i = 0; i < n; i++) gcTick[(row + i) % c->width] = viewTick[col + i];
            const int64_t last = col ? viewTick[col - 1] : viewBefore;
            total.sweeps++;
            if (sweep_parallel(&grid, viewTick[col + n - 1], row, n, last)) total.parallel++;
            else sweep(&grid, viewTick[col + n - 1], row, n, last);
            for (int i = 0; i < n; i++) check_forwards(c, col + i, (row + i) % c->width, off, 1, &b);
            col += n;
        }
    }
    if (b.found) return b;

    // backwards, in steps as when it scrolls
    if (chance(50)) grid_forget(); // then it is the one that finds the channels
    if (gkChan == NULL) gk_tracks((uint32_t)MAX(trackAmount, 1) - 1);
    int fresh = 1;
    for (int col = 0; col < c->total && !b.found;)
    {
        const int n = MIN(col == 0 ? c->step0 : c->step, c->total - col), row = col % c->width;
        for (int i = 0; i < n; i++) gcTick[(row + i) % c->width] = viewTick[col + i];
        if (col == 0 && c->forwardFirst)
        {
            grid_silence(&grid);
            walk_seek(&grid, 0);
            decode_columns(&grid, 0, n, viewBefore);
            col += n;
            continue;
        }
        if (!fresh && c->wrapNumbers && grid.column < BACK_COLUMNS - 15) grid.column = BACK_COLUMNS - 15; // as after many columns
        const int parts = n < 256 ? 1 : sweep_threads(); // as grid_backwards
        grid_backwards(row, n, col ? viewTick[col - 1] : viewBefore, col > 0, fresh);
        fresh = 0;
        for (int i = 0, part = 0; i < n; i++)
        {
            int first = i == 0 && col == 0;
            while (part + 1 < parts && (int)((int64_t)n * (part + 1) / parts) <= i) { part++; first = 1; }
            check_column(c, col + i, (row + i) % c->width, first, &b);
        }
        col += n;
    }
    return b;
}

static char path[256];
static Bug check(const Case* c, uint64_t seed)
{
    write_midi(c, path);
    trackcolors = c->trackcolors;
    if (!LoadMIDI(path)) { fprintf(stderr, "seed %llu: the midi did not load\n", (unsigned long long)seed); exit(2); }
    rngState = seed; // the same choices every time
    Bug b = activetickcount > 0 && tmTotalBytes > 0 ? check_loaded(c) : (Bug){0};
    if (!b.found) check_find(&b);
    grid_forget();
    UnloadMIDI();
    return b;
}

// leaves out events as long as it goes wrong in the same way
static void shrink(Case* c, uint64_t seed, Bug* b)
{
    Ev* all = need(malloc((size_t)(c->n + 1) * sizeof(Ev)));
    for (int size = MAX(1, c->n / 2); size > 0;)
    {
        int less = 0;
        for (int at = 0; at < c->n;)
        {
            const int n = c->n, cut = MIN(size, n - at);
            memcpy(all, c->ev, (size_t)n * sizeof(Ev));
            memmove(c->ev + at, c->ev + at + cut, (size_t)(n - at - cut) * sizeof(Ev));
            c->n -= cut;
            const Bug now = check(c, seed);
            if (now.found && !strcmp(now.what, b->what)) { *b = now; less = 1; continue; }
            memcpy(c->ev, all, (size_t)n * sizeof(Ev));
            c->n = n;
            at += cut;
        }
        if (!less || size > 1) size /= 2;
    }
    free(all);
}

static void print_id(const char* name, uint32_t id)
{
    if (id) printf("  %s: track %u channel %u, started at tick %u\n", name, id >> 28, id >> 24 & 15, (id & 0xFFFFFF) - 1);
    else printf("  %s: nothing\n", name);
}

static void report(const Case* c, uint64_t seed, const Bug* b)
{
    printf("\nseed %llu: %s\n", (unsigned long long)seed, b->what);
    printf("  column %d (tick %lld), key %d%s\n", b->col, (long long)(c->start + b->col * c->num / c->den), b->key, c->transparency ? ", transparency" : "");
    print_id("should be", b->want);
    print_id("is       ", b->got);
    printf("  view: %d columns, %d in the ring, first step %d (%s), then %d. column c is tick %lld + c * %lld / %lld\n", c->total, c->width, c->step0,
           c->forwardFirst ? "forwards" : "backwards", c->step, (long long)c->start, (long long)c->num, (long long)c->den);
    printf("  %d events are left of the midi%s\n", c->n, c->n > 60 ? ", the first 60:" : ":");
    for (int i = 0; i < MIN(c->n, 60); i++)
        printf("    tick %-6u track %-3d %02X %3d %3d\n", c->ev[i].tick, c->ev[i].track, c->ev[i].st, c->ev[i].a, c->ev[i].b);
}

// a crash is a bug too, but it can't be made smaller. the seed may need some tries when it is about threads
static volatile uint64_t crashSeed;
static void say_seed(void)
{
    char text[96];
    const int n = snprintf(text, sizeof(text), "\nseed %llu: crashed\n", (unsigned long long)crashSeed);
    if (write(STDOUT_FILENO, text, (size_t)n) < 0) {}
    unlink(path);
}
#ifdef __SANITIZE_ADDRESS__
void __sanitizer_set_death_callback(void (*fn)(void));
static void catch_crashes(void) { __sanitizer_set_death_callback(say_seed); } // it says more itself
#else
static void crashed(int sig) { say_seed(); signal(sig, SIG_DFL); raise(sig); }
static void catch_crashes(void) { signal(SIGSEGV, crashed); signal(SIGBUS, crashed); signal(SIGABRT, crashed); signal(SIGFPE, crashed); }
#endif

static double percent(int64_t a, int64_t of) { return of ? 100.0 * (double)a / (double)of : 0.0; }

int main(int argc, char** argv)
{
    uint64_t seed = 1;
    int64_t cases = 0;
    double seconds = 30.0;
    int transparency = -1, most = 1, bugs = 0;
    for (int i = 1; i < argc; i += 2)
    {
        if (i + 1 < argc && !strcmp(argv[i], "-s")) seed = strtoull(argv[i + 1], NULL, 10);
        else if (i + 1 < argc && !strcmp(argv[i], "-n")) cases = atoll(argv[i + 1]);
        else if (i + 1 < argc && !strcmp(argv[i], "-t")) seconds = atof(argv[i + 1]);
        else if (i + 1 < argc && !strcmp(argv[i], "-a")) transparency = atoi(argv[i + 1]);
        else if (i + 1 < argc && !strcmp(argv[i], "-b")) most = atoi(argv[i + 1]);
        else
        {
            puts("usage: fuzz_backwards [-t seconds (30)] [-s first seed (1)] [-n midis, instead of a time] [-a 0 or 1: never or always transparency] [-b bugs until it stops (1)]\n"
                 "to look at one seed again: -s seed -n 1");
            return 2;
        }
    }
    timer_calibrate();
    snprintf(path, sizeof(path), "%s/fuzz_backwards.%d.mid", access("/dev/shm", W_OK) == 0 ? "/dev/shm" : "/tmp", (int)getpid());
    catch_crashes();
    const double start = get_time();
    int64_t done = 0;
    for (; bugs < most && (cases ? done < cases : get_time() - start < seconds); done++, seed++)
    {
        crashSeed = seed;
        Case c = make_case(seed, transparency);
        Bug b = check(&c, seed);
        if (b.found)
        {
            bugs++;
            quiet = total;
            shrink(&c, seed, &b);
            total = quiet;
            report(&c, seed, &b);
        }
        free(c.ev);
    }
    unlink(path);
    printf("\n%lld midis in %.1f s, the next seed is %llu. %d bug%s\n", (long long)done, get_time() - start, (unsigned long long)seed, bugs, bugs == 1 ? "" : "s");
    printf("backwards: %s cells", AddCommas(total.cells));
    printf(", %s with a note", AddCommas(total.sound));
    printf(", %s missing from before it looks\n", AddCommas(total.missing));
    printf("forwards: %s cells", AddCommas(total.forward));
    printf(", %lld of %lld sweeps by threads\n", (long long)total.parallel, (long long)total.sweeps);
    if (total.blendFirst + total.blendLater)
        printf("  transparency: %lld cells forwards checked, %s of first columns backwards. of the later ones %.3f%% are off by more than 5 of 255, %.3f%% 16, %.3f%% 64, %.3f%% 128\n",
               (long long)total.blendForward, AddCommas(total.blendFirst), percent(total.blendOff[0], total.blendLater), percent(total.blendOff[1], total.blendLater),
               percent(total.blendOff[2], total.blendLater), percent(total.blendOff[3], total.blendLater));
    return bugs > 0;
}
