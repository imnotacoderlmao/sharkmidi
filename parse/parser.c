#include "parser.h"
#include "midistorage.h"
#include "../misc/typed-array.h"
#include "../misc/util.h"
#include "../playback/timer.h"
#include "../playback/playback_thread.h"
#include "../third_party/conmidi_digit_formatter.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string.h>
#include <stdarg.h>
#ifdef _OPENMP
#include <omp.h>
#endif

#ifdef _OPENMP
    #define ATOMIC_ADD(a, b) __atomic_fetch_add(&(a), (b), __ATOMIC_RELAXED)
#else
    #define ATOMIC_ADD(a, b) ((a) += (b))
#endif

typedef struct
{
    int64_t start;
    uint32_t length;
} trackProperties;

// one tick's worth of events in one track, 4 bytes: the tick as the distance to the track's previous group, and the size of its
// events (in bytes, as they are in eventArr). more than fit in a size are several groups of the same tick, the scan sees to that. a
// distance that doesn't fit is rare, its group has DT_FAR and the tick is in the track's TrackEsc list
#ifndef DT_FAR
#define DT_FAR 0xFFFFu   // test hook: a small value sends most distances to the list
#endif
typedef struct
{
    uint16_t dtick;
    uint16_t size;
} TrackTick;
typedef struct
{
    int64_t tick;   // absolute
} TrackEsc;

static uint8_t* filePtr = NULL;
static uint64_t fileLen = 0;
static uint64_t filePos = 0;
static int32_t trackAmount = 0;
#define MAX_TRACKS 65536 // the track index has 16 bits for the track
int32_t midiloaded = 0, trackcolors = 0;
static uint64_t eventcount = 0; // channel events
static uint64_t bytecount = 0;  // bytes they take in eventArr (see midistorage.h)

DEFINE_ARRAY(trackProperties);
DEFINE_ARRAY(TrackTick);
DEFINE_ARRAY(TrackEsc);
static TrackEsc_arr* g_esc = NULL; // per track, the groups TrackTick can not hold, until the merge is done

DEFINE_ARRAY(TempoEvent);
DEFINE_ARRAY(TimeSigEvent);
static TimeSigEvent_arr timesigs = {0};
DEFINE_ARRAY(BendEvent);
static BendEvent_arr bends = {0};

// events that move the pitch (bends, and the controllers of the registered parameters) are rare next to notes, so each takes
// a call. the other controllers return right away
static void __attribute__((noinline)) bend_push(BendEvent_arr* out, int64_t tick, uint32_t track, uint32_t st, uint32_t data1, uint32_t data2)
{
    BendEvent e = {tick, ((track & 0xFFFF) << 4) | (st & 0x0F), 0, 0, 0}; // seq is set when the tracks are put together
    if ((st & 0xF0) == 0xE0) // pitch bend: data1 is the low 7 bits
        e.value = (uint16_t)(((data2 & 0x7F) << 7) | (data1 & 0x7F));
    else if ((st & 0xF0) == 0xB0 && (data1 == 101 || data1 == 100 || data1 == 6 || data1 == 38 || data1 == 5 || data1 == 65 || data1 == 84)) // RPN select, data entry, portamento
    {
        e.type = (uint8_t)data1;
        e.value = (uint16_t)(data2 & 0x7F);
    }
    else
        return;
    BendEvent_arr_push(out, e);
}

static int cmp_bend(const void* a, const void* b)
{
    const BendEvent* x = a; const BendEvent* y = b;
    if (x->tick != y->tick) return x->tick < y->tick ? -1 : 1;
    return (x->seq > y->seq) - (x->seq < y->seq);
}
static int64_t timesigs_in_file = 0; // before the default 4/4 is added
DEFINE_ARRAY(SysExEvent);

// what the scan makes of one track. ev is the track's part of eventArr: its groups one after the other, encoded as they will be
// there, so putting the file together is copying groups
typedef struct
{
    uint8_t* buf;       // the allocation, ev is SCAN_PAD bytes into it
    uint8_t* ev;
    int64_t bytes, cap; // of ev
    int64_t events, notes, endtick;
    TrackTick_arr groups;
    TempoEvent_arr tempos;
    TimeSigEvent_arr timesigs;
    BendEvent_arr bends;
    SysExEvent_arr sysexs;
} TrackScan;
#define SCAN_PAD 16 // spare bytes on both sides of ev: the encoder may touch the byte before it, the copy reads past the end

static void need_memory(int ok, const char* what)
{
    if (ok) return;
    fprintf(stderr, "out of memory for %s\n", what);
    exit(1);
}

static const char* getfilename(const char* filedir) {
    int i = strlen(filedir) - 1;
    while (i >= 0) {
        if (filedir[i] == '/' || filedir[i] == '\\') {
            break;
        }
        i--;
    }

    const char* start_ptr = filedir + (i + 1);
    filename_len = strlen(start_ptr) + 1;
    char* name = malloc((filename_len + 1) * sizeof(char));
    strcpy(name, start_ptr);
    if (filename_len > 32)
        name[filename_len - 1] = ' ';
    name[filename_len] = '\0';
    return name;
}

// the name getfilename made for the loaded file. the UI thread reads `filename` without a lock, so a name is freed only
// once a later load or unload has replaced it, never at the moment it is swapped out
static char* owned_filename = NULL;
static char* retired_filename = NULL;
static void retire_filename(void)
{
    free(retired_filename);
    retired_filename = owned_filename;
    owned_filename = NULL;
}

static char static_filename_buf[512];
static void updatestatsandprint(const char* fmt, ...)
{
    va_list args;
    char temp[512];

    va_start(args, fmt);
    vsnprintf(temp, sizeof(temp), fmt, args);
    va_end(args);

    fputs(temp, stdout);
    fflush(stdout);

    char *src = temp, *dst = static_filename_buf;
    while (*src)
    {
        if (*src != '\n' && *src != '\r')
            *dst++ = *src;
        src++;
    }
    *dst = '\0';

    filename = static_filename_buf;
}

// ---- reading the file ------------------------------------------------------------------------------------------
// the file is mapped, and the threads scan different tracks of it at once. left to page faults that is a read here and a read
// there, which a hard disk answers with seeks. so before a thread looks at a part of the file it asks for everything up to
// there (io_want), and what nobody asked for yet is requested from the system in file order, by whichever thread needs it first.
// so the disk sees one read from the start of the file to the end. the request doesn't wait for the data, the thread that looks at
// it does. for a file that is in memory already it costs next to nothing
#define IO_STEP ((int64_t)128 << 10)    // per request: linux cuts a request off at the readahead size of the disk, 128 KB unless it was changed
#define IO_AHEAD ((int64_t)16 << 20)    // requested beyond what is needed now, so that the disk is never idle
static int64_t io_next;                 // the file is requested up to here
static int64_t io_lead;                 // how far a thread may get ahead of the slowest one: what is read has to stay in memory until it is scanned
typedef struct
{
    int64_t at;         // where in the file the thread is, INT64_MAX when it has no track
    char pad[56];
} IoPos;
static IoPos* io_pos;                   // per thread
static int io_threads;
static void io_request(int64_t from, int64_t bytes); // asks the system to read it, returns at once

static void io_want(int thread, int64_t at, int64_t upto)
{
    __atomic_store_n(&io_pos[thread].at, at, __ATOMIC_RELAXED);
    if (upto > (int64_t)fileLen) upto = (int64_t)fileLen;
    if (__atomic_load_n(&io_next, __ATOMIC_ACQUIRE) >= upto + IO_AHEAD / 2 || __atomic_load_n(&io_next, __ATOMIC_ACQUIRE) >= (int64_t)fileLen) return;
    for (;;)
    {
        int64_t slowest = INT64_MAX;
        for (int i = 0; i < io_threads; i++)
        {
            const int64_t p = __atomic_load_n(&io_pos[i].at, __ATOMIC_RELAXED);
            if (p < slowest) slowest = p;
        }
        if (upto - slowest <= io_lead || at <= slowest) break;
        os_sleep_ms(1);
    }
    #ifdef _OPENMP
        #pragma omp critical(iorequest)
    #endif
    {
        int64_t next = io_next;
        const int64_t end = MIN(upto + IO_AHEAD, (int64_t)fileLen);
        while (next < end)
        {
            io_request(next, MIN(IO_STEP, (int64_t)fileLen - next));
            next += IO_STEP;
        }
        __atomic_store_n(&io_next, next, __ATOMIC_RELEASE);
    }
}

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
static void io_request(int64_t from, int64_t bytes)
{
    WIN32_MEMORY_RANGE_ENTRY entry = {filePtr + from, (SIZE_T)bytes};
    PrefetchVirtualMemory(GetCurrentProcess(), 1, &entry, 0); // only a hint, the page faults read what it doesn't
}
static void io_lead_init(void)
{
    MEMORYSTATUSEX m = {.dwLength = sizeof(m)};
    io_lead = GlobalMemoryStatusEx(&m) ? (int64_t)(m.ullTotalPhys / 8) : (int64_t)512 << 20;
    io_next = 0;
}
int munmap(void* addr, size_t length) 
{
    return UnmapViewOfFile(addr) ? 0 : -1;
}
static int InitMMF(const char* filepath)
{
    HANDLE filehandle = CreateFileA(filepath, GENERIC_READ, FILE_SHARE_READ,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER fileSize;
    if (filehandle == INVALID_HANDLE_VALUE || !GetFileSizeEx(filehandle, &fileSize) || fileSize.QuadPart == 0)
    {
        updatestatsandprint("error getting file properties, does the file even exist?");
        if (filehandle != INVALID_HANDLE_VALUE)
            CloseHandle(filehandle);
        return 0;
    }
    HANDLE mapfilehandle = CreateFileMapping(filehandle, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(filehandle);
    if (!mapfilehandle)
    {
        updatestatsandprint("error creating file mapping");
        return 0;
    }
    fileLen = fileSize.QuadPart;
    filePos = 0;
    filePtr = MapViewOfFile(mapfilehandle, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapfilehandle);
    if (!filePtr)
    {
        updatestatsandprint("error mapping file view");
        return 0;
    }
    io_lead_init();
    printf("successfully initiated memory mapped file with %llu bytes in size\n", (unsigned long long)fileLen);
    return 1;
}
#else
#include <sys/mman.h>
static void io_request(int64_t from, int64_t bytes)
{
    madvise(filePtr + from, (size_t)bytes, MADV_WILLNEED); // only a hint, the page faults read what it doesn't
}
static void io_lead_init(void)
{
    io_lead = (int64_t)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) / 8;
    if (io_lead < 2 * IO_AHEAD) io_lead = 2 * IO_AHEAD;
    io_next = 0;
}
static int InitMMF(const char* filepath)
{
    struct stat filestat;
    int filedesc = open(filepath, O_RDONLY);
    if (filedesc == -1 || fstat(filedesc, &filestat) == -1 || filestat.st_size == 0)
    {
        updatestatsandprint("error getting filesize, does the file even exist?\n");
        if (filedesc != -1)
            close(filedesc);
        return 0;
    }
    fileLen = filestat.st_size;
    filePos = 0;
    filePtr = mmap(NULL, fileLen, PROT_READ, MAP_PRIVATE, filedesc, 0);
    close(filedesc);
    if (filePtr == MAP_FAILED)
    {
        filePtr = NULL;
        updatestatsandprint("mmap failed\n");
        return 0;
    }
    io_lead_init();
    printf("successfully initiated memory mapped file with %llu bytes in size\n", (unsigned long long)fileLen);
    return 1;
}
#endif

// reads the length or delta at *p. the caller's pointer never has its address taken (only a copy's), so it can stay in a register
#define READ_VARLEN(val, p) do { \
        val = *p++; \
        if (val >= 0x80) { uint8_t* at_ = (uint8_t*)p; val = varlen_decode_slow(&(int64_t){val}, &at_); p = at_; } \
    } while (0)
static int64_t __attribute__((noinline)) varlen_decode_slow(int64_t* len, uint8_t** trackPtr)
{
    uint8_t b = *(*trackPtr)++;
    int64_t val = ((*len & 0x7F) << 7) | (b & 0x7F);
    if (!(b & 0x80)) return (*len = val);

    b = *(*trackPtr)++;
    val = (val << 7) | (b & 0x7F);
    if (!(b & 0x80)) return (*len = val);

    b = *(*trackPtr)++;     
    val = (val << 7) | (b & 0x7F);      
    if (UNLIKELY((b & 0x80)))
    {
        b = *(*trackPtr)++;
        val = (val << 7) | (b & 0x7F);
        printf("wtf is wrong with your varlen, its showing length being %s\n", AddCommas(val));
    }
    return (*len = val);
}

static uint32_t ReadUInt32(void)
{
    uint32_t val;
    memcpy(&val, filePtr + filePos, 4);
    filePos += 4;
    return __builtin_bswap32(val);
}

static uint16_t ReadUInt16(void)
{
    uint16_t val;
    memcpy(&val, filePtr + filePos, 2);
    filePos += 2;
    return __builtin_bswap16(val);
}

static int SearchText(char* text)
{
    for (size_t i = 0, n = strlen(text); i < n; i++)
    {
        if (filePos >= fileLen) 
            return 0;
        if (filePtr[filePos++] != text[i])
        {
            printf("issue searching for %s\n", text);
            return 0;
        }
    }
    return 1;
}

static void VerifyHeader()
{
    if (SearchText("MThd"))
    {
        uint32_t headersize = ReadUInt32();
        uint32_t fmt = ReadUInt16();
        filePos += 2;
        ppq = ReadUInt16();
        if (fmt == 2) 
            puts("MIDI format 2 unsupported");
        if (headersize != 6) 
            printf("Incorrect header size of %d\n", headersize);
    }
    else
    {
        puts("Header issue");
    }
}

static int IndexTrack(trackProperties_arr* tracklistptr)
{
    if (SearchText("MTrk"))
    {
        if (filePos + 4 > fileLen)
            return 0;
        uint32_t size = ReadUInt32();
        if (filePos + size > fileLen) // truncated file, clamp so the parser can't run off the mapping
            size = (uint32_t)(fileLen - filePos);
        trackProperties track = {filePos, size};
        trackProperties_arr_push(tracklistptr, track);
        filePos += size;
        trackAmount++;
        return 1;
    }
    return 0;
}

// for everything that starts with its tick
static int cmp_tick(const void* a, const void* b)
{
    const int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

// sorts the signatures, makes sure there is one at tick 0, and numbers the measures. a signature that lands in the
// middle of a measure ends that measure early, the way a player would restart the count
static void finalize_timesigs(void)
{
    if (timesigs.count > 1)
        qsort(timesigs.data, timesigs.count, sizeof(TimeSigEvent), cmp_tick);
    timesigs_in_file = timesigs.count;
    if (timesigs.count == 0 || timesigs.data[0].tick > 0)
    {
        TimeSigEvent def = {0, 0, 0, 4, 2};
        TimeSigEvent_arr_push(&timesigs, def);
        memmove(timesigs.data + 1, timesigs.data, (size_t)(timesigs.count - 1) * sizeof(TimeSigEvent));
        timesigs.data[0] = def;
    }
    int64_t n = 0; // two at the same tick (several tracks): the later one wins
    for (int64_t i = 0; i < timesigs.count; i++)
    {
        if (n > 0 && timesigs.data[n - 1].tick == timesigs.data[i].tick) n--;
        timesigs.data[n++] = timesigs.data[i];
    }
    timesigs.count = n;
    for (int64_t i = 0; i < n; i++)
    {
        TimeSigEvent* e = &timesigs.data[i];
        int64_t mt = ((int64_t)ppq * 4 * e->num) >> e->den_pow;
        e->measure_ticks = (int32_t)(mt < 1 ? 1 : (mt > INT32_MAX ? INT32_MAX : mt));
        if (i == 0) { e->measure = 0; continue; }
        const TimeSigEvent* p = &timesigs.data[i - 1];
        e->measure = p->measure + (e->tick - p->tick + p->measure_ticks - 1) / p->measure_ticks;
    }
}

// the scan is only called from LoadMIDI. noipa keeps it out of line and free of the interprocedural
// tweaks (cloning, register allocation) that being static would allow, which measured a few percent slower
#if defined(__GNUC__) && !defined(__clang__)
    #define NOIPA __attribute__((noipa))
#else
    #define NOIPA __attribute__((noinline))
#endif

__attribute__((noinline, cold))
static void tt_esc_push(TrackEsc_arr* a, int64_t tick)
{
    TrackEsc_arr_push(a, (TrackEsc){tick});
}

// peeks at the next event and says whether it is a plain channel event with a 1 or 2 byte delta,
// which is what the fast loops handle. nothing is consumed or modified
static inline __attribute__((always_inline))
int peek_channel_event(const uint8_t* p, uint32_t* delta, const uint8_t** q, uint32_t* ev)
{
    uint32_t b0 = p[0], b1 = p[1];
    if (b0 < 0x80) 
    { 
        *delta = b0; 
        *q = p + 1; 
    }
    else if (b1 < 0x80) 
    { 
        *delta = ((b0 & 0x7F) << 7) | b1; 
        *q = p + 2; 
    }
    else 
        return 0;
    *ev = **q;
    return *ev < 0xF0;
}

// eventArr holds runs (see midistorage.h): status, third byte, then one byte per event. the key of an event is
// (status << 8 | third byte) as stored, a note on with velocity 0 is stored as a note off with velocity 64. a run
// is a stretch of events of one group with the same key
#define RSB_NOKEY 0xFFFFFFFFu
static inline __attribute__((always_inline)) uint32_t rsb_key(uint32_t st, uint32_t d2)
{
    uint32_t vel0 = ((st & 0xF0) == 0x90) & (d2 == 0);
    uint32_t off = vel0 | ((st & 0xF0) == 0x80);
    return ((st ^ (vel0 << 4)) << 8) | (off ? 64u : (d2 & 0x7F));
}

// ---- the scan ------------------------------------------------------------------------------------------------------
// reads one track, once, front to back: its channel events are encoded into ts->ev, the size and the tick of every group go to
// ts->groups, and the tempo, time signature, pitch and sysex events to their lists. the file is not needed after it
// the track is scanned in segments of this many bytes, the room for what comes out is made before each. a group that is bigger than
// GROUP_SPLIT by then is closed. a segment makes at most 1.5 times its size, so no group gets bigger than 16 bits can say
#ifndef SCAN_SEG
#define SCAN_SEG (32 << 10)
#endif
#ifndef GROUP_SPLIT
#define GROUP_SPLIT (8 << 10) // test hook: a small value splits many groups
#endif
_Static_assert(SCAN_SEG + SCAN_SEG / 2 + GROUP_SPLIT + 64 <= 0xFFFF, "the size of a group has 16 bits");

// room for what the next `in` bytes of the track can become: an event takes at least 2 bytes (a delta, a data byte) and makes at
// most 3 (status, third byte, note) and one group
static void __attribute__((noinline)) scan_reserve(TrackScan* ts, int64_t pos, int64_t in)
{
    const int64_t needEv = pos + in + in / 2 + 64, needGroups = ts->groups.count + in / 2 + 16;
    if (needEv > ts->cap)
    {
        ts->cap = MAX(needEv, ts->cap * 2);
        ts->buf = realloc(ts->buf, (size_t)ts->cap + 2 * SCAN_PAD);
        if (ts->buf) ts->ev = ts->buf + SCAN_PAD;
    }
    if (needGroups > ts->groups.cap)
    {
        ts->groups.cap = MAX(needGroups, ts->groups.cap * 2);
        ts->groups.data = realloc(ts->groups.data, (size_t)ts->groups.cap * sizeof(TrackTick));
    }
    need_memory(ts->buf && ts->groups.data, "the events of a track");
}

static NOIPA void ScanTrack(const uint8_t* p, const uint8_t* trackEnd, TrackScan* ts, TrackEsc_arr* esc, uint32_t trk, int thread)
{
    int64_t abs = 0;                // tick of the open group
    int64_t prevtick = 0;           // tick of the last closed group
    int64_t notes = 0, events = 0;
    uint8_t prevEvent = 0x80;       // data before any status (a corrupt track) is note offs, every status in eventArr has bit 7 set
    uint32_t lastkey = RSB_NOKEY;   // key of the open run, NOKEY while the open group has no events
    uint8_t* out = NULL;            // ts->ev, the next byte goes to out[pos]
    TrackTick* groups = NULL;
    int64_t pos = 0, gstart = 0, n = 0; // gstart: where the open group starts, n: closed groups
    const uint8_t* segEnd = p;      // there is room for what is before this

    // closes the open group if there are events in it and FLUSH is 1. there is no branch on it, the time advances too irregularly to
    // predict: the slot is always written, the index only moves if the group really ended. the last event's run ends with it,
    // EMIT sees to that since no key is equal to NOKEY
    #define GROUP_STEP(FLUSH) do { \
        const uint32_t fl_ = (FLUSH); \
        const int64_t size_ = pos - gstart; \
        const uint64_t dt_ = (uint64_t)(abs - prevtick); \
        const uint32_t far_ = dt_ >= DT_FAR; \
        groups[n] = (TrackTick){.dtick = (uint16_t)(far_ ? DT_FAR : dt_), .size = (uint16_t)size_}; \
        if (UNLIKELY(fl_ & far_)) tt_esc_push(esc, abs); \
        n += fl_; \
        prevtick = fl_ ? abs : prevtick; \
        gstart = fl_ ? pos : gstart; \
        lastkey |= 0u - fl_; \
    } while (0)
    // writes one event. a different key than the last event's ends that run (its last note byte gets bit 7, for the first event of
    // the track that is the spare byte before ev) and opens a new one with its two header bytes
    #define EMIT(ST, D2, NOTE) do { \
        const uint32_t key_ = rsb_key(ST, D2); \
        const uint32_t new_ = key_ != lastkey; \
        out[pos - 1] |= (uint8_t)(new_ << 7); \
        out[pos] = (uint8_t)(key_ >> 8); \
        out[pos + 1] = (uint8_t)key_; \
        pos += 2 * new_; \
        out[pos++] = (uint8_t)((NOTE) & 0x7F); \
        lastkey = key_; \
        events++; \
    } while (0)

    while (p < trackEnd)
    {
        if (segEnd - p < 8 && segEnd < trackEnd)
        {
            segEnd = trackEnd - p > SCAN_SEG ? p + SCAN_SEG : trackEnd;
            io_want(thread, p - filePtr, segEnd - filePtr);
            ts->groups.count = n;
            scan_reserve(ts, pos, segEnd - p);
            out = ts->ev;
            groups = ts->groups.data;
            if (pos == 0) out[-1] = 0;
            GROUP_STEP(pos - gstart > GROUP_SPLIT);
        }
        // fast path: plain channel events with a 1 or 2 byte delta. 8 bytes of margin cover every byte it peeks at.
        // anything unusual breaks out BEFORE touching any state, so the generic code below sees the event untouched
        while (segEnd - p >= 8)
        {
            uint32_t delta, st;
            const uint8_t* q;
            if (UNLIKELY(!peek_channel_event(p, &delta, &q, &st))) break;
            GROUP_STEP((delta != 0) & (pos != gstart));
            abs += delta;
            if (st >= 0x80) { prevEvent = (uint8_t)st; q++; }
            else st = prevEvent;
            const uint32_t d1 = q[0];
            // the event length stays a predicted branch (not arithmetic on loaded data) so the next event's address
            // doesn't wait on this event's bytes. program change / channel pressure have a single data byte
            if (UNLIKELY((st & 0xF0) >= 0xB0)) // controller, program change, channel pressure, pitch bend
            {
                if ((st & 0xE0) == 0xC0)
                {
                    EMIT(st, 0, d1);
                    p = q + 1;
                    continue;
                }
                bend_push(&ts->bends, abs, trk, st, d1, q[1]); // keeps the ones that move the pitch
            }
            const uint32_t d2 = q[1];
            const uint32_t on = ((st & 0xF0) == 0x90) & (d2 != 0);
            notes += on;
            EMIT(st, d2, d1);
            p = q + 2;
            // most events only add a key to the run: no delta, the same status (written out or not) and the same velocity. 4 bytes
            // say all of that at once, what is left to do is to take the key
            if ((st & 0xE0) != 0x80) continue;
            const int64_t before = pos;
            const uint32_t running = d2 << 16, full = st << 8 | d2 << 24;
            while (segEnd - p >= 8)
            {
                uint32_t w;
                memcpy(&w, p, 4);
                if ((w & 0x00FF80FF) == running) { out[pos++] = (uint8_t)(w >> 8); p += 3; }
                else if ((w & 0xFF80FFFF) == full) { out[pos++] = (uint8_t)(w >> 16); p += 4; }
                else break;
            }
            events += pos - before;
            notes += on ? pos - before : 0;
        }
        if (p >= trackEnd) break;
        if (segEnd < trackEnd && segEnd - p < 8) continue; // the next segment

        // generic path: one event, anything goes (tail of the track, meta, sysex, long deltas)
        int64_t delta;
        READ_VARLEN(delta, p);
        if (delta > 0)
        {
            GROUP_STEP(pos != gstart);
            abs += delta;
        }
        uint32_t st = *p;
        if (st < 0xF0)
        {
            if (st >= 0x80) { prevEvent = (uint8_t)st; p++; }
            else st = prevEvent; // running status
            const uint32_t d1 = *p++;
            uint32_t d2 = 0;
            if ((st & 0xE0) != 0xC0)
            {
                d2 = *p++;
                if ((st & 0xF0) >= 0xB0) bend_push(&ts->bends, abs, trk, st, d1, d2);
            }
            notes += ((st & 0xF0) == 0x90) & (d2 != 0);
            EMIT(st, d2, d1);
            continue;
        }
        p++;
        if (st == 0xF2) p += 2;
        else if (st == 0xF1 || st == 0xF3) p += 1;
        else if (st == 0xF0)
        {
            int64_t size;
            READ_VARLEN(size, p);
            if (size > trackEnd - p) break; // a length running past the end of the track is corrupt, nothing there to read
            static const uint8_t sysextoignore[] = {0x7E,0x7F,0x09,0x01,0xF7};
            if (size < (int64_t)sizeof(sysextoignore) || memcmp(p, sysextoignore, sizeof(sysextoignore)) != 0)
            {
                uint8_t* data = malloc((size_t)size + 1);
                data[0] = 0xF0;
                memcpy(data + 1, p, (size_t)size);
                SysExEvent_arr_push(&ts->sysexs, (SysExEvent){abs, (int32_t)(size + 1), data});
            }
            p += size;
        }
        else if (st == 0xFF)
        {
            const uint8_t type = *p++;
            if (type == 0x2F) break;
            int64_t len;
            READ_VARLEN(len, p);
            if (len > trackEnd - p) break; // corrupt
            if (type == 0x51)
            {
                uint32_t tempoVal = 0; // 3 bytes in a valid file, a longer one is read for its first 4
                for (int i = 0; i < len && i < 4; i++)
                    tempoVal = (tempoVal << 8) | p[i];
                TempoEvent_arr_push(&ts->tempos, (TempoEvent){abs, (int32_t)tempoVal});
            }
            else if (type == 0x58 && len >= 2) // numerator, power of two denominator
            {
                if (p[1] > 8 || p[0] == 0)
                    printf("\nokay i might be hallucinating but why the FUCK does your midi have a timesig like %d / 2^%d ???? im not adding this ????\n", p[0], p[1]);
                else
                    TimeSigEvent_arr_push(&ts->timesigs, (TimeSigEvent){abs, 0, 0, p[0], p[1]});
            }
            p += len;
        }
    }
    ts->endtick = abs;
    if (pos > 0)
    {
        GROUP_STEP(pos != gstart);
        out[pos - 1] |= 0x80;
    }
    ts->groups.count = n;
    ts->bytes = pos;
    ts->events = events;
    ts->notes = notes;
    if (pos == 0)
    {
        free(ts->buf);
        ts->buf = ts->ev = NULL;
        ts->cap = 0;
    }
    else if (ts->cap > pos) // drop the doubling slack, only tracks still being scanned keep any
    {
        uint8_t* b = realloc(ts->buf, (size_t)pos + 2 * SCAN_PAD);
        if (b) { ts->buf = b; ts->ev = b + SCAN_PAD; ts->cap = pos; }
    }
    TrackTick_arr_shrink(&ts->groups);
    #undef GROUP_STEP
    #undef EMIT
}

// ---- putting the file together -------------------------------------------------------------------------------------
// the track index says which track every group of eventArr is from and how long it is, and every track has its groups in order.
// so eventArr is filled front to back by copying the next group of the track that is due. the threads take slices of it, and
// a slice needs to know how much of every track the slices before it take. the memory of the tracks goes back to the system as the
// slices get done (a no-op on Windows), so the file is not in memory twice
#define COPY_RELEASE_MIN (128 * 1024) // give back at least this much at a time, every call is a system call

static void copy_slice(const TrackScan* ts, int64_t* at, int64_t e0, int64_t e1)
{
    uint8_t* out = eventArr + trackGroups.anchors[e0 / TG_ANCHOR];
    uint8_t* safe = eventArr + (e1 < trackGroups.count ? trackGroups.anchors[e1 / TG_ANCHOR] : (int64_t)bytecount) - 16;
    for (int64_t e = e0; e < e1; e++)
    {
        const uint32_t t = trackGroups.tracks[e], size = trackGroups.runs[e];
        const uint8_t* src = ts[t].ev + at[t];
        at[t] += size;
        if (size <= 16 && out <= safe) memcpy(out, src, 16); // nearly all of them. the next group is written over what is too much
        else memcpy(out, src, size);
        out += size;
    }
}

static void CopyEvents(TrackScan* ts, int32_t ntracks)
{
    const int64_t count = trackGroups.count;
    if (count == 0) return;
    int threads = 1;
    #ifdef _OPENMP
        threads = omp_get_max_threads();
    #endif
    const int64_t blocks = (count + TG_ANCHOR - 1) / TG_ANCHOR; // a slice starts at a group the index has the offset of
    // what the slices in the works copy is in memory twice, so they are small. but each has a row in the table below
    const int64_t ns = MAX(1, MIN(MIN((int64_t)threads * 64, blocks), MAX((int64_t)threads * 4, (4 << 20) / ntracks)));
    #define SLICE(s) (MIN(blocks * (s) / ns * TG_ANCHOR, count))
    // at[s * ntracks + t]: where slice s starts in the groups of track t. first what every slice takes, then the sums
    int64_t* at = calloc((size_t)(ns + 1) * ntracks, sizeof(int64_t));
    uint8_t* done = calloc((size_t)ns, 1);
    int64_t* freed = calloc((size_t)ntracks, sizeof(int64_t)); // per track: given back up to here
    need_memory(at && done && freed, "the event slices");
    if (threads > 1)
    {
        #ifdef _OPENMP
            #pragma omp parallel for schedule(dynamic, 1)
        #endif
        for (int64_t s = 0; s < ns - 1; s++)
        {
            int64_t* take = at + (s + 1) * ntracks;
            for (int64_t e = SLICE(s); e < SLICE(s + 1); e++)
                take[trackGroups.tracks[e]] += trackGroups.runs[e];
        }
        for (int64_t i = ntracks; i < ns * ntracks; i++)
            at[i] += at[i - ntracks];
    }
    int busy = 0;
    int64_t below = 0; // all slices below this are done, only touched by the thread that has busy
    #ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 1)
    #endif
    for (int64_t s = 0; s < ns; s++)
    {
        // a slice moves its own copy along, the start of every slice is still needed to know what can be given back
        int64_t* cur = malloc((size_t)ntracks * sizeof(int64_t));
        need_memory(cur != NULL, "the event slices");
        memcpy(cur, at + s * ntracks, (size_t)ntracks * sizeof(int64_t));
        copy_slice(ts, cur, SLICE(s), SLICE(s + 1));
        if (threads == 1) memcpy(at + (s + 1) * ntracks, cur, (size_t)ntracks * sizeof(int64_t)); // one after the other: the next goes on from here
        free(cur);
        __atomic_store_n(&done[s], 1, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE))
        {
            int64_t w = below;
            while (w < ns && __atomic_load_n(&done[w], __ATOMIC_ACQUIRE)) w++;
            if (w > below && w < ns)
            {
                #if !defined(_WIN32) && !defined(_WIN64)
                const uintptr_t pg = (uintptr_t)sysconf(_SC_PAGESIZE);
                for (int32_t t = 0; t < ntracks; t++)
                {
                    const int64_t upto = at[w * ntracks + t];
                    if (upto - freed[t] < COPY_RELEASE_MIN) continue;
                    const uintptr_t a = ((uintptr_t)ts[t].ev + (uintptr_t)freed[t] + pg - 1) & ~(pg - 1);
                    const uintptr_t b = ((uintptr_t)ts[t].ev + (uintptr_t)upto) & ~(pg - 1);
                    if (b > a) madvise((void*)a, b - a, MADV_DONTNEED);
                    freed[t] = upto;
                }
                #endif
                #ifdef ZSTD_EVENTS
                Events_Mark(trackGroups.anchors[SLICE(w) / TG_ANCHOR]); // nothing below it is written anymore
                #endif
            }
            below = w;
            __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
        }
        #ifdef ZSTD_EVENTS
        Events_Work(); // every thread that finishes a slice helps with the blocks that are final
        #endif
    }
    #undef SLICE
    free(at);
    free(done);
    free(freed);
}


static double counttime = 0.0;
static double mergetime = 0.0;
static double tickcounttime = 0.0;
static double parsetime = 0.0;
static void printparsestatistics(void)
{
    char parsestatistics[] =
    "=============== PARSE STATISTICS ===============\n"
    "   MIDI Name:              %s\n"
    "   Filesize:               %s Bytes\n"
    "   Took:\n"
    "       Read:               %lfs (%s notes/s)\n"
    "       Merge (count):      %lfs (%s ticks/s)\n"
    "       Merge (rank):       %lfs (%s ticks/s)\n"
    "       Put together:       %lfs (%s notes/s)\n"
    "   Properties:\n"
    "       PPQ / Ticks:        %s / %s (%s has events)\n"
    "       Tracks:             %s\n"
    "       Channel Events:     %s\n"
    "       Note ON Events:     %s\n"
    "       Tempo Events:       %s\n"
    "       Time Signature(s):  %s\n"
    "       SysEx Events:       %s\n"
    "   Memory Usage:\n"
    "       Timing:             %s Bytes (%.2f bytes/entry)\n"
    "       Events:             %s Bytes (%.2f bytes/event)\n"
    "       Track Index (RLE):  %s Bytes (%s groups)\n"
    "       Total:              %s Bytes\n"
    "===============================================\n";

    char sigs[128];
    size_t sn = 0;
    int shown = 0;
    int64_t changes = 0;
    for (uint32_t i = 0; i < timesigCount; i++)
    {
        const TimeSigEvent* e = &timesigArr[i];
        if (i && e->num == timesigArr[i - 1].num && e->den_pow == timesigArr[i - 1].den_pow) continue;
        changes++;
        if (shown < 5 && sn < sizeof(sigs) - 24)
            sn += (size_t)snprintf(sigs + sn, sizeof(sigs) - sn, "%s%u/%u", shown++ ? ", " : "", (unsigned)e->num, 1u << e->den_pow);
    }
    if (changes > shown)
        snprintf(sigs + sn, sizeof(sigs) - sn, ", ... (%lld in total)", (long long)changes);
    else if (!timesigs_in_file)
        snprintf(sigs + sn, sizeof(sigs) - sn, " (none in the file)");
    if (!timesigCount)
        snprintf(sigs, sizeof(sigs), "4/4");

    uint64_t trackRLEBytes = trackGroups.runs ? trackGroups.count * 2 * sizeof(uint16_t) + ((trackGroups.count + TG_ANCHOR - 1) / TG_ANCHOR) * sizeof(int64_t) : 0;
    printf(parsestatistics, filename, 
        AddCommas(fileLen), counttime, AddCommas((totalnotes / counttime)), tickcounttime, AddCommas((maxTick / tickcounttime)), mergetime, AddCommas((maxTick / mergetime)), parsetime,
        AddCommas((totalnotes / parsetime)), AddCommas(ppq), AddCommas(maxTick), AddCommas(activetickcount), AddCommas(trackAmount),
        AddCommas(eventcount), AddCommas(totalnotes), AddCommas(tempoCount - 1), sigs, AddCommas(sysexCount - 1),
        AddCommas((uint64_t)Timing_Bytes()), ((double)Timing_Bytes() / (double)activetickcount), AddCommas(bytecount), (double)bytecount / (double)(eventcount ? eventcount : 1),
        AddCommas(trackRLEBytes), AddCommas(trackGroups.runs ? trackGroups.count : 0),
        AddCommas((uint64_t)Timing_Bytes() + bytecount + trackRLEBytes));
}

static TempoEvent_arr tempos = {0};
static SysExEvent_arr sysexs = {0};

typedef struct
{
    int64_t tick;
    uint32_t track;
} MergeNode;

// ties go to the lower track so the result is deterministic (the old qsort was not stable)
static inline int merge_less(MergeNode a, MergeNode b)
{
    return a.tick < b.tick || (a.tick == b.tick && a.track < b.track);
}

static void merge_sift_down(MergeNode* heap, int64_t n, int64_t i)
{
    MergeNode node = heap[i];
    for (;;)
    {
        int64_t child = 2 * i + 1;
        if (child >= n) 
            break;
        if (child + 1 < n && merge_less(heap[child + 1], heap[child])) 
            child++;
        if (!merge_less(heap[child], node)) 
            break;
        heap[i] = heap[child];
        i = child;
    }
    heap[i] = node;
}

// walks the groups of a track in order. a position (TTPos) can be kept and resumed
typedef struct
{ 
    int64_t j, tick, ei; 
} TTPos; // next group, tick of the group before it, next escape
typedef struct
{
    const TrackTick* d;
    const TrackEsc* e;
    TTPos p;
    int64_t tick; // the group tt_next decoded last
    uint32_t count;
} TTIter;

static inline void tt_open(TTIter* it, const TrackTick_arr* h, const TrackEsc_arr* e)
{
    it->d = h->data;
    it->e = e->data;
    it->p = (TTPos){0, 0, 0};
}

// decodes group p.j into tick / count and steps to the next
static inline __attribute__((always_inline)) void tt_next(TTIter* it)
{
    const TrackTick g = it->d[it->p.j++];
    if (UNLIKELY(g.dtick == DT_FAR)) it->p.tick = it->e[it->p.ei++].tick;
    else it->p.tick += g.dtick;
    it->count = g.size;
    it->tick = it->p.tick;
}

typedef struct
{
    int64_t curtick; // tick of the timing entry being built, -1 before the first
    int64_t out;     // index of that entry
    int64_t offset;  // events emitted so far
    int64_t entry;   // groups emitted so far
} MergeState;

// stores one run of the track index (a track is below 65536, and so is the size of a group)
static inline void tg_put(int64_t idx, int64_t offset, uint32_t count, uint32_t track)
{
    trackGroups.runs[idx] = (uint16_t)count;
    trackGroups.tracks[idx] = (uint16_t)track;
    if ((idx & (TG_ANCHOR - 1)) == 0)
        trackGroups.anchors[idx / TG_ANCHOR] = offset;
}

static inline void merge_emit(MergeState* m, int64_t tick, uint32_t count, uint32_t track, int fill)
{
    if (tick != m->curtick)
    {
        m->curtick = tick;
        m->out++;
        if (fill)
        {
            timingArr[m->out] = (TickGroup){.tick = m->curtick, .event_offset = m->offset};
        }
    }
    if (fill)
        tg_put(m->entry, m->offset, count, track);
    m->offset += count;
    m->entry++;
}

// every track's groups are already sorted by tick, so a k-way merge yields the global order directly,
// no flat copy of all groups and no qsort. fill=0 only counts distinct ticks so timingArr can be
// allocated exactly, fill=1 builds timingArr/trackGroups.
static int64_t merge_timing(TrackTick_arr* hist, int32_t tracks, int fill)
{
    MergeState m = {.curtick = -1, .out = -1};
    MergeNode* heap = malloc((tracks + 1) * sizeof(MergeNode));
    TTIter* its = calloc(tracks + 1, sizeof(TTIter));
    int64_t n = 0;
    for (int32_t t = 0; t < tracks; t++)
        if (hist[t].count > 0)
        {
            tt_open(&its[t], &hist[t], &g_esc[t]);
            tt_next(&its[t]);
            heap[n++] = (MergeNode){its[t].tick, (uint32_t)t};
        }
    for (int64_t i = n / 2 - 1; i >= 0; i--)
        merge_sift_down(heap, n, i);

    while (n > 1)
    {
        uint32_t t = heap[0].track;
        TTIter* it = &its[t];
        merge_emit(&m, it->tick, it->count, t, fill);
        if (it->p.j < hist[t].count)
        {
            tt_next(it);
            heap[0].tick = it->tick;
        }
        else
            heap[0] = heap[--n];
        merge_sift_down(heap, n, 0);
    }
    if (n == 1) // one track left (or only ever one): plain walk, no heap
    {
        uint32_t t = heap[0].track;
        TTIter* it = &its[t];
        for (;;)
        {
            merge_emit(&m, it->tick, it->count, t, fill);
            if (it->p.j >= hist[t].count) break;
            tt_next(it);
        }
    }
    free(heap);
    free(its);
    return m.out + 1;
}

// distinct tick count without a merge pass: a single track's ticks only grow, otherwise mark
// every group's tick in a bitmap and popcount it. returns -1 when the bitmap would be big next to the
// groups themselves (very sparse, very long files), the caller then counts with the merge instead.
// the bitmap is handed back through bitsOut (NULL if there is none) because the rank merge needs it
static int64_t count_distinct_ticks(TrackTick_arr* hist, int32_t tracks, int64_t total_entries, uint64_t** bitsOut)
{
    *bitsOut = NULL;
    int32_t used = 0, only = 0;
    for (int32_t t = 0; t < tracks; t++)
        if (hist[t].count > 0) { used++; only = t; }
    if (used == 0) return 0;
    if (used == 1)
    {
        int64_t distinct = 1;
        for (int64_t j = 1; j < hist[only].count; j++)
            distinct += hist[only].data[j].dtick != 0; // 0: a tick that took several groups
        return distinct;
    }

    int64_t words = (maxTick >> 6) + 1;
    if (words * 8 > total_entries * 4) return -1;
    uint64_t* bits = calloc(words, sizeof(uint64_t));
    if (!bits) return -1;
    #ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 1)
    #endif
    for (int32_t t = 0; t < tracks; t++)
    {
        TTIter it;
        tt_open(&it, &hist[t], &g_esc[t]);
        for (int64_t j = 0; j < hist[t].count; j++)
        {
            tt_next(&it);
            int64_t tick = it.tick;
            uint64_t mask = 1ull << (tick & 63);
            // most ticks are already marked by another track, a plain read keeps the cache line shared
            if (!(__atomic_load_n(&bits[tick >> 6], __ATOMIC_RELAXED) & mask))
                __atomic_fetch_or(&bits[tick >> 6], mask, __ATOMIC_RELAXED);
        }
    }
    int64_t distinct = 0;
    for (int64_t w = 0; w < words; w++)
        distinct += __builtin_popcountll(bits[w]);
    *bitsOut = bits;
    return distinct;
}

// ---- merge by counting sort ---------------------------------------------------------------------------------
// the heap merge is serial, and with hundreds of tracks every group costs log2(tracks) compares plus a cache miss.
// the tick bitmap gives each tick a dense rank in O(1) (popcount of the bits before it), which turns the merge into
// a counting sort: count what lands on each tick, prefix sum, place every group. the ticks are cut into ranges
// and every range belongs to one thread, so there are no atomics, and the result is exactly what the heap merge
// produces: ticks in order, groups of one tick ordered by track
#ifndef MERGE_RANK_MIN_TRACKS
#define MERGE_RANK_MIN_TRACKS 8 // below this the heap is shallow and about as fast (measured: break-even at 4, rank wins from 8)
#endif
#define RANK_CHUNKS 128             // ranges, so that what a range writes stays in the cache
#define RANK_CHUNKS_MANY_TRACKS 32  // with more than 4096 tracks: every track has a position per range

static inline int64_t tick_rank(const uint64_t* bits, const uint32_t* wprefix, int64_t tick)
{
    return wprefix[tick >> 6] + __builtin_popcountll(bits[tick >> 6] & ((1ull << (tick & 63)) - 1));
}

// the tick that has the given rank (r < number of distinct ticks)
static int64_t tick_of_rank(const uint64_t* bits, const uint32_t* wprefix, int64_t words, int64_t r)
{
    int64_t lo = 0, hi = words - 1;
    while (lo < hi)
    {
        int64_t mid = lo + (hi - lo + 1) / 2;
        if (wprefix[mid] <= r) lo = mid; else hi = mid - 1;
    }
    uint64_t x = bits[lo];
    for (int64_t k = r - wprefix[lo]; k > 0; k--)
        x &= x - 1; // drop the lowest set bit
    return (lo << 6) + __builtin_ctzll(x);
}

// returns 0 if it could not run (memory, too many ticks for 32 bit ranks), then nothing was modified
// except timingArr/trackGroups contents, which the heap merge overwrites completely
static int merge_by_rank(TrackTick_arr* hist, int32_t tracks, const uint64_t* bits, int64_t distinct)
{
    int64_t words = (maxTick >> 6) + 1;
    if (distinct <= 0 || distinct >= UINT32_MAX) return 0;
    int chunks = distinct < 4096 ? 1 : tracks > 4096 ? RANK_CHUNKS_MANY_TRACKS : RANK_CHUNKS;
    uint32_t* wprefix = malloc((words + 1) * sizeof(uint32_t));
    uint32_t* evcur = calloc(distinct, sizeof(uint32_t));                  // events already placed on each tick
    uint32_t* ecur = calloc(distinct, sizeof(uint32_t)); // next group index on each tick
    int64_t* tickbound = malloc((chunks + 1) * sizeof(int64_t));
    TTPos* pos = malloc((size_t)tracks * (chunks + 1) * sizeof(TTPos));        // where every (track, range) starts
    if (!wprefix || !evcur || !ecur || !tickbound || !pos)
    {
        free(wprefix); free(evcur); free(ecur); free(tickbound); free(pos);
        return 0;
    }
    uint32_t run = 0;
    for (int64_t w = 0; w < words; w++)
    {
        wprefix[w] = run;
        run += (uint32_t)__builtin_popcountll(bits[w]);
    }

    // ranges holding about the same number of distinct ticks
    tickbound[0] = 0;
    tickbound[chunks] = maxTick + 1;
    for (int c = 1; c < chunks; c++)
        tickbound[c] = tick_of_rank(bits, wprefix, words, (distinct * c / chunks) & ~(int64_t)(NOTE_ANCHOR_STRIDE - 1)); // on an anchor, so a range owns whole anchor segments

    // where every track's groups cross those tick bounds
    #ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 1)
    #endif
    for (int32_t t = 0; t < tracks; t++)
    {
        TTIter it;
        tt_open(&it, &hist[t], &g_esc[t]);
        int64_t n = hist[t].count;
        TTPos* ps = &pos[(size_t)t * (chunks + 1)];
        ps[0] = it.p;
        for (int c = 1; c < chunks; c++)
        {
            while (it.p.j < n)
            {
                TTPos save = it.p;
                tt_next(&it);
                if (it.tick >= tickbound[c]) { it.p = save; break; }
            }
            ps[c] = it.p;
        }
        ps[chunks].j = n;
    }


    // pass 1: what lands on each tick (events and, for the track index, groups)
    #ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 1)
    #endif
    for (int c = 0; c < chunks; c++)
        for (int32_t t = 0; t < tracks; t++)
        {
            const TTPos* ps = &pos[(size_t)t * (chunks + 1) + c];
            TTIter it;
            tt_open(&it, &hist[t], &g_esc[t]);
            it.p = ps[0];
            while (it.p.j < ps[1].j)
            {
                tt_next(&it);
                int64_t r = tick_rank(bits, wprefix, it.tick);
                timingArr[r].tick = it.tick;
                timingArr[r].event_offset += it.count; // totals for now, turned into start offsets below
                ecur[r]++;
            }
        }


    // prefix sums: start offset of each tick in eventArr, first group index on each tick
    int64_t events = 0;
    uint32_t groups = 0;
    for (int64_t r = 0; r < distinct; r++)
    {
        int64_t tickevents = timingArr[r].event_offset;
        timingArr[r].event_offset = events;
        events += tickevents;
        uint32_t tickgroups = ecur[r];
        ecur[r] = groups;
        groups += tickgroups;
    }


    // pass 2: place every group. tracks are visited in order, so groups of one tick end up ordered by track
    #ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 1)
    #endif
    for (int c = 0; c < chunks; c++)
        for (int32_t t = 0; t < tracks; t++)
        {
            const TTPos* ps = &pos[(size_t)t * (chunks + 1) + c];
            TTIter it;
            tt_open(&it, &hist[t], &g_esc[t]);
            it.p = ps[0];
            while (it.p.j < ps[1].j)
            {
                tt_next(&it);
                int64_t r = tick_rank(bits, wprefix, it.tick);
                int64_t offset = timingArr[r].event_offset + evcur[r];
                evcur[r] += it.count;
                tg_put(ecur[r]++, offset, it.count, t);
            }
        }
    free(wprefix); free(evcur); free(ecur); free(tickbound); free(pos);
    return 1;
}

static void free_track_index(void)
{
    free(trackGroups.runs);
    free(trackGroups.tracks);
    free(trackGroups.anchors);
    trackGroups = (TrackGroupArr){0};
}

int LoadMIDI(const char* filepath)
{
    UnloadMIDI();
    trackAmount = 0, totalnotes = 0, eventcount = 0, bytecount = 0, playednotes = 0, maxTick = 0;
    updatestatsandprint("initiating memory mapped file\n");
    
    if (!InitMMF(filepath)) 
        return midiloaded;
        
    VerifyHeader();
    trackProperties_arr tracks = {0};
    updatestatsandprint("reading events\n");

    // how many tracks there are is only known at the end of the file, and looking ahead would be a seek per track. the tables
    // are of the most there can be, memory that is never touched is never used
    TrackScan* scans = calloc(MAX_TRACKS, sizeof(TrackScan));
    g_esc = calloc(MAX_TRACKS, sizeof(TrackEsc_arr));
    io_threads = 1;
    #ifdef _OPENMP
        io_threads = omp_get_max_threads();
    #endif
    io_pos = malloc((size_t)io_threads * sizeof(IoPos));
    need_memory(scans && g_esc && io_pos, "the track tables");
    for (int i = 0; i < io_threads; i++)
        io_pos[i].at = INT64_MAX;
    double start = get_time();
    int32_t loadedtracks = 0;
    int moretracks = 1;

    #ifdef _OPENMP
        #pragma omp parallel
    #endif
    {
        int thread = 0;
        #ifdef _OPENMP
            thread = omp_get_thread_num();
        #endif
        for (;;)
        {
            // the next track: its header is right after the track before it. a thread that waits for its turn has no place in the
            // file, the one that has the turn may be waiting in io_want for everybody else to move on
            __atomic_store_n(&io_pos[thread].at, INT64_MAX, __ATOMIC_RELAXED);
            int32_t i = -1;
            trackProperties track = {0};
            #ifdef _OPENMP
                #pragma omp critical(nexttrack)
            #endif
            if (moretracks)
            {
                if (filePos < fileLen && trackAmount < MAX_TRACKS)
                {
                    io_want(thread, (int64_t)filePos, (int64_t)filePos + 8);
                    moretracks = IndexTrack(&tracks);
                }
                else
                    moretracks = 0;
                if (moretracks)
                {
                    i = trackAmount - 1;
                    track = tracks.data[i];
                    __atomic_store_n(&io_pos[thread].at, track.start, __ATOMIC_RELAXED);
                }
            }
            if (i < 0) break;
            TrackScan* ts = &scans[i];
            ScanTrack(filePtr + track.start, filePtr + track.start + track.length, ts, &g_esc[i], (uint32_t)i, thread);
            TrackEsc_arr_shrink(&g_esc[i]);
            ATOMIC_ADD(eventcount, ts->events);
            ATOMIC_ADD(bytecount, ts->bytes);
            ATOMIC_ADD(totalnotes, ts->notes);
            #ifdef _OPENMP
                #pragma omp critical(progress)
            #endif
            {
                if (ts->endtick > maxTick) maxTick = ts->endtick;
                loadedtracks++;
                printf("%s tracks read, at %s / %s MB, %s notes\r", AddCommas(loadedtracks), AddCommas((track.start + track.length) >> 20), AddCommas(fileLen >> 20), AddCommas(totalnotes));
            }
        }
    }
    free(io_pos);
    io_pos = NULL;
    munmap(filePtr, fileLen); // everything is in scans now
    filePtr = NULL;
    double end = get_time();
    counttime = end - start;
    playednotes = totalnotes;

    // the meta events in the order of the tracks
    TrackTick_arr* histogram = calloc((size_t)trackAmount + 1, sizeof(TrackTick_arr));
    for (int32_t i = 0; i < trackAmount; i++)
    {
        TrackScan* ts = &scans[i];
        histogram[i] = ts->groups;
        for (int64_t k = 0; k < ts->tempos.count; k++) TempoEvent_arr_push(&tempos, ts->tempos.data[k]);
        for (int64_t k = 0; k < ts->timesigs.count; k++) TimeSigEvent_arr_push(&timesigs, ts->timesigs.data[k]);
        for (int64_t k = 0; k < ts->sysexs.count; k++) SysExEvent_arr_push(&sysexs, ts->sysexs.data[k]);
        for (int64_t k = 0; k < ts->bends.count; k++)
        {
            ts->bends.data[k].seq = (uint32_t)bends.count;
            BendEvent_arr_push(&bends, ts->bends.data[k]);
        }
        TempoEvent_arr_free(&ts->tempos);
        TimeSigEvent_arr_free(&ts->timesigs);
        SysExEvent_arr_free(&ts->sysexs);
        BendEvent_arr_free(&ts->bends);
    }

    updatestatsandprint("\ncounting active ticks\n");
    int64_t total_entries = 0;
    for (int32_t i = 0; i < trackAmount; i++)
        total_entries += histogram[i].count;
    
    uint64_t* tickbits = NULL;
    double tickcountstart = get_time();
    activetickcount = count_distinct_ticks(histogram, trackAmount, total_entries, &tickbits);
    if (activetickcount < 0)
        activetickcount = merge_timing(histogram, trackAmount, 0);
    tickcounttime = get_time() - tickcountstart;
    
    int32_t usedtracks = 0;
    for (int32_t i = 0; i < trackAmount; i++)
        usedtracks += histogram[i].count > 0;

    updatestatsandprint("merging per track timing into main timing array and track RLE\n");
    timingArr = calloc(activetickcount + 1, sizeof(TickGroup));
    noteAnchor = calloc((size_t)(activetickcount >> NOTE_ANCHOR_SHIFT) + 1, sizeof(uint64_t));
    // the track index is needed to put the events together, also when it is not kept for the track colors
    trackGroups.runs = malloc((size_t)total_entries * sizeof(uint16_t) + 1);
    trackGroups.tracks = malloc((size_t)total_entries * sizeof(uint16_t) + 1);
    trackGroups.anchors = malloc((size_t)((total_entries + TG_ANCHOR - 1) / TG_ANCHOR + 1) * sizeof(int64_t));
    trackGroups.count = total_entries;
    need_memory(timingArr && noteAnchor && trackGroups.runs && trackGroups.tracks && trackGroups.anchors, "the tick groups and the track index");
    int merged = 0;
    // the rank merge needs 8 bytes per distinct tick on top, only worth it when ticks are shared
    double mergestart = get_time();
    if (tickbits && usedtracks >= MERGE_RANK_MIN_TRACKS && activetickcount * 8 <= total_entries * 4)
        merged = merge_by_rank(histogram, trackAmount, tickbits, activetickcount);
    if (!merged)
        merge_timing(histogram, trackAmount, 1);
    free(tickbits);
    mergetime = get_time() - mergestart;

    for (int32_t i = 0; i < trackAmount; i++) // the merge is done with them
    {
        TrackTick_arr_free(&histogram[i]);
        TrackEsc_arr_free(&g_esc[i]);
    }
    free(histogram);
    free(g_esc);
    g_esc = NULL;
    Timing_Compact((int64_t)bytecount); // the groups are packed from here on (the merge is the last to need them as an array)
    updatestatsandprint("creating main event array\n");
    eventArr = calloc(bytecount + 8, 1); // 8 spare bytes: nothing reads them, they keep a decoder's lookahead inside the allocation
#ifdef ZSTD_EVENTS
    Events_Begin((int64_t)bytecount); // compresses what is finished as the parse goes, the raw stream is never whole in memory
#endif

    need_memory(eventArr != NULL, "the event array");
    updatestatsandprint("putting the events of the tracks together\n");
    start = get_time();
    CopyEvents(scans, trackAmount);
    for (int32_t i = 0; i < trackAmount; i++)
        free(scans[i].buf);
    free(scans);
    end = get_time();
    parsetime = end - start;
    if (!trackcolors)
        free_track_index();
#ifdef ZSTD_EVENTS
    updatestatsandprint("\ncompressing events\n");
    if (!Events_End())
        puts("the events stay raw"); // Events_Begin had no memory for the block table, ev_base reads the raw stream then
#endif
    updatestatsandprint("\nfinalizing events and sorting metadata\n");
    Notes_BuildAnchors();
    TempoEvent tev = {INT64_MAX, 500000};
    TempoEvent_arr_push(&tempos, tev);
    SysExEvent sex = {.tick = INT64_MAX};
    SysExEvent_arr_push(&sysexs, sex);

    qsort(tempos.data, tempos.count, sizeof(TempoEvent), cmp_tick);
    finalize_timesigs();
    if (bends.count > 1) qsort(bends.data, bends.count, sizeof(BendEvent), cmp_bend);
    bendArr = bends.data;
    bendCount = bends.count;
    qsort(sysexs.data, sysexs.count, sizeof(SysExEvent), cmp_tick);
    tempoArr = tempos.data;
    sysexArr = sysexs.data;
    tempoCount = tempos.count;
    timesigArr = timesigs.data;
    timesigCount = (uint32_t)timesigs.count;
    sysexCount = sysexs.count;
    trackProperties_arr_free(&tracks);
    midiloaded = 1;
    retire_filename();
    owned_filename = (char*)getfilename(filepath);
    filename = owned_filename;
    printparsestatistics();
    return midiloaded;
}

void UnloadMIDI(void)
{
    if (!midiloaded) return;
    midiloaded = 0;
    Playback_StopAndWait(); // the playback thread reads eventArr/timingArr, don't free them under it
    trackAmount = 0;
    totalnotes = 0;
    eventcount = 0;
    bytecount = 0;
    activetickcount = 0;
    filename = "no midi loaded";
    retire_filename();
    filename_len = 0;
    
    for (uint32_t i = 0; i < sysexCount; i++)
        free(sysexArr[i].message);
    
    TempoEvent_arr_free(&tempos);
    TimeSigEvent_arr_free(&timesigs);
    BendEvent_arr_free(&bends);
    bendArr = NULL;
    bendCount = 0;
    SysExEvent_arr_free(&sysexs);
    free(eventArr);
    Events_Free();
    Timing_Free();
    free(noteAnchor);
    free_track_index();
    sysexArr = NULL;
    tempoArr = NULL;
    timesigArr = NULL;
    timesigCount = 0;
    eventArr = NULL;
    timingArr = NULL;
    noteAnchor = NULL;
    puts("successfully freed midi");
}