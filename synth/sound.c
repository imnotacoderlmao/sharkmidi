// also thank conmidi for existing
#include "sound.h"
#include "../playback/playback_thread.h"
#include "../playback/timer.h"
#include "../parse/midistorage.h"
#include "KDMAPI.h"
#include "../misc/util.h"
#include "../misc/console.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

int issynthinitiated = 0, singlethread = 1, voicefetching = 0;
static pthread_t audio_thread;
static atomic_int audio_quit;

// the events go from the playback thread to the audio thread as packets in a byte ring: a 4 byte length, then that many
// bytes of runs (see midistorage.h). a packet is whole runs, so the audio thread can decode it on its own. positions
// count bytes since playback started and only grow, position & RINGBUFFER_MASK is where it is in the ring. the playback
// thread owns ring_w and the audio thread ring_r, so a packet that is not read yet is never written over: what does
// not fit in the room between them is dropped
static uint8_t* ring = NULL;
static uint8_t* packet = NULL;        // the audio thread's copy of the packet it is sending, a packet is never bigger than the ring
// each in a cache line of its own, or the threads wait for each other's writes
static _Alignas(64) _Atomic uint64_t ring_w;
static _Alignas(64) _Atomic uint64_t ring_r;
static _Alignas(64) _Atomic uint64_t ring_flush; // a seek: what is in the ring below this is stale
static _Alignas(64) uint64_t seen_r;  // the playback thread's: ring_r when it last looked, that is only when the room seems to be gone
static uint64_t flushed;              // the playback thread's own copy of it

static inline void ring_put(uint64_t at, const void* src, size_t n)
{
    size_t i = at & RINGBUFFER_MASK, first = RINGBUFFER_SIZE - i;
    if (n <= first)
    {
        memcpy(ring + i, src, n);
        return;
    }
    memcpy(ring + i, src, first);
    memcpy(ring, (const uint8_t*)src + first, n - first);
}

static inline void ring_get(uint64_t at, void* dst, size_t n)
{
    size_t i = at & RINGBUFFER_MASK, first = RINGBUFFER_SIZE - i;
    if (n <= first)
    {
        memcpy(dst, ring + i, n);
        return;
    }
    memcpy(dst, ring + i, first);
    memcpy((uint8_t*)dst + first, ring, n - first);
}

// sends the runs in [p, end), one group of events. when they don't fit in the room the audio thread has left, the last
// ones that do are sent, and since a packet has to start on a run, a run that is cut gets its header (status and third
// byte) put back. a status is the only byte with bit 7 set, so the run a byte is in starts at the last one of those
int Sound_Send(const uint8_t* p, const uint8_t* end)
{
    uint64_t w = atomic_load_explicit(&ring_w, memory_order_relaxed);
    uint64_t r = MAX(seen_r, flushed); // below flushed: the audio thread has not got to the seek yet, what it has left is stale
    if (RINGBUFFER_SIZE - (w - r) < (uint64_t)(end - p) + 4 + 3 + 2)
    {
        seen_r = atomic_load_explicit(&ring_r, memory_order_acquire);
        r = MAX(seen_r, flushed);
    }
    uint64_t room = RINGBUFFER_SIZE - (w - r);
    if (p >= end || room < 4 + 3 + 2) // a packet is 4 bytes of length and a run, that is up to 3 bytes, and the room for a header below
        return 0;
    uint64_t cap = room - 4;
    // the audio thread can't keep up: rather nothing for a moment than a stream of tiny pieces, those cost it more than the events
    if ((uint64_t)(end - p) > cap && room < RINGBUFFER_SIZE / 8)
        return 0;
    const uint8_t* q = p;
    uint8_t head[2];
    uint32_t headn = 0;
    if ((uint64_t)(end - p) > cap)
    {
        q = end - (cap - 2); // room for a header, in case q is in the middle of a run
        const uint8_t* h = q;
        while (h > p && !(*h & 0x80)) h--;
        if (h != q)
        {
            uint32_t st, third;
            const uint8_t* notes = ev_head(h, &st, &third);
            if (q <= notes) q = h; // q is in the header of the run, or right after it: take all of it
            else { headn = (uint32_t)(notes - h); memcpy(head, h, headn); }
        }
    }
    uint32_t len = headn + (uint32_t)(end - q);
    ring_put(w, &len, 4);
    if (headn)
        ring_put(w + 4, head, headn);
    ring_put(w + 4 + headn, q, end - q);
    atomic_store_explicit(&ring_w, w + 4 + len, memory_order_release);
    return 1;
}

void Sound_Flush(void)
{
    flushed = atomic_load_explicit(&ring_w, memory_order_relaxed);
    atomic_store_explicit(&ring_flush, flushed, memory_order_release);
}

// where the audio thread is in the ring, how much of it the playback thread knows to be free again, and ring_w when it last looked
typedef struct { uint64_t r, freed, w; } RingReader;

// sends the next packet, 0 when there is none
static int send_packet(RingReader* a)
{
    uint64_t flush = atomic_load_explicit(&ring_flush, memory_order_acquire);
    if (a->r < flush) a->r = flush;
    if (a->r >= a->w) a->w = atomic_load_explicit(&ring_w, memory_order_acquire);
    uint32_t len = 0;
    const int sent = a->r != a->w;
    if (sent)
    {
        ring_get(a->r, &len, 4);
        if ((uint64_t)len + 4 > a->w - a->r) // not a packet, drop everything that is there
        {
            a->r = a->w;
            len = 0;
        }
        else
        {
            ring_get(a->r + 4, packet, len);
            packet[len] = 0x80; // the end of the last run
            a->r += 4 + len;
        }
    }
    // the room is free again while this one is sent. small packets are told a few at a time
    if (a->freed != a->r && (a->r - a->freed >= RINGBUFFER_SIZE / 32 || a->r >= a->w))
    {
        a->freed = a->r;
        atomic_store_explicit(&ring_r, a->r, memory_order_release);
    }
    if (sent)
        EV_RUNS(packet, packet + len, st, third, key,
            const uint32_t head = st | (third << 16);,
            KDMAPI_SendDirectData(head | (key << 8)););
    return sent;
}

// when the ring is empty the thread sleeps until the playback thread's next tick boundary (it writes to playback_next_due that moment),
// it wakes AUDIO_SPIN_US early and spins the rest, so events go out as they are written
static void* audiothread(void* args)
{
    (void)args;
    Console_Note("audio thread intialized");
    os_timer_init(); // timer slack on Linux is per thread, and the Windows timer handle is per source file
    RingReader reader = {0};
    while (!stopping && !atomic_load_explicit(&audio_quit, memory_order_relaxed))
    {
        if (send_packet(&reader))
            continue;
        double now = get_time();
        double due = atomic_load_explicit(&playback_next_due, memory_order_relaxed);
        if ((due + spin_margin) > now)
        {
            double wake = due - DEFAULT_SPIN_US * 1e-6;
            if (wake > now)
                os_sleep_until(wake);
            else
            {
                // the next packet is about to be written: poll the ring between pauses, the clock only now and then
                for (int i = 0; i < 16 && atomic_load_explicit(&ring_w, memory_order_relaxed) == reader.r; i++)
                    os_cpu_relax();
            }
        }
        else
            os_sleep_until(now + DEFAULT_IDLE_US * 1e-6);
    }
    return NULL;
}

int audiothread_entry(void)
{
    // the ring is made here and not in Sound_Init: the thread mode can be toggled after the synth was initialised
    if (!ring)
        ring = malloc(RINGBUFFER_SIZE);
    if (!packet)
        packet = malloc(RINGBUFFER_SIZE + 1);
    if (!ring || !packet)
    {
        Console_Warn("out of memory for the audio ring, playing single threaded");
        return 0;
    }
    atomic_store(&ring_w, 0);
    atomic_store(&ring_r, 0);
    atomic_store(&ring_flush, 0);
    atomic_store(&audio_quit, 0);
    flushed = seen_r = 0;
    return pthread_create(&audio_thread, NULL, audiothread, NULL) == 0;
}

// must run before AllNotesOFF, otherwise the audio thread can still push events after it
void audiothread_join(void)
{
    atomic_store(&audio_quit, 1);
    pthread_join(audio_thread, NULL);
}

static void terminate_stream(void)
{
    if (!issynthinitiated) return;
    KDMAPI_TerminateKDMAPIStream();
    issynthinitiated = 0;
    voicefetching = 0;
}

int Sound_Init(int singlethreaded)
{
    terminate_stream();
    if (!KDMAPI_Setup())
    {
        Console_Warn("This program requires OmniMIDI or a KDMAPI capable synth to have functioning audio!\n");
        return 0;
    }
    KDMAPI_InitializeKDMAPIStream();
    singlethread = singlethreaded;
    voicefetching = hasvoice;
    issynthinitiated = 1;
    return 1;
}

void Sound_Close(void)
{
    terminate_stream();
    free(ring);
    free(packet);
    ring = packet = NULL;
}

void AllNotesOFF(void)
{
    if (!issynthinitiated) return; // the builtin synth plays, there may be no KDMAPI at all
    for (int channel = 0; channel < 16; channel++)
        KDMAPI_SendDirectData((uint32_t)(0xB0 | channel) | (0x7B << 8));
}