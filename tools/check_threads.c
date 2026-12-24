// check_threads: the parts where threads meet without a lock, for GenMC (https://github.com/MPI-SWS/genmc). it runs a small program in every order
// the C memory model allows, also those this cpu never does. see check_threads.sh, which takes the functions out of the sources
// (clock.inc, queue.inc, live.inc, take.inc), so this is about the code as it is. the numbers with a point in it are whole ones here
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#define double int64_t
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

#if defined(CLOCK) || defined(CLOCK_START)
// ---- the clock for the screen: line_put and clock_visual of playback_thread.c --------------------------------------------------------
// line n is {n, 10 n, 100 n, 1000 n}, and when the clock was looked at at time n line n was there. so the screen may not see
//   a line that is made of two, or one that is older than `last` says
#define onesixtyh 1
#define START 1000 // the time in clock_start, its line is {START, 0, 0, 0}
static double now, last, tick, bpm, tickscale;
static int64_t current_clock, ppq;
static volatile int paused;
static _Atomic int64_t pending_skip;
static double get_time(void) { return START; }
#define SAW_LINE do {                                                                                   \
        const int64_t n = time == START ? 0 : time;                                                     \
        assert(from == 10 * n && scale == 100 * n && end == 1000 * n && "a line made of two");          \
        assert(time >= looked && "a line that is older than the last look at the clock");               \
    } while (0)
#include "clock.inc"

static void look(int64_t n) // clock_getTick
{
    now = n;
    tick = 10 * n;
    line_put(100 * n, 1000 * n);
    __atomic_store(&last, &now, __ATOMIC_RELEASE);
}
static void* player(void* arg)
{
#ifdef CLOCK_START
    clock_start();
#else
    look(2);
    look(3);
#endif
    return arg;
}
static void* screen(void* arg)
{
    clock_visual();
    clock_visual();
    return arg;
}
int main(void)
{
    pthread_t a, b;
    look(1);
    pthread_create(&a, NULL, player, NULL);
    pthread_create(&b, NULL, screen, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    return 0;
}

#else
// ---- the queues of the synth as a library: live_queue_get, live_push and the loop of live_make_slice in live.h ------------------------
#include <string.h>
#define LIVE_QUEUE 2u // full is what is interesting
#define LIVE_MERGE 4
#define TO 100        // the end of the slice, everything that is sent is before it
struct timespec { long tv_sec, tv_nsec; };
static void nanosleep(const struct timespec* t, void* rest) { (void)t; (void)rest; }
typedef int pthread_key_t;
#define pthread_setspecific(key, queue) (void)0 // the senders below call live_give_back themselves
static _Atomic uint32_t clockTick;
#define LIVE_TICKS() (atomic_fetch_add(&clockTick, 1) + 1)
#include "queue.inc"

static LiveQueue pool[3]; // in place of calloc
static _Atomic uint64_t poolEvents[3][LIVE_QUEUE];
static _Atomic int poolUsed;
static LiveQueue* new_queue(void)
{
    const int n = atomic_fetch_add(&poolUsed, 1);
    assert(n < 3);
    pool[n].events = poolEvents[n];
    return &pool[n];
}
#include "live.inc"

static int taken[2], all; // per sender the events so far
#define TAKE do {                                                                                       \
        const uint32_t who = message >> 8, n = message & 0xFF;                                          \
        assert(age == TO - (int32_t)n && "the time of another event");                                  \
        assert(n == (uint32_t)taken[who] + 1 && "an event is lost, there twice or in the wrong order"); \
        taken[who]++;                                                                                   \
        all++;                                                                                          \
    } while (0)
static void take(void)
{
    const uint64_t to = TO;
#include "take.inc"
}

#ifndef SENDS0
#define SENDS0 2
#endif
#ifndef SENDS1
#define SENDS1 1
#endif
static void setup(void)
{
    atomic_store(&liveIn.running, 1);
#ifdef WRAP
    // a queue somebody has given back, the numbers of its events are about to wrap
    LiveQueue* q = new_queue();
    q->put = 0xFFFFFFFFu;
    q->room = q->put + LIVE_QUEUE;
    atomic_init(&q->written, q->put);
    atomic_init(&q->taken, q->put);
    atomic_store(&liveIn.first, q);
#endif
}

#ifdef STOP
// somebody still sends while TerminateKDMAPIStream stops everything: nobody makes room any more, and the sender has to come back all the same
static void* sender(void* arg)
{
    for (int n = 0; n < SENDS0; n++) liveSend(0x90);
    return arg;
}
static void* stop(void* arg)
{
    atomic_store(&liveIn.running, 0);
    return arg;
}
int main(void)
{
    pthread_t a, b;
    setup();
    pthread_create(&a, NULL, sender, NULL);
    pthread_create(&b, NULL, stop, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    return 0;
}
#else
// a sender that begins after the other one has ended gets its queue
static void* sender(void* arg)
{
    const uint32_t who = (uint32_t)(uintptr_t)arg, count = who ? SENDS1 : SENDS0;
    LiveQueue* q = live_queue_get();
    for (uint32_t n = 1; n <= count; n++) live_push(q, n, who << 8 | n);
    live_give_back(q);
    return arg;
}
static void* synth(void* arg)
{
    take();
    take();
    return arg;
}
int main(void)
{
    pthread_t a, b, s;
    setup();
    pthread_create(&a, NULL, sender, (void*)0);
    pthread_create(&b, NULL, sender, (void*)1);
    pthread_create(&s, NULL, synth, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    pthread_join(s, NULL);
    take(); // what is left
    take();
    assert(all == SENDS0 + SENDS1 && "an event is lost");
    return 0;
}
#endif
#endif
