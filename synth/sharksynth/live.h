// live.h - gives the synth notes and events that are sent in while it plays, from any thread. see input.h
//
// an event gets the time at which it is sent and goes into the queue of its thread. for every block the synth renders, the events of the last 10.7 ms are made
// into a slice, each at its place inside of the block: the time between two notes stays as it was sent, and is not rounded to blocks.
// a note that also ends in the block has an end, all others are open until the late off comes
#ifndef SHARKSYNTH_LIVE_H
#define SHARKSYNTH_LIVE_H
#include "input.h"
#include "../../playback/timer.h"
#include <pthread.h>

#define LIVE_QUEUE (1u << 20)       // events for each thread, a power of two (8 bytes each)
#define LIVE_MERGE 64               // threads whose events go into one block, those of others wait
#define LIVE_BLOCK ((double)BLOCK / RATE)
#define LIVE_SPARE 0.001            // seconds the end of a slice stays behind the clock at least
#define LIVE_BEHIND 0.06            // ... and at most: the synth was held up, what has piled up is played at once
#define LIVE_REBASE 64.0            // seconds after which the positions start from 0 again, as floats they would get too coarse
#define LIVE_RESET 0xFFu            // system reset, as in midi. the next byte is a SYSTEM_...
// what a sysex sets goes through the queue as these, midi leaves them undefined. the other 24 bits:
#define LIVE_PARAM 0xF4u            // value 14 bits, channel 4, which one
#define LIVE_MASTER 0xF5u           // value 14 bits, which one
#define LIVE_DRUM 0xFDu             // value 12 bits, key 7, drum map

// ---- time ----
// the counter of the cpu where it runs evenly (about 15 ns a tick, and quicker to read than the clock), else the clock. an event has the lower 32 bits
#ifndef LIVE_TICKS
    #if defined(__x86_64__) || defined(__i386__)
        #define LIVE_TSC
        #include <cpuid.h>
        #include <x86intrin.h>
        static int liveTsc; // set before anything is sent
        #define LIVE_TICKS() (liveTsc ? __rdtsc() >> 6 : (uint64_t)(get_time() * 6e7))
    #else
        #define LIVE_TICKS() ((uint64_t)(get_time() * 6e7))
    #endif
#endif
static double liveTicksPerSec;

static void live_ticks_init(void)
{
    if (liveTicksPerSec > 0.0) return;
#ifdef LIVE_TSC
    unsigned a, b, c, d;
    liveTsc = __get_cpuid(0x80000000u, &a, &b, &c, &d) && a >= 0x80000007u && __get_cpuid(0x80000007u, &a, &b, &c, &d) && (d & (1u << 8));
#endif
    double time[2] = {0};
    uint64_t tick[2] = {0};
    for (int side = 0; side < 2; side++)
    {
        if (side) os_sleep_ms(5);
        double least = 1.0;
        for (int n = 0; n < 32; n++) // the reading that took the shortest, the others were interrupted
        {
            const double before = get_time();
            const uint64_t t = LIVE_TICKS();
            const double took = get_time() - before;
            if (took < least) { least = took; time[side] = before + took * 0.5; tick[side] = t; }
        }
    }
    liveTicksPerSec = (double)(tick[1] - tick[0]) / (time[1] - time[0]);
}

// ---- the queues ----
// a thread gets one with its first event and gives it back when it ends. they are not freed: somebody may still be sending while the synth stops
typedef struct LiveQueue
{
    _Atomic uint64_t* events;   // tick << 32 | message
    struct LiveQueue* next;
    _Atomic int owned;
    uint32_t put, room;         // the sender's: how many it has written, and up to where there is room for sure
    _Alignas(64) _Atomic uint32_t written;
    _Alignas(64) _Atomic uint32_t taken;
    uint32_t end;               // the audio thread's: how far it reads in this block
} LiveQueue;
static struct
{
    _Atomic(LiveQueue*) first;
    _Atomic int running;
    int hasKey;
    pthread_key_t key;
} liveIn;
#if defined(_WIN32) || defined(_WIN64) // for every event, see tls.h
    #include "../../misc/tls.h"
    static unsigned long liveSlot = TLS_NO_SLOT;
    #define LIVE_MINE() ((LiveQueue*)TlsGetValue(liveSlot))
    #define LIVE_MINE_SET(q) TlsSetValue(liveSlot, (q))
#else
    static __thread LiveQueue* liveMine;
    #define LIVE_MINE() liveMine
    #define LIVE_MINE_SET(q) (liveMine = (q))
#endif

typedef struct { Note note; uint8_t key; uint32_t next; } LiveNote; // next: the next note of the same channel and key in this block

static struct
{
    unsigned gen;
    double pos;                 // of the next slice
    uint64_t from;              // the tick its events begin at, 0: there was no slice yet
    int64_t least;              // how far the ends of the last slices were behind the clock, the smallest one
    int slices;
    LiveNote* notes;
    FeedLate* late;
    uint32_t capNotes, capLate;
    uint32_t held[2048];        // notes that are held, by channel << 7 | key
    struct { uint32_t first, last, count; } open[2048]; // LiveNotes without an end, index + 1
} live;

static void inputRebase(float sec); // moves all moments the synth has kept back by sec

static void live_give_back(void* queue) { atomic_store_explicit(&((LiveQueue*)queue)->owned, 0, memory_order_release); }
#ifdef __GNUC__
// a thread that ends after the library is unloaded must not come here
__attribute__((destructor)) static void live_unload(void)
{
    if (liveIn.hasKey) pthread_key_delete(liveIn.key);
#ifdef TLS_NO_SLOT
    if (liveSlot != TLS_NO_SLOT) TlsFree(liveSlot);
#endif
}
#endif

// the first event of a thread
__attribute__((noinline, cold)) static LiveQueue* live_queue_get(void)
{
    LiveQueue* q = atomic_load_explicit(&liveIn.first, memory_order_acquire);
    for (; q; q = q->next)
    {
        int no = 0;
        if (atomic_compare_exchange_strong_explicit(&q->owned, &no, 1, memory_order_acquire, memory_order_relaxed)) break;
    }
    if (!q)
    {
        char* room = calloc(1, sizeof(*q) + 64);
        feed_need(room);
        q = (LiveQueue*)(room + (64 - (uintptr_t)room % 64));
        q->events = calloc(LIVE_QUEUE, sizeof(*q->events));
        feed_need((void*)q->events);
        q->room = LIVE_QUEUE;
        atomic_store_explicit(&q->owned, 1, memory_order_relaxed);
        q->next = atomic_load_explicit(&liveIn.first, memory_order_relaxed);
        while (!atomic_compare_exchange_weak_explicit(&liveIn.first, &q->next, q, memory_order_release, memory_order_relaxed)) {}
    }
    pthread_setspecific(liveIn.key, q);
    LIVE_MINE_SET(q);
    return q;
}

// the queue is full. 0: the synth is being stopped, nobody will make room
__attribute__((noinline, cold)) static int live_wait(LiveQueue* q)
{
    uint32_t taken;
    while (q->put - (taken = atomic_load_explicit(&q->taken, memory_order_acquire)) >= LIVE_QUEUE) // the synth empties it every few ms
    {
        if (!atomic_load_explicit(&liveIn.running, memory_order_acquire)) return 0;
        os_sleep_us(200);
    }
    q->room = taken + LIVE_QUEUE;
    return 1;
}

static inline void live_push(LiveQueue* q, uint32_t tick, uint32_t message)
{
    if (__builtin_expect(q->put == q->room, 0) && !live_wait(q)) return;
    atomic_store_explicit(&q->events[q->put & (LIVE_QUEUE - 1)], (uint64_t)tick << 32 | message, memory_order_relaxed);
    atomic_store_explicit(&q->written, ++q->put, memory_order_release);
}

// a short midi message, as in midiOutShortMsg
static inline void liveSend(uint32_t message)
{
    if (!atomic_load_explicit(&liveIn.running, memory_order_acquire)) return;
    const uint32_t tick = (uint32_t)LIVE_TICKS();
    LiveQueue* q = LIVE_MINE();
    if (__builtin_expect(!q, 0)) q = live_queue_get();
    live_push(q, tick, message);
}

// an event of a sysex, see params.h
static void live_event(float sec, int type, int channel, int cc, int value)
{
    (void)sec;
    const uint32_t v = (uint32_t)value << 8, ch = (uint32_t)channel, n = (uint32_t)cc;
    if (type == MIDI_EV_SYS_RESET) liveSend(LIVE_RESET | v);
    else if (type == MIDI_EV_CC) liveSend(0xB0 | ch | n << 8 | v << 8);
    else if (type == MIDI_EV_PROGRAM) liveSend(0xC0 | ch | v);
    else if (type == MIDI_EV_PARAM) liveSend(LIVE_PARAM | v | ch << 22 | n << 26);
    else if (type == MIDI_EV_MASTER) liveSend(LIVE_MASTER | v | n << 22);
    else if (type == MIDI_EV_DRUM) liveSend(LIVE_DRUM | v | n << 20 | ch << 27);
}

static void* live_grow(void* p, uint32_t* cap, uint32_t need, size_t size)
{
    if (need < *cap) return p;
    *cap = *cap * 2 + 4096;
    p = realloc(p, *cap * size);
    feed_need(p);
    return p;
}

static void live_release(uint32_t ck, float at, uint32_t* numLate)
{
    if (!live.held[ck]) return;
    if (live.held[ck]-- == live.open[ck].count) // all the older ones have ended
    {
        LiveNote* n = &live.notes[live.open[ck].first - 1];
        const float ms = (at - n->note.at) * 1000.f + 0.5f;
        n->note.meta = (n->note.meta & ~NOTE_DURATION_MAX) | (ms < 1.f ? 1 : (uint32_t)ms);
        live.open[ck].first = n->next;
        live.open[ck].count--;
        return;
    }
    live.late = live_grow(live.late, &live.capLate, *numLate, sizeof(*live.late));
    live.late[(*numLate)++] = (FeedLate){ (float)(live.pos + at), (uint16_t)ck };
}

// ticks from the next event of a queue to the end of the slice, <= 0: it belongs into a later one
static inline int32_t live_age(const LiveQueue* q, uint32_t i, uint64_t to)
{
    return (int32_t)((uint32_t)to - (uint32_t)(atomic_load_explicit(&q->events[i & (LIVE_QUEUE - 1)], memory_order_relaxed) >> 32));
}

// the slice for the next block, of the events up to tick `to`
static FeedSlice* live_make_slice(uint64_t to)
{
    if (live.pos >= LIVE_REBASE)
    {
        live.pos -= LIVE_REBASE;
        inputRebase((float)LIVE_REBASE);
    }
    const double perTick = to > live.from ? LIVE_BLOCK / (double)(to - live.from) : 0.0;
    const float latest = nextafterf((float)FEED_LIMIT, 0.f);
    uint32_t numNotes = 0, numLate = 0;
    uint32_t count[129] = {0}, countLate[129] = {0};
    memset(live.open, 0, sizeof(live.open));
    float sec = live.pos > 0.0 ? -1.f / RATE : 0.f; // from the start of the block on, where the last limit was
    // what is there now and no more, whoever goes on sending could keep this going for ever
    LiveQueue* active[LIVE_MERGE];
    int numActive = 0;
    for (LiveQueue* q = atomic_load_explicit(&liveIn.first, memory_order_acquire); q && numActive < LIVE_MERGE; q = q->next)
    {
        q->end = atomic_load_explicit(&q->written, memory_order_acquire);
        if (q->end != atomic_load_explicit(&q->taken, memory_order_relaxed)) active[numActive++] = q;
    }
    while (numActive)
    {
        // the queue with the oldest event, for as long as it has the oldest one
        int best = 0;
        int32_t age = 0, next = 0; // next: the age of the oldest one in the others
        for (int n = 0; n < numActive; n++)
        {
            const int32_t a = live_age(active[n], atomic_load_explicit(&active[n]->taken, memory_order_relaxed), to);
            if (a > age) { next = age; age = a; best = n; }
            else if (a > next) next = a;
        }
        if (age <= 0) break;
        LiveQueue* q = active[best];
        uint32_t i = atomic_load_explicit(&q->taken, memory_order_relaxed);
        for (; i != q->end && (age = live_age(q, i, to)) > 0 && age >= next; i++)
        {
            const uint32_t message = (uint32_t)atomic_load_explicit(&q->events[i & (LIVE_QUEUE - 1)], memory_order_relaxed);
            const float at = (float)(FEED_LIMIT - age * perTick);
            if (at > sec) sec = at < latest ? at : latest; // one that came too late for its block is before the start
            const float when = (float)(live.pos + sec);
            const uint32_t status = message & 0xFF, a = message >> 8 & 127, b = message >> 16 & 127, ch = status & 15, ck = ch << 7 | a;
            switch (status & 0xF0)
            {
            case 0x90:
                if (b)
                {
                    live.notes = live_grow(live.notes, &live.capNotes, numNotes, sizeof(*live.notes));
                    live.notes[numNotes] = (LiveNote){ { sec, NOTE_DURATION_MAX | NOTE_META(synthFullVelocity ? 127 : b, ch) }, (uint8_t)a, 0 };
                    if (live.open[ck].count++) live.notes[live.open[ck].last - 1].next = numNotes + 1;
                    else live.open[ck].first = numNotes + 1;
                    live.open[ck].last = ++numNotes;
                    live.held[ck]++;
                    count[a + 1]++;
                    break;
                }
                // fall through
            case 0x80: live_release(ck, sec, &numLate); break;
            case 0xA0: feed_event(when, MIDI_EV_KEY_PRESSURE, (int)ch, (int)a, (int)b); break;
            case 0xB0: feed_event(when, MIDI_EV_CC, (int)ch, (int)a, (int)b); break;
            case 0xC0: feed_event(when, MIDI_EV_PROGRAM, (int)ch, 0, (int)a); break;
            case 0xD0: feed_event(when, MIDI_EV_PRESSURE, (int)ch, 0, (int)a); break;
            case 0xE0: feed_event(when, MIDI_EV_PITCH, (int)ch, 0, (int)(a | b << 7)); break;
            case 0xF0:
                if (status == LIVE_RESET) feed_event(when, MIDI_EV_SYS_RESET, 0, 0, (int)a);
                else if (status == LIVE_PARAM) feed_event(when, MIDI_EV_PARAM, message >> 22 & 15, message >> 26, message >> 8 & 0x3FFF);
                else if (status == LIVE_MASTER) feed_event(when, MIDI_EV_MASTER, 0, message >> 22 & 127, message >> 8 & 0x3FFF);
                else if (status == LIVE_DRUM) feed_event(when, MIDI_EV_DRUM, message >> 27 & 3, message >> 20 & 127, message >> 8 & 0xFFF);
                break;
            }
        }
        atomic_store_explicit(&q->taken, i, memory_order_release);
        if (i == q->end) active[best] = active[--numActive];
    }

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
    live_ticks_init();
#ifdef TLS_NO_SLOT
    if (liveSlot == TLS_NO_SLOT && (liveSlot = TlsAlloc()) == TLS_NO_SLOT) return 0;
#endif
    if (!liveIn.hasKey) liveIn.hasKey = pthread_key_create(&liveIn.key, live_give_back) == 0;
    feedSong.held = live.held;
    return liveIn.hasKey && input_start();
}

static unsigned feedRequest(int64_t tick)
{
    (void)tick;
    memset(live.held, 0, sizeof(live.held));
    live.pos = 0.0;
    live.from = 0;
    for (LiveQueue* q = atomic_load_explicit(&liveIn.first, memory_order_acquire); q; q = q->next) // what is still there from before
        atomic_store_explicit(&q->taken, atomic_load_explicit(&q->written, memory_order_acquire), memory_order_release);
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
    const uint64_t now = LIVE_TICKS();
    const int64_t block = (int64_t)(LIVE_BLOCK * liveTicksPerSec), spare = (int64_t)(LIVE_SPARE * liveTicksPerSec);
    if (live.from > now + (uint64_t)(block * 100)) live.from = 0; // the computer slept, the counter began again
    if (!live.from) { live.from = now - (uint64_t)block; live.least = INT64_MAX; live.slices = 0; }
    uint64_t to = live.from + (uint64_t)block;
    if (live.slices > 200 && live.least > 2 * spare) to += (uint64_t)(block / 200); // further behind than it has to be
    const int64_t behind = (int64_t)(now - to);
    if (behind < 0) to = now;
    if (behind > (int64_t)(LIVE_BEHIND * liveTicksPerSec)) to = now - (uint64_t)spare;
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
    free(live.notes);
    free(live.late);
    input.events = NULL;
    memset((void*)&live, 0, sizeof(live));
}
#endif
