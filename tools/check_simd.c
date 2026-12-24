// check_simd: do the parts with AVX2 give what the plain way gives? see check_simd.sh
//   back_find         (render/backwards.h) every byte with every mask its key can have at each of the 64 places, every two bytes next to each
//                     other, and every range up to 5 blocks with one key anywhere in it. a bit of the result comes from one byte and
//                     its mask, so that is all there is
//   tsf_lanes_interp  (synth/sharksynth/tsf.h) random loops, mostly as short as allowed and close to their end, against one sample after the
//                     other. the math for all of them is in prove_wrap.py, this is to see that the code does the same
//   tsf_bus_unroll    the same
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "parse/parser.h"
#define TIMER_IMPL
#include "playback/timer.h"
#include "render/grid.h"
#define TSF_STATIC
#define TSF_RENDER_EFFECTSAMPLEBLOCK 32 // as in sharksynth.c
#define TSF_IMPLEMENTATION
#include "synth/sharksynth/tsf.h"

int64_t playednotes = 0;
void Playback_StopAndWait(void) {}
void Console_Fatal(const char* fmt, ...) { puts(fmt); exit(2); }
void Console_Block(const char* fmt, ...) { (void)fmt; }
void Console_Note(const char* fmt, ...) { (void)fmt; }
void Console_NoteAs(const char* tag, const char* fmt, ...) { (void)tag; (void)fmt; }
void Console_Warn(const char* fmt, ...) { (void)fmt; }
void Console_Status(const char* fmt, ...) { (void)fmt; }
void Console_Bar(const uint16_t* pieces, int count, const uint8_t (*colors)[3]) { (void)pieces; (void)count; (void)colors; }

static uint64_t rngState = 1;
static uint64_t rng(void) // splitmix64
{
    uint64_t z = (rngState += 0x9E3779B97F4A7C15u);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9u;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBu;
    return z ^ (z >> 31);
}
static int64_t between(int64_t a, int64_t b) { return a + (int64_t)(rng() % (uint64_t)(b - a + 1)); }

// ---- back_find ----------------------------------------------------------------------------------------------------------------
static int wanted(const uint8_t* want, uint8_t b) { return b < 128 && (want[b % 16] >> (b / 16) & 1); }

static int find_bad(const uint8_t* bytes, const uint8_t* want) // one block
{
    uint64_t f = 0, h = 0, f0 = 0, h0 = 0, f1 = 0, h1 = 0;
    for (int i = 0; i < 64; i++)
    {
        f |= (uint64_t)wanted(want, bytes[i]) << i;
        h |= (uint64_t)(bytes[i] >= 128) << i;
    }
    const int64_t r = f ? 0 : 1; // from is 1: a block without any gives that
    const int64_t r0 = back_find_any(bytes, 0, 1, want, &f0, &h0), r1 = back_find_avx2(bytes, 0, 1, want, &f1, &h1);
    if (!f) h = 0;
    return r0 != r || r1 != r || f0 != f || f1 != f || h0 != h || h1 != h;
}

static int64_t check_find(void)
{
    int64_t n = 0;
    uint8_t bytes[64], want[16];
    for (int place = 0; place < 64; place++)
        for (int b = 0; b < 256; b++)
            for (int mask = 0; mask < 256; mask++, n++)
            {
                for (int i = 0; i < 64; i += 8) { const uint64_t r = rng(); memcpy(bytes + i, &r, 8); }
                for (int i = 0; i < 16; i += 8) { const uint64_t r = n % 3 ? rng() : 0; memcpy(want + i, &r, 8); }
                bytes[place] = (uint8_t)b;
                want[b & 15] = (uint8_t)mask;
                if (find_bad(bytes, want)) { printf("back_find: byte %d at %d with the mask %d is wrong\n", b, place, mask); return -1; }
            }
    for (int two = 0; two < 65536; two++) // the shift is of 16 bits at a time
        for (int place = 0; place < 64; place += 2, n++)
        {
            for (int i = 0; i < 64; i += 8) { const uint64_t r = rng(); memcpy(bytes + i, &r, 8); }
            for (int i = 0; i < 16; i += 8) { const uint64_t r = rng(); memcpy(want + i, &r, 8); }
            memcpy(bytes + place, &two, 2);
            if (find_bad(bytes, want)) { printf("back_find: bytes %04X at %d are wrong\n", two, place); return -1; }
        }
    enum { BLOCKS = 5 };
    static uint8_t row[BLOCKS * 64];
    memset(want, 0, 16);
    want[5] = 1 << 3;
    memset(row, 0x36, sizeof(row));
    for (int64_t at = 0; at < BLOCKS * 64; at += 64)
        for (int64_t from = 0; from < at + 64; from++)
            for (int64_t key = -1; key < BLOCKS * 64; key++, n++)
            {
                if (key >= 0) row[key] = 0x35;
                uint64_t f0 = 0, h0 = 0, f1 = 0, h1 = 0;
                const int64_t block = key & ~(int64_t)63, r = key >= 0 && block <= at && block + 64 > from ? block : from;
                const uint64_t f = key >= 0 && block <= at && block + 64 > from ? (uint64_t)1 << (key & 63) : 0;
                const int64_t r0 = back_find_any(row, at, from, want, &f0, &h0), r1 = back_find_avx2(row, at, from, want, &f1, &h1);
                if (key >= 0) row[key] = 0x36;
                if (r0 != r || r1 != r || f0 != f || f1 != f || h0 || h1) { printf("back_find: from %lld down to %lld with a key at %lld is wrong\n", (long long)at, (long long)from, (long long)key); return -1; }
            }
    return n;
}

// ---- the loops of the synth ---------------------------------------------------------------------------------------------------------
static int64_t check_interp(double seconds)
{
    int64_t n = 0;
    float worst = 0.0f;
    for (const double begin = get_time(); (n & 255) || get_time() - begin < seconds; n++)
    {
        // what tsf_lanes_add_until lets through
        const int kind = (int)between(0, 2), least = kind == 2 ? 128 : 32, lowest = kind == 2 ? 72 : 24;
        const int64_t size = least + (between(0, 2) ? between(0, 3) : between(0, 3000));
        const int64_t loopStart = between(0, 1) ? 0 : between(0, 300), loopEnd = loopStart + size;
        if (loopEnd < lowest) continue;
        const tsf_u64 one = (tsf_u64)1 << 32, low = kind == 0 ? 4295 : kind == 1 ? one + 1 : 2 * one + 1, high = kind == 0 ? one : kind == 1 ? 2 * one : 8 * one;
        const int pick = (int)between(0, 5);
        const tsf_u64 inc = pick == 0 ? high : pick == 1 ? low : pick == 2 ? high - (tsf_u64)between(0, 64) : (tsf_u64)between((int64_t)low, (int64_t)high);
        const tsf_u64 wrapAt = ((tsf_u64)loopEnd + 1) << 32, loopLen = (tsf_u64)(size + 1) << 32;
        tsf_u64 phase = between(0, 3) ? wrapAt - 1 - (tsf_u64)between(0, (int64_t)MIN((tsf_u64)80 << 32, wrapAt - 1)) : (tsf_u64)between(0, (int64_t)wrapAt - 1);
        if (!between(0, 9)) phase = wrapAt - 1;
        if (!between(0, 9)) phase &= ~(tsf_u64)0xFFFFFFFF;
        const int results = (int)between(1, 512);
        // to the byte, for the address sanitizer
        short* in = malloc((size_t)(loopEnd + 1) * sizeof(short));
        float *inF = malloc((size_t)(loopEnd + 1) * sizeof(float)), *out = malloc((size_t)((results + 7) & ~7) * sizeof(float));
        for (int64_t i = 0; i <= loopEnd; i++) { in[i] = (short)rng(); inF[i] = in[i] * TSF_SAMPLE_SCALE; }
        for (int isFloat = 0; isFloat < 2; isFloat++)
        {
            tsf_u64 p = phase;
            const tsf_u64 after = isFloat ? tsf_lanes_interp_f(inF, phase, inc, out, results, 1, (unsigned)loopStart, (unsigned)loopEnd)
                                          : tsf_lanes_interp_16(in, phase, inc, out, results, 1, (unsigned)loopStart, (unsigned)loopEnd);
            for (int i = 0; i < results; i++)
            {
                const int64_t at = (int64_t)(p >> 32), next = at == loopEnd ? loopStart : at + 1;
                const float want = (float)(inF[at] + ((double)inF[next] - inF[at]) * ((double)(p & 0xFFFFFFFF) / 4294967296.0)), off = fabsf(out[i] - want);
                worst = MAX(worst, off);
                if (!(off < 2e-4f)) // the weights for 16 bits have 15
                {
                    printf("tsf_lanes_interp: result %d is %f and not %f. loop %lld to %lld, phase %llu, inc %llu, %s\n", i, out[i], want, (long long)loopStart, (long long)loopEnd,
                           (unsigned long long)phase, (unsigned long long)inc, isFloat ? "float" : "16 bit");
                    return -1;
                }
                p += inc;
                while (p >= wrapAt) p -= loopLen;
            }
            if (after != p)
            {
                printf("tsf_lanes_interp: ends at phase %llu and not %llu. loop %lld to %lld, from %llu, inc %llu, %d results\n", (unsigned long long)after, (unsigned long long)p,
                       (long long)loopStart, (long long)loopEnd, (unsigned long long)phase, (unsigned long long)inc, results);
                return -1;
            }
        }
        free(in); free(inF); free(out);
    }
    printf("  (the furthest off was %.7f, 16 bit weights allow 0.0002)\n", worst);
    return n;
}

static int64_t check_unroll(double seconds)
{
    int64_t n = 0;
    static short in[4000], out[TSF_BUS_GROUPS * 16 + 64];
    for (int i = 0; i < 4000; i++) in[i] = (short)rng();
    for (const double begin = get_time(); (n & 255) || get_time() - begin < seconds; n++)
    {
        const int loop = between(0, 3) > 0, count = (int)between(1, TSF_BUS_GROUPS * 16 + 4);
        const int64_t start = between(0, 500), end = loop ? start + between(1, between(0, 1) ? 40 : 1500) : -1;
        const int64_t from = between(-3, loop ? end + 1 : 1500), later = from + between(0, 3), most = loop ? MIN(later, end) : later;
        const int64_t first = between(0, 1) ? 0 : MAX(0, most); // where the voice is, so never after the end of the loop
        tsf_bus_unroll(out, in, from, count, first, start, end);
        for (int64_t i = 0, at = from; i < count; i++, at++)
        {
            if (at >= first || i > first - from) while (loop && at > end) at -= end - start + 1;
            const short want = from + i < first ? 0 : in[at];
            if (out[i] != want) { printf("tsf_bus_unroll: sample %lld is wrong. from %lld, first %lld, loop %lld to %lld\n", (long long)i, (long long)from, (long long)first, (long long)start, (long long)end); return -1; }
        }
    }
    return n;
}

int main(int argc, char** argv)
{
    const double seconds = argc > 1 ? atof(argv[1]) : 20.0;
    if (argc > 2) rngState = strtoull(argv[2], NULL, 10);
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("fma")) { puts("this needs a cpu with avx2 and fma"); return 2; }
    timer_calibrate();
    int bad = 0;
    int64_t n = check_find();
    bad += n < 0;
    if (n >= 0) printf("back_find: all %lld right, that is every one there is\n", (long long)n);
    n = check_interp(seconds * 0.8);
    bad += n < 0;
    if (n >= 0) printf("tsf_lanes_interp: %lld random loops right\n", (long long)n);
    n = check_unroll(seconds * 0.2);
    bad += n < 0;
    if (n >= 0) printf("tsf_bus_unroll: %lld random ones right\n", (long long)n);
    return bad > 0;
}
