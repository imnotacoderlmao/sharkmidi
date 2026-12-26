// limit.h - what the synth outside gets of keys that are hit more often than anybody can hear. every key has a budget of notes, that grows by so many for
// every sample (the setting `limit`) up to LIMIT_BURST times that. a note is only sent when more of it is there than its velocity has to leave to louder ones: the quieter, the more, by the square of
// the velocity as in the volume. so what is only there for the looks goes first, and a loud note never finds the budget used up by quiet ones.
// the off of a note that was not sent is not sent either: the n-th off of a channel and key belongs to the n-th note on. so the notes and the offs are counted,
// and only the numbers of notes that were sent are kept until their off. what is left out costs hardly more than reading it
#ifndef LIMIT_H
#define LIMIT_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../parse/midistorage.h"
#define LIMIT_SAMPLES 48000.0   // a second
#ifndef LIMIT_BURST
#define LIMIT_BURST 256
#endif
#define LIMIT_ONE 1024          // a note, in the numbers of the budget

// the notes of a channel and key that were sent and are held, by number
typedef struct
{
    uint32_t* number;
    uint32_t size;              // a power of two
    uint32_t head, tail;        // these only grow
} LimitSent;

static struct
{
    // by channel << 7 | key
    uint32_t notes[2048], offs[2048]; // how many there were
    uint32_t next[2048];        // the number of the next off to send, when no note that was sent is held: one that is long gone
    int32_t budget[128];
    int32_t reserve[128];       // of a velocity
    double now;                 // when the budget was that
    int perSample;              // what the reserve is for
    int counts;                 // something was counted since limit_forget
    LimitSent sent[2048];
} limit;

// nothing is held anymore, as far as this knows
static void limit_forget(void)
{
    memset(limit.notes, 0, sizeof(limit.notes));
    memset(limit.offs, 0, sizeof(limit.offs));
    memset(limit.next, 255, sizeof(limit.next));
    for (int i = 0; i < 2048; i++) limit.sent[i].head = limit.sent[i].tail = 0;
    limit.counts = 0;
}

static void limit_set(int perSample)
{
    limit.perSample = perSample;
    for (int i = 0; i < 128; i++) limit.reserve[i] = (int32_t)((double)(LIMIT_BURST * perSample - 1) * LIMIT_ONE * (1.0 - i * i / (127.0 * 127.0)));
}

static void limit_reset(void)
{
    limit_forget();
    limit.now = -1e9; // long ago: all budgets are full
}

static void limit_free(void)
{
    for (int i = 0; i < 2048; i++) free(limit.sent[i].number);
    memset(limit.sent, 0, sizeof(limit.sent));
}

// notes that are held and were not sent
static int64_t limit_missing(void)
{
    int64_t n = 0;
    if (!limit.counts) return 0;
    for (int i = 0; i < 2048; i++) n += (uint32_t)(limit.notes[i] - limit.offs[i]) - (uint32_t)(limit.sent[i].tail - limit.sent[i].head);
    return n;
}

// note `number` is sent. 0: there is no memory to remember it
static int limit_keep(uint32_t ck, uint32_t number)
{
    LimitSent* s = &limit.sent[ck];
    const uint32_t n = s->tail - s->head;
    if (n == s->size)
    {
        const uint32_t size = s->size ? s->size * 2 : 16;
        uint32_t* more = malloc(size * sizeof(*more));
        if (!more) return 0;
        for (uint32_t i = 0; i < n; i++) more[i] = s->number[(s->head + i) & (s->size - 1)];
        free(s->number);
        s->number = more;
        s->size = size;
        s->head = 0;
        s->tail = n;
    }
    if (!n) limit.next[ck] = number;
    s->number[s->tail++ & (s->size - 1)] = number;
    return 1;
}

// the off of the oldest note that was sent is there
static void limit_release(uint32_t ck)
{
    LimitSent* s = &limit.sent[ck];
    s->head++;
    limit.next[ck] = s->head == s->tail ? limit.offs[ck] - 2 : s->number[s->head & (s->size - 1)];
}

// copies the runs in [p, end) that are left to out, there has to be room for all. now: when they are played, in seconds. perSample: how
// many notes a key gets, 0: leave nothing out. returns the end
static uint8_t* limit_runs(const uint8_t* p, const uint8_t* end, uint8_t* out, double now, int perSample)
{
    const int all = perSample <= 0;
    if (all && !limit_missing())
    {
        if (limit.counts) limit_forget();
        memcpy(out, p, (size_t)(end - p));
        return out + (end - p);
    }
    if (!all && perSample != limit.perSample) limit_set(perSample);
    const double passed = (now - limit.now) * (LIMIT_SAMPLES * limit.perSample);
    if (passed > 0.0 || passed < -LIMIT_SAMPLES * limit.perSample) // a bit back: the tempo has changed, more: a seek
    {
        const int most = LIMIT_BURST * limit.perSample;
        const int32_t full = most * LIMIT_ONE, more = passed > 0.0 && passed < most ? (int32_t)(passed * LIMIT_ONE) : full;
        for (int i = 0; i < 128; i++) limit.budget[i] = limit.budget[i] + more < full ? limit.budget[i] + more : full;
        limit.now = now;
    }
    const int32_t cost = all ? 0 : LIMIT_ONE;
    limit.counts = 1;
    int written = -1; // the header of the run that is written
    while (p < end)
    {
        // most of this only counts. two short loops, a common one has twice the instructions
        const uint32_t s = *p++, ch = (s & 15) << 7;
        if (s < 0x90)
        {
            uint32_t *const offs = limit.offs + ch, *const notes = limit.notes + ch, *const next = limit.next + ch;
            do {
                const uint32_t key = *p++, n = offs[key];
                offs[key] = n + 1;
                if (__builtin_expect((n != next[key]) & (n != notes[key]), 1)) continue;
                if (n == notes[key]) offs[key] = n; // there is no note, but it is not ours to know why
                else if (limit.sent[ch | key].head != limit.sent[ch | key].tail) limit_release(ch | key);
                else { next[key] = n - 1; continue; } // that one is really long gone
                if (written != (int)s) *out++ = (uint8_t)s;
                written = (int)s;
                *out++ = (uint8_t)key;
            } while (!(*p & 0x80));
        }
        else if (s < 0xA0 || s >= 0xF0)
        {
            const uint32_t velocity = s < 0xA0 ? *p++ : 127;
            const int32_t reserve = all ? INT32_MIN : limit.reserve[velocity];
            uint32_t *const notes = limit.notes + ch;
            do {
                const uint32_t key = *p++, n = notes[key]++;
                if (__builtin_expect(limit.budget[key] <= reserve, 1)) continue;
                limit.budget[key] -= cost;
                limit_keep(ch | key, n);
                const int head = (int)(s | velocity << 8);
                if (written != head)
                {
                    *out++ = (uint8_t)s;
                    if (s < 0xA0) *out++ = (uint8_t)velocity;
                }
                written = head;
                *out++ = (uint8_t)key;
            } while (!(*p & 0x80));
        }
        else
        {
            *out++ = (uint8_t)s;
            *out++ = *p++;
            do *out++ = *p++; while (!(*p & 0x80));
            written = -1;
        }
    }
    return out;
}
#endif
