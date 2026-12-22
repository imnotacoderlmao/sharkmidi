// live.h - gives the synth notes and events that are sent in while it plays, from any thread. see input.h
//
// an event gets the time at which it is sent and goes into a queue. for every block the synth renders, the events of the last 10.7 ms are made
// into a slice, each at its place inside of the block: the time between two notes stays as it was sent, and is not rounded to blocks.
// a note that also ends in the block has an end, all others are open until the late off comes
#ifndef SHARKSYNTH_LIVE_H
#define SHARKSYNTH_LIVE_H
#include "input.h"
#include "../../playback/timer.h"

#define LIVE_QUEUE (1u << 20)       // events, a power of two (16 bytes each)
#define LIVE_BLOCK ((double)BLOCK / RATE)
#define LIVE_SPARE 0.001            // seconds the end of a slice stays behind the clock at least
#define LIVE_BEHIND 0.06            // ... and at most: the synth was held up, what has piled up is played at once
#define LIVE_REBASE 64.0            // seconds after which the positions start from 0 again, as floats they would get too coarse
#define LIVE_RESET 0xFFu            // system reset, as in midi

typedef struct { double time; uint32_t message; _Atomic uint32_t turn; } LiveEvent; // turn: index + 1 once it is written
typedef struct { Note note; uint8_t key; uint32_t next; } LiveNote; // next: the next note of the same channel and key in this block

static struct
{
    LiveEvent* queue;
    _Atomic uint32_t written, taken;
    _Atomic int running;

    // the audio thread's own
    unsigned gen;
    double pos;                 // of the next slice
    double from;                // the time its events begin at, 0: there was no slice yet
    double least;               // how far the ends of the last slices were behind the clock, the smallest one
    int slices;
    LiveNote* notes;
    FeedLate* late;
    uint32_t capNotes, capLate;
    uint32_t held[2048];        // notes that are held, by channel << 7 | key
    struct { uint32_t first, last, count; } open[2048]; // LiveNotes without an end, index + 1
} live;

static void inputRebase(float sec); // moves all moments the synth has kept back by sec

static void live_push(double time, uint32_t message)
{
    const uint32_t i = atomic_fetch_add_explicit(&live.written, 1, memory_order_relaxed);
    while (i - atomic_load_explicit(&live.taken, memory_order_acquire) >= LIVE_QUEUE) // full. the synth empties it every few ms
    {
        const struct timespec wait = { 0, 200000L };
        if (!atomic_load_explicit(&live.running, memory_order_acquire)) return; // nobody will
        nanosleep(&wait, NULL);
    }
    LiveEvent* e = &live.queue[i & (LIVE_QUEUE - 1)];
    e->time = time;
    e->message = message;
    atomic_store_explicit(&e->turn, i + 1, memory_order_release);
}

// a short midi message, as in midiOutShortMsg
static void liveSend(uint32_t message)
{
    if (atomic_load_explicit(&live.running, memory_order_acquire)) live_push(get_time(), message);
}

static void* live_grow(void* p, uint32_t* cap, uint32_t need, size_t size)
{
    if (need < *cap) return p;
    *cap = *cap * 2 + 4096;
    p = realloc(p, *cap * size);
    feed_need(p);
    return p;
}

static void live_release(uint32_t ck, float sec, uint32_t* numLate)
{
    if (!live.held[ck]) return;
    if (live.held[ck]-- == live.open[ck].count) // all the older ones have ended
    {
        LiveNote* n = &live.notes[live.open[ck].first - 1];
        const float ms = (sec - n->note.startSec) * 1000.f + 0.5f;
        n->note.meta = (n->note.meta & ~NOTE_DURATION_MAX) | (ms < 1.f ? 1 : (uint32_t)ms);
        live.open[ck].first = n->next;
        live.open[ck].count--;
        return;
    }
    live.late = live_grow(live.late, &live.capLate, *numLate, sizeof(*live.late));
    live.late[(*numLate)++] = (FeedLate){ sec, (uint16_t)ck };
}

// the slice for the next block, of the events up to time `to`
static FeedSlice* live_make_slice(double to)
{
    if (live.pos >= LIVE_REBASE)
    {
        live.pos -= LIVE_REBASE;
        inputRebase((float)LIVE_REBASE);
    }
    const double from = live.from, perSec = to > from ? LIVE_BLOCK / (to - from) : 0.0;
    const float limit = feed_slice_limit(live.pos), latest = nextafterf(limit, 0.f);
    const double start = live.pos - 1.0 / RATE; // where the last limit was
    uint32_t i = atomic_load_explicit(&live.taken, memory_order_relaxed), numNotes = 0, numLate = 0;
    uint32_t count[129] = {0}, countLate[129] = {0};
    memset(live.open, 0, sizeof(live.open));
    float sec = (float)fmax(start, 0.0);
    // no more than fits: whoever waits for room could go on for ever
    for (const uint32_t end = i + LIVE_QUEUE; i != end; i++)
    {
        const LiveEvent* e = &live.queue[i & (LIVE_QUEUE - 1)];
        if (atomic_load_explicit(&e->turn, memory_order_acquire) != i + 1 || e->time >= to) break;
        const float at = (float)(start + (e->time - from) * perSec);
        if (at > sec) sec = at < latest ? at : latest; // several threads may be a little out of order
        const uint32_t status = e->message & 0xFF, a = e->message >> 8 & 127, b = e->message >> 16 & 127, ch = status & 15, ck = ch << 7 | a;
        switch (status & 0xF0)
        {
        case 0x90:
            if (b)
            {
                live.notes = live_grow(live.notes, &live.capNotes, numNotes, sizeof(*live.notes));
                live.notes[numNotes] = (LiveNote){ { sec, NOTE_DURATION_MAX | b << 17 | ch << 24 }, (uint8_t)a, 0 };
                if (live.open[ck].count++) live.notes[live.open[ck].last - 1].next = numNotes + 1;
                else live.open[ck].first = numNotes + 1;
                live.open[ck].last = ++numNotes;
                live.held[ck]++;
                count[a + 1]++;
                break;
            }
            // fall through
        case 0x80: live_release(ck, sec, &numLate); break;
        case 0xB0: feed_event(sec, MIDI_EV_CC, (int)ch, (int)a, (int)b); break;
        case 0xC0: feed_event(sec, MIDI_EV_PROGRAM, (int)ch, 0, (int)a); break;
        case 0xD0: feed_event(sec, MIDI_EV_PRESSURE, (int)ch, 0, (int)a); break;
        case 0xE0: feed_event(sec, MIDI_EV_PITCH, (int)ch, 0, (int)(a | b << 7)); break;
        case 0xF0:
            if (status == LIVE_RESET) feed_event(sec, MIDI_EV_SYS_RESET, 0, 0, 0);
            break;
        }
    }
    atomic_store_explicit(&live.taken, i, memory_order_release);

    // sorted by key
    FeedSlice* s = feed_slice_new(numNotes);
    s->gen = live.gen;
    s->pos = live.pos;
    s->evStart = input.evStart;
    for (int key = 0; key < 128; key++) count[key + 1] += count[key];
    memcpy(s->first, count, sizeof(count));
    for (uint32_t n = 0; n < numNotes; n++) s->notes[count[live.notes[n].key]++] = live.notes[n].note;

    if (numLate)
    {
        s->late = malloc(numLate * sizeof(*s->late));
        feed_need(s->late);
        for (uint32_t n = 0; n < numLate; n++) countLate[(live.late[n].ck & 127) + 1]++;
        for (int key = 0; key < 128; key++) countLate[key + 1] += countLate[key];
        memcpy(s->lateFirst, countLate, sizeof(countLate));
        // from the last one on, to know how many are still held after each
        static uint32_t after[2048];
        for (uint32_t n = numLate; n-- > 0;)
        {
            const uint32_t ck = live.late[n].ck;
            s->late[--countLate[(ck & 127) + 1]] = (LateOff){ live.late[n].sec, (uint16_t)(ck & 127), (uint16_t)(ck >> 7), live.held[ck] + after[ck]++ };
        }
        for (uint32_t n = 0; n < numLate; n++) after[live.late[n].ck] = 0;
    }
    else memset(s->lateFirst, 0, sizeof(s->lateFirst));
    live.pos += LIVE_BLOCK;
    live.from = to;
    return s;
}

// what the audio thread calls ----
static int feedStart(void)
{
    if (!live.queue) live.queue = calloc(LIVE_QUEUE, sizeof(*live.queue));
    feedSong.held = live.held;
    return live.queue && input_start();
}

static unsigned feedRequest(int64_t tick)
{
    (void)tick;
    memset(live.held, 0, sizeof(live.held));
    live.pos = live.from = 0.0;
    input.evStart = atomic_load(&input.evWritten);
    return ++live.gen;
}

static void feedGive(FeedSlice* s) { feed_slice_free(s); }

// the clock of the sound card and the one of the events are not the same, and blocks are asked for at irregular times, often two at once. the end of the
// slices is kept just so far behind that nothing which belongs into them is still to come
static FeedSlice* feedTake(unsigned gen, FeedSlice* done)
{
    (void)gen;
    feed_slice_free(done);
    const double now = get_time();
    if (live.from == 0.0) { live.from = now - LIVE_BLOCK; live.least = 1.0; live.slices = 0; }
    double to = live.from + LIVE_BLOCK;
    if (live.slices > 200 && live.least > 2 * LIVE_SPARE) to += LIVE_BLOCK * 0.005; // further behind than it has to be
    const double behind = now - to;
    if (behind < 0.0) to = now;
    if (behind > LIVE_BEHIND) to = now - LIVE_SPARE;
    if (behind < live.least) live.least = behind;
    if (++live.slices > 400) { live.slices = 201; live.least = behind; }
    if (to < live.from) to = live.from;
    return live_make_slice(to);
}

// after the audio thread is gone
static void liveFree(void)
{
    while (input.spare)
    {
        FeedSlice* s = input.spare;
        input.spare = s->next;
        free(s->notes);
        free(s);
    }
    input.numSpare = 0;
    free(input.events);
    free(live.queue);
    free(live.notes);
    free(live.late);
    input.events = NULL;
    memset((void*)&live, 0, sizeof(live));
}
#endif
