// check_threads: the parts where threads meet without a lock, for GenMC (https://github.com/MPI-SWS/genmc). it runs a small program in every order
// the C memory model allows, also those this cpu never does. see check_threads.sh, which takes the functions out of the sources
// (clock.inc, live.inc), so this is about the code as it is. the numbers with a point in it are whole ones here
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
// ---- the queue of the synth as a library: live_push and the loop of live_make_slice in live.h ----------------------------------------
#undef LIVE_QUEUE
#define LIVE_QUEUE 2u // full is what is interesting
#ifndef FROM
#define FROM 0u     // the number of the first event. 0xFFFFFFFE: they wrap
#endif
struct timespec { long tv_sec, tv_nsec; };
static void nanosleep(const struct timespec* t, void* rest) { (void)t; (void)rest; }
static double get_time(void) { return 0; }
#include "live.inc"

static int taken[2], all; // per sender the events so far
#define TAKE do {                                                                                       \
        const uint32_t who = e->message >> 8, n = e->message & 0xFF;                                    \
        assert(e->time == 7 * (int64_t)e->message && "the time of another event");                      \
        assert(n == (uint32_t)taken[who] + 1 && "an event is lost, there twice or in the wrong order"); \
        taken[who]++;                                                                                   \
        all++;                                                                                          \
    } while (0)
static void take(void)
{
    const double to = INT64_MAX;
    uint32_t i = atomic_load_explicit(&live.taken, memory_order_relaxed);
#include "take.inc"
}

static void setup(void)
{
    live.queue = malloc(LIVE_QUEUE * sizeof(LiveEvent));
    for (uint32_t i = 0; i < LIVE_QUEUE; i++) atomic_init(&live.queue[i].turn, FROM ? FROM + i - LIVE_QUEUE + 1 : 0); // as the round before left it
    atomic_init(&live.written, FROM);
    atomic_init(&live.taken, FROM);
    atomic_init(&live.running, 1);
}

#ifdef STOP
// somebody still sends while TerminateKDMAPIStream (engine_stop, liveFree) takes everything away
static void* sender(void* arg) { liveSend(0x90); return arg; }
int main(void)
{
    pthread_t a;
    setup();
    pthread_create(&a, NULL, sender, NULL);
    atomic_store(&live.running, 0);
    free(live.queue);
    live.queue = NULL;
    pthread_join(a, NULL);
    return 0;
}
#else
#ifndef SENDS0
#define SENDS0 2
#define SENDS1 2
#endif
static void* sender(void* arg)
{
    const uint32_t who = (uint32_t)(uintptr_t)arg, count = who ? SENDS1 : SENDS0;
    for (uint32_t n = 1; n <= count; n++) live_push(7 * (int64_t)(who << 8 | n), who << 8 | n);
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
    free(live.queue);
    return 0;
}
#endif
#endif
