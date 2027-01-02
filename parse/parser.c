#include "parser.h"
#include "midistorage.h"
#include "parallel.h"
#include "../misc/console.h"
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

typedef struct
{
    int64_t start;
    uint32_t length;
} trackProperties;

static uint8_t* filePtr = NULL;
static uint64_t fileLen = 0;
static uint64_t filePos = 0;
int32_t trackAmount = 0;
#define MAX_TRACKS 65536 // the track index has 16 bits for the track
int32_t midiloaded = 0, trackcolors = 1;
static int keepIndex; // trackcolors when the load started, it can be toggled while that goes on
static uint64_t eventcount = 0; // channel events
static uint64_t bytecount = 0;  // bytes they take in eventArr (see midistorage.h)

DEFINE_ARRAY(trackProperties);

DEFINE_ARRAY(TempoEvent);
DEFINE_ARRAY(TimeSigEvent);
static TimeSigEvent_arr timesigs = {0};
static TempoEvent_arr tempos = {0};
static int64_t temposInFile = 0; // before the ones that change nothing are dropped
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
// there, so putting the file together is copying groups. a group is what one track does at one tick, and groups has a pair for each
// (see midistorage.h): the distance in ticks to the track's group before it, and the size of its events in bytes, less 1. a group that is
// very big is several, of the same tick
typedef struct
{
    uint8_t* ev;
    int64_t bytes, cap; // of ev
    int64_t events, notes, endtick;
    uint8_t* groups;
    int64_t groupBytes, groupCap, groupCount;
    TempoEvent_arr tempos;
    TimeSigEvent_arr timesigs;
    BendEvent_arr bends;
    SysExEvent_arr sysexs;
    int64_t toldBytes, toldNotes, toldEvents, toldEv, toldGroups; // what read_progress knows of already
    uint8_t status;                  // of the last event
} TrackScan;
#define SCAN_PAD 16 // spare bytes after ev, the copy reads past the end

static void need_memory(int ok, const char* what)
{
    if (!ok) Console_Fatal("out of memory for %s", what);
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

// how the loading goes: in the line at the bottom of the terminal, and in the window in place of the name. the window reads that without a lock, so the next text
// goes into another buffer. not from two threads at once
static void loading_says(const char* fmt, ...)
{
    static char texts[4][512];
    static int last;
    va_list args;
    char temp[512];

    va_start(args, fmt);
    vsnprintf(temp, sizeof(temp), fmt, args);
    va_end(args);

    Console_Status("%s", temp);

    last = (last + 1) % 4;
    char *src = temp, *dst = texts[last];
    while (*src)
    {
        if (*src != '\n' && *src != '\r')
            *dst++ = *src;
        src++;
    }
    *dst = '\0';

    __atomic_store_n(&filename, texts[last], __ATOMIC_RELEASE);
}

static void loading_failed(const char* why)
{
    loading_says("%s", why);
    Console_Status("%s", "");
    Console_Warn("%s", why);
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
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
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
    pthread_mutex_unlock(&lock);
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
        loading_failed("error getting file properties, does the file even exist?");
        if (filehandle != INVALID_HANDLE_VALUE)
            CloseHandle(filehandle);
        return 0;
    }
    HANDLE mapfilehandle = CreateFileMapping(filehandle, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(filehandle);
    if (!mapfilehandle)
    {
        loading_failed("error creating file mapping");
        return 0;
    }
    fileLen = fileSize.QuadPart;
    filePos = 0;
    filePtr = MapViewOfFile(mapfilehandle, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapfilehandle);
    if (!filePtr)
    {
        loading_failed("error mapping file view");
        return 0;
    }
    io_lead_init();
    Console_Note("successfully initiated memory mapped file with %llu bytes in size\n", (unsigned long long)fileLen);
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
        loading_failed("error getting filesize, does the file even exist?");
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
        loading_failed("mmap failed");
        return 0;
    }
    io_lead_init();
    Console_Note("successfully initiated memory mapped file with %llu bytes in size\n", (unsigned long long)fileLen);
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
        Console_Warn("wtf is wrong with your varlen, its showing length being %s\n", AddCommas(val));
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
            Console_Warn("issue searching for %s\n", text);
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
            Console_Warn("MIDI format 2 unsupported");
        if (headersize != 6) 
            Console_Warn("Incorrect header size of %d\n", headersize);
    }
    else
    {
        Console_Warn("Header issue");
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

// sorts the tempos and drops the ones that change nothing, some files have millions of them
static void finalize_tempos(void)
{
    temposInFile = tempos.count;
    int64_t n = 0;
    for (int64_t i = 1; i < tempos.count; i++)
        if (tempos.data[i].tick < tempos.data[i - 1].tick)
        {
            qsort(tempos.data, tempos.count, sizeof(TempoEvent), cmp_tick);
            break;
        }
    for (int64_t i = 0; i < tempos.count; i++)
        if (n == 0 || tempos.data[i].microsec != tempos.data[n - 1].microsec) tempos.data[n++] = tempos.data[i];
    tempos.count = n;
    TempoEvent_arr_push(&tempos, (TempoEvent){INT64_MAX, 500000});
    TempoEvent_arr_shrink(&tempos);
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

// the head of an event's run in eventArr (see midistorage.h), status << 8 | third byte, and in *size how many bytes of that are there. a
// run is a stretch of events of one group with the same head
#define NO_HEAD 0xFFFFFFFFu
static inline __attribute__((always_inline)) uint32_t run_head(uint32_t st, uint32_t d2, uint32_t* size)
{
    const uint32_t vel0 = ((st & 0xF0) == 0x90) & (d2 == 0); // a note off
    const uint32_t off = vel0 | ((st & 0xF0) == 0x80);
    const uint32_t full = ((st & 0xF0) == 0x90) & ((d2 & 0x7F) == 127);
    *size = 2 - (off | full);
    return ((st ^ (vel0 << 4)) + full * 0x60) << 8 | (off ? 64u : (d2 & 0x7F));
}

// ---- the scan ------------------------------------------------------------------------------------------------------
// reads one track, once, front to back: its channel events are encoded into ts->ev, the size and the tick of every group go to
// ts->groups, and the tempo, time signature, pitch and sysex events to their lists. the file is not needed after it
// the track is scanned in segments of this many bytes, the room for what comes out is made before each. a group that is bigger than
// GROUP_SPLIT by then is closed. a segment makes at most 1.5 times its size, so the size of a group fits in the 16 bits the merge has for it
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
    const int64_t needEv = pos + in + in / 2 + 64, needGroups = ts->groupBytes + in + 2 * PAIR_MAX; // the pair of a group is not longer than what it is made of
    if (needEv > ts->cap)
    {
        ts->cap = MAX(needEv, ts->cap * 2);
        ts->ev = realloc(ts->ev, (size_t)ts->cap + SCAN_PAD);
    }
    if (needGroups > ts->groupCap)
    {
        ts->groupCap = MAX(needGroups, ts->groupCap * 2);
        ts->groups = realloc(ts->groups, (size_t)ts->groupCap);
    }
    need_memory(ts->ev && ts->groups, "the events of a track");
}

// the line that says how far it is. the threads tell what they have read about every megabyte, and it is printed when that makes one more,
// but not more often than a screen can show it
#define PROGRESS_BYTES (1 << 20)
#define PROGRESS_SEC (1.0 / 60)
static int64_t readBytes, readNotes, readEvents, readEv, readGroups, readTick, readTempos, readSysex; // readEv: bytes the events take in memory
static int32_t readTracks;
static double progressTime; // of the last one, under the lock
static pthread_mutex_t progressLock = PTHREAD_MUTEX_INITIALIZER;

// the bar: which parts of the file have been read, in the color their track will have
#define BAR_PIECES 1024
static uint16_t barPieces[BAR_PIECES];
static void bar_add(int64_t from, int64_t to, int color)
{
    for (int64_t i = from * BAR_PIECES / (int64_t)fileLen; i < BAR_PIECES && i * (int64_t)fileLen < to * BAR_PIECES; i++)
        __atomic_store_n(&barPieces[i], (uint16_t)(color + 1), __ATOMIC_RELAXED);
}

// while merging it is drawn over with what goes where in eventArr. returns the offset at which the next piece starts
static int64_t __attribute__((noinline)) bar_place(int64_t off, int64_t size, int color)
{
    const int64_t total = (int64_t)bytecount;
    int64_t i = off * BAR_PIECES / total;
    do __atomic_store_n(&barPieces[i], (uint16_t)(color + 1), __ATOMIC_RELAXED);
    while (++i < BAR_PIECES && i * total < (off + size) * BAR_PIECES);
    return (i * total + BAR_PIECES - 1) / BAR_PIECES;
}
static int64_t mergedNotes; // for the notes/s while merging

static void new_palette(void)
{
    for (int i = 0; i < 256; i++)
    {
        const uint32_t c = (uint32_t)(rand() % (0x1000000 - 0x808080) + 0x808080);
        trackPalette[i][0] = (c >> 16) & 0xFF;
        trackPalette[i][1] = (c >> 8) & 0xFF;
        trackPalette[i][2] = c & 0xFF;
    }
}

static void print_progress(void) // with the lock, so that it never goes back
{
    loading_says("%s tracks read, at %s / %s MB, %s notes", AddCommas(__atomic_load_n(&readTracks, __ATOMIC_RELAXED)), AddCommas(__atomic_load_n(&readBytes, __ATOMIC_RELAXED) >> 20),
                 AddCommas((int64_t)(fileLen >> 20)), AddCommas(__atomic_load_n(&readNotes, __ATOMIC_RELAXED)));
}

// bytes and notes: of the track, up to now. it starts at `start` in the file. status: of its last event
typedef struct { int64_t events, ev, groups, tick; } Seen; // of the track, up to now

static void __attribute__((noinline)) read_progress(TrackScan* ts, uint32_t track, int64_t start, uint32_t status, int64_t bytes, int64_t notes, Seen seen, int done)
{
    const int64_t more = bytes - ts->toldBytes;
    if (more < PROGRESS_BYTES && !done) return;
    bar_add(start + ts->toldBytes, start + bytes, (int)((trackcolors ? (track & 15) << 4 : 0) | (status & 15)));
    __atomic_fetch_add(&readNotes, notes - ts->toldNotes, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readTracks, done, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readEvents, seen.events - ts->toldEvents, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readEv, seen.ev - ts->toldEv, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readGroups, seen.groups - ts->toldGroups, __ATOMIC_RELAXED);
    ts->toldEvents = seen.events;
    ts->toldEv = seen.ev;
    ts->toldGroups = seen.groups;
    for (int64_t was = __atomic_load_n(&readTick, __ATOMIC_RELAXED); seen.tick > was && !__atomic_compare_exchange_n(&readTick, &was, seen.tick, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {}
    if (done)
    {
        __atomic_fetch_add(&readTempos, ts->tempos.count, __ATOMIC_RELAXED);
        __atomic_fetch_add(&readSysex, ts->sysexs.count, __ATOMIC_RELAXED);
    }
    const int64_t before = __atomic_fetch_add(&readBytes, more, __ATOMIC_RELAXED);
    ts->toldBytes = bytes;
    ts->toldNotes = notes;
    if (before / PROGRESS_BYTES == (before + more) / PROGRESS_BYTES || pthread_mutex_trylock(&progressLock) != 0) return; // or somebody else is at it
    const double now = get_time();
    if (now - progressTime >= PROGRESS_SEC)
    {
        progressTime = now;
        print_progress();
    }
    pthread_mutex_unlock(&progressLock);
}

static NOIPA void ScanTrack(const uint8_t* p, const uint8_t* trackEnd, TrackScan* ts, uint32_t trk, int thread)
{
    int64_t abs = 0;                // tick of the open group
    int64_t prevtick = 0;           // tick of the last closed group
    int64_t notes = 0, events = 0;
    uint8_t prevEvent = 0x80;       // data before any status (a corrupt track) is note offs, every status in eventArr has bit 7 set
    uint32_t lastkey = NO_HEAD;   // head of the open run, NO_HEAD while the open group has no events
    uint8_t* out = NULL;            // ts->ev, the next byte goes to out[pos]
    uint8_t* groups = NULL;
    int64_t pos = 0, gstart = 0; // gstart: where the open group starts
    int64_t n = 0, count = 0;    // closed groups: their bytes in groups, how many
    const uint8_t* segEnd = p;      // there is room for what is before this
    const uint8_t* const trackStart = p;

    // closes the open group if there are events in it and FLUSH is 1. there is no branch on it, the time advances too irregularly to
    // predict: the pair is always written, the index only moves if the group really ended. the last event's run ends with it, since no
    // head is equal to NO_HEAD
    #define GROUP_STEP(FLUSH) do { \
        const uint32_t fl_ = (FLUSH); \
        const uint64_t dt_ = (uint64_t)(abs - prevtick), size_ = (uint64_t)(pos - gstart - 1); \
        const uint32_t far_ = dt_ >= 15, big_ = size_ >= 15; \
        groups[n] = (uint8_t)((far_ ? 15 : dt_) << 4 | (big_ ? 15 : size_)); \
        if (fl_ & (far_ | big_)) n = pair_put(groups + n, dt_, size_) - groups - 1; \
        n += fl_; \
        count += fl_; \
        prevtick = fl_ ? abs : prevtick; \
        gstart = fl_ ? pos : gstart; \
        lastkey |= 0u - fl_; \
    } while (0)
    // writes one event. a different head than the last event's starts a run
    #define EMIT(ST, D2, NOTE) do { \
        uint32_t headSize_; \
        const uint32_t key_ = run_head(ST, D2, &headSize_); \
        const uint32_t new_ = key_ != lastkey; \
        out[pos] = (uint8_t)(key_ >> 8); \
        out[pos + 1] = (uint8_t)key_; \
        pos += headSize_ & (0u - new_); \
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
            read_progress(ts, trk, trackStart - filePtr, prevEvent, p - trackStart, notes, (Seen){events, pos, count, abs}, 0);
            ts->groupBytes = n;
            scan_reserve(ts, pos, segEnd - p);
            out = ts->ev;
            groups = ts->groups;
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
                    Console_Warn("okay i might be hallucinating but why the FUCK does your midi have a timesig like %d / 2^%d ???? im not adding this ????\n", p[0], p[1]);
                else
                    TimeSigEvent_arr_push(&ts->timesigs, (TimeSigEvent){abs, 0, 0, p[0], p[1]});
            }
            p += len;
        }
    }
    ts->endtick = abs;
    ts->status = prevEvent;
    if (pos > 0) GROUP_STEP(pos != gstart);
    ts->groupBytes = n;
    ts->groupCount = count;
    ts->bytes = pos;
    ts->events = events;
    ts->notes = notes;
    if (pos == 0)
    {
        free(ts->ev);
        ts->ev = NULL;
        ts->cap = 0;
        free(ts->groups);
        ts->groups = NULL;
    }
    else if (ts->cap > pos) // drop the doubling slack, only tracks still being scanned keep any
    {
        uint8_t* b = realloc(ts->ev, (size_t)pos + SCAN_PAD);
        if (b) { ts->ev = b; ts->cap = pos; }
    }
    if (pos > 0)
    {
        uint8_t* g = realloc(ts->groups, (size_t)n + PAIR_MAX);
        if (g) ts->groups = g;
    }
    TempoEvent_arr_shrink(&ts->tempos);
    #undef GROUP_STEP
    #undef EMIT
}

static double counttime = 0.0;
static double mergetime = 0.0;
static const char statisticsText[] =
    "=============== PARSE STATISTICS ===============\n"
    "   MIDI Name:              %s\n"
    "   Filesize:               %s Bytes\n"
    "   Took:\n"
    "       Read:               %lfs (%s notes/s)\n"
    "       Merge:              %lfs (%s notes/s)\n"
    "   Properties:\n"
    "       PPQ / Ticks:        %s / %s (%s has events)\n"
    "       Tracks:             %s\n"
    "       Channel Events:     %s\n"
    "       Note ON Events:     %s\n"
    "       Tempo Events:       %s\n"
    "       Time Signature(s):  %s\n"
    "       SysEx Events:       %s\n"
    "   Memory Usage:\n"
    "       Timing:             %s\n"
    "       Events:             %s Bytes (%.2f bytes/event)\n"
    "       Track Index (RLE):  %s (%s groups)\n"
    "       Total:              %s Bytes\n"
    "===============================================\n";

// ---- the statistics while loading --------------------------------------------------------------------------------------
// drawn over and over by a thread of its own, from what the ones that load have told so far. "..." is what is not known yet
enum { LOADING_READ, LOADING_MERGE, LOADING_REST };
static struct
{
    pthread_t thread;
    int running, quit, stage; // the stage is set after what it makes known
    double readStart, mergeStart;
    const char* name;
} loading;

static void print_loading(void)
{
    const int stage = __atomic_load_n(&loading.stage, __ATOMIC_ACQUIRE);
    const double now = get_time();
    const double readSec = stage == LOADING_READ ? now - loading.readStart : counttime;
    const double mergeSec = stage == LOADING_READ ? 0.0 : stage == LOADING_MERGE ? now - loading.mergeStart : mergetime;
    const int64_t notes = __atomic_load_n(&readNotes, __ATOMIC_RELAXED), events = __atomic_load_n(&readEvents, __ATOMIC_RELAXED);
    const int64_t placed = stage == LOADING_MERGE ? __atomic_load_n(&mergedNotes, __ATOMIC_RELAXED) : notes; // what Merge: has done
    const int64_t ev = __atomic_load_n(&readEv, __ATOMIC_RELAXED), groups = __atomic_load_n(&readGroups, __ATOMIC_RELAXED);
    Console_BlockLive(statisticsText, loading.name, AddCommas((int64_t)fileLen),
        readSec, AddCommas(readSec > 0.0 ? (int64_t)(notes / readSec) : 0),
        mergeSec, mergeSec > 0.0 ? AddCommas((int64_t)(placed / mergeSec)) : "...",
        AddCommas(ppq), AddCommas(__atomic_load_n(&readTick, __ATOMIC_RELAXED)), "...",
        AddCommas(__atomic_load_n(&readTracks, __ATOMIC_RELAXED)), AddCommas(events), AddCommas(notes),
        AddCommas(__atomic_load_n(&readTempos, __ATOMIC_RELAXED)), "...", AddCommas(__atomic_load_n(&readSysex, __ATOMIC_RELAXED)),
        "...", AddCommas(ev), (double)ev / (double)(events ? events : 1), "...", AddCommas(groups), "...");
}

static void* loading_thread(void* arg)
{
    (void)arg;
    for (int i = 0; !__atomic_load_n(&loading.quit, __ATOMIC_ACQUIRE); i++)
    {
        if (i % 6 == 0) print_loading(); // 30 times a second or so, and it ends at once when the loading does
        usleep(5000);
    }
    return NULL;
}

static void loading_show(const char* path)
{
    const char* name = path;
    for (const char* p = path; *p; p++)
        if (*p == '/' || *p == '\\') name = p + 1;
    loading.name = name;
    loading.quit = 0;
    loading.stage = LOADING_READ;
    loading.readStart = get_time();
    loading.running = Console_IsLive() && pthread_create(&loading.thread, NULL, loading_thread, NULL) == 0;
}

static void loading_show_end(void)
{
    if (!loading.running) return;
    __atomic_store_n(&loading.quit, 1, __ATOMIC_RELEASE);
    pthread_join(loading.thread, NULL);
    loading.running = 0;
}

static void printparsestatistics(void)
{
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

    uint64_t trackRLEBytes = trackGroups.data ? (uint64_t)trackGroups.bytes + (uint64_t)((trackGroups.count + TG_ANCHOR - 1) / TG_ANCHOR) * sizeof(TrackAnchor) : 0;
    char timing[96], index[48];
    snprintf(timing, sizeof(timing), "%s Bytes (%.2f bytes/entry)", AddCommas((uint64_t)Timing_Bytes()), (double)Timing_Bytes() / (double)activetickcount);
    snprintf(index, sizeof(index), "%s Bytes", AddCommas(trackRLEBytes));
    Console_Block(statisticsText, filename,
        AddCommas(fileLen), counttime, AddCommas((totalnotes / counttime)), mergetime, AddCommas((totalnotes / mergetime)),
        AddCommas(ppq), AddCommas(maxTick), AddCommas(activetickcount), AddCommas(trackAmount),
        AddCommas(eventcount), AddCommas(totalnotes), AddCommas(temposInFile), sigs, AddCommas(sysexCount - 1),
        timing, AddCommas(bytecount), (double)bytecount / (double)(eventcount ? eventcount : 1),
        index, AddCommas(trackGroups.count),
        AddCommas((uint64_t)Timing_Bytes() + bytecount + trackRLEBytes));
}

static SysExEvent_arr sysexs = {0};

// ---- putting the file together -------------------------------------------------------------------------------------
// every track has its groups in the order of their ticks, and the file is all of them by tick, those of a tick in the order of the tracks.
// the ticks are cut into chunks, and a chunk is done in one go: its groups are put in order, and the packed tick groups, the track
// index and the events are written as they are read later, so nothing is in memory in a bigger form in between. the memory of the tracks
// goes back to the system as the chunks get done (a no-op on Windows), so the file is not in memory twice either

// a place in the groups of a track
typedef struct
{
    const uint8_t* p;   // the pair of the next one
    int64_t tick;       // of the one before it
    int64_t off;        // where its events start in ev
    int64_t n;          // how many are before it
} TrackPos;

static inline int64_t tp_next(TrackPos* at, uint32_t* size)
{
    uint64_t dt, sz;
    at->p = pair_get(at->p, &dt, &sz);
    at->tick += (int64_t)dt;
    at->off += (int64_t)sz + 1;
    at->n++;
    *size = (uint32_t)sz + 1;
    return at->tick;
}

typedef struct { uint16_t track, size; } Group; // a group of a track, as the merge of a chunk orders them

// what a chunk writes. the stream and the index have positions in the chunk's own buffers until all are done
typedef struct
{
    uint8_t* time;      // see tmStream
    uint8_t* index;     // see TrackGroupArr
    int64_t timeN, timeCap, indexN, indexCap;
    int64_t firstBlock, firstAnchor; // the first tick block and the first anchor of the index that start in it
    int64_t idx, tick, tickOff;      // the tick group that is being written, and where it starts
    int64_t group, off, end;         // the next group, where it goes in eventArr, and the end of the chunk there
    uint32_t track;                  // of the group before
    int64_t counted;                 // the note ons before this are in noteAnchor
    int64_t paint;                   // the bar is drawn again by the group that reaches this offset
    uint8_t* ev;                     // where the events go, by their place in the stream: eventArr, or the buffer of the writer when they are compressed
    #ifdef ZSTD_EVENTS
    EvWriter* writer;
    int64_t evFrom, evEnd;           // what is in the buffer and not handed over is from here on, and the end of its block
    #endif
} MergeOut;

static void __attribute__((noinline)) out_grow(uint8_t** data, int64_t* cap)
{
    *cap = *cap * 2 + 4096;
    *data = realloc(*data, (size_t)*cap);
    need_memory(*data != NULL, "the tick groups and the track index");
}

static MergeOut out_start(int64_t idx, int64_t group, int64_t off, int64_t end)
{
    return (MergeOut){.idx = idx - 1, .tick = -1, .group = group, .off = off, .counted = off, .end = end, .firstBlock = idx >> TIMING_BLOCK_SHIFT, .firstAnchor = (group + TG_ANCHOR - 1) / TG_ANCHOR, .ev = eventArr};
}

// adds the note ons of the groups since the last call to the ones of their tick block, while they are still in the cache
static void __attribute__((noinline)) out_count(MergeOut* m)
{
    if (m->off > m->counted)
    {
        const uint64_t n = (uint64_t)Notes_Count(m->ev + m->counted, m->ev + m->off);
        noteAnchor[m->idx >> NOTE_ANCHOR_SHIFT] += n;
        __atomic_fetch_add(&mergedNotes, (int64_t)n, __ATOMIC_RELAXED);
    }
    m->counted = m->off;
}

#ifdef ZSTD_EVENTS
static void out_open(MergeOut* m, EvWriter* w)
{
    m->evEnd = INT64_MAX;
    if (eventArr) return; // they stay raw, see Events_Begin
    if (!w->buf) w->buf = malloc(EV_ROOM);
    need_memory(w->buf != NULL, "the merge");
    m->writer = w;
    m->evFrom = m->off;
    m->evEnd = (m->off & ~(int64_t)(EV_BLOCK - 1)) + EV_BLOCK;
    m->ev = w->buf - (m->evEnd - EV_BLOCK); // out of the buffer on purpose, only the block is used
}

// hands over what there is of the block. a group can go on in the next one, that part moves to the front
static void __attribute__((noinline)) out_flush(MergeOut* m)
{
    if (eventArr) return;
    out_count(m);
    const int64_t to = MIN(m->off, m->evEnd);
    if (to > m->evFrom) Events_Put(m->writer, m->ev + m->evFrom, m->evFrom, to);
    m->evFrom = to;
    if (to < m->evEnd) return;
    memcpy(m->writer->buf, m->writer->buf + EV_BLOCK, (size_t)(m->off - to));
    m->ev -= EV_BLOCK;
    m->evEnd += EV_BLOCK;
}
#endif

static inline __attribute__((always_inline)) void out_tick(MergeOut* m, int64_t tick)
{
    if (((m->idx + 1) & (TIMING_BLOCK - 1)) == 0) out_count(m); // the block before is complete
    if ((++m->idx & (TIMING_BLOCK - 1)) == 0)
    {
        const int64_t b = m->idx >> TIMING_BLOCK_SHIFT;
        tmAnchorTick[b] = tick;
        tmAnchorOff[b] = m->off;
        tmAnchorPos[b] = (uint64_t)m->timeN;
    }
    else
    {
        if (UNLIKELY(m->timeCap - m->timeN < PAIR_MAX)) out_grow(&m->time, &m->timeCap);
        m->timeN = pair_put(m->time + m->timeN, (uint64_t)(tick - m->tick - 1), (uint64_t)(m->off - m->tickOff - 1)) - m->time;
    }
    m->tick = tick;
    m->tickOff = m->off;
}

static inline __attribute__((always_inline)) void out_group(MergeOut* m, uint32_t track, uint32_t size, const uint8_t* events)
{
    if (UNLIKELY(m->off + size > m->paint)) m->paint = bar_place(m->off, size, (int)((keepIndex ? (track & 15) << 4 : 0) | (events[0] & 15)));
    if (keepIndex)
    {
        if (UNLIKELY(m->indexCap - m->indexN < PAIR_MAX)) out_grow(&m->index, &m->indexCap);
        if ((m->group & (TG_ANCHOR - 1)) == 0)
        {
            trackGroups.anchors[m->group / TG_ANCHOR] = (TrackAnchor){m->off, m->indexN};
            m->track = 0;
        }
        const int64_t d = (int64_t)track - (int64_t)m->track;
        m->indexN = pair_put(m->index + m->indexN, d < 0 ? (uint64_t)(-2 * d - 1) : (uint64_t)(2 * d), size - 1) - m->index;
        m->track = track;
    }
    m->group++;
    if (size <= 16 && m->end - m->off >= 16) memcpy(m->ev + m->off, events, 16); // nearly all of them. the next group is written over what is too much
    else memcpy(m->ev + m->off, events, size);
    m->off += size;
    #ifdef ZSTD_EVENTS
    if (UNLIKELY(m->off >= m->evEnd)) out_flush(m);
    #endif
}

// out_group for all groups of one tick. every byte written may alias *m and events[], so what changes per group is kept in locals,
// or it would be loaded and stored again for each one
static inline __attribute__((always_inline)) void out_groups(MergeOut* m, const Group* g, const Group* gEnd, const uint8_t** events)
{
    const int index = keepIndex;
    if (index)
        while (UNLIKELY(m->indexCap - m->indexN < (gEnd - g) * PAIR_MAX)) out_grow(&m->index, &m->indexCap);
    uint8_t* ev = m->ev;
    uint8_t* ix = index ? m->index + m->indexN : NULL;
    int64_t off = m->off, group = m->group, paint = m->paint;
    uint32_t last = m->track;
    for (; g < gEnd; g++, group++)
    {
        const uint32_t track = g->track, size = g->size;
        if (index)
        {
            if (UNLIKELY((group & (TG_ANCHOR - 1)) == 0))
            {
                trackGroups.anchors[group / TG_ANCHOR] = (TrackAnchor){off, ix - m->index};
                last = 0;
            }
            const int32_t d = (int32_t)track - (int32_t)last;
            const uint32_t zig = ((uint32_t)d << 1) ^ (uint32_t)(d >> 31);
            if (LIKELY((zig < 15) & (size - 1 < 15))) *ix++ = (uint8_t)(zig << 4 | (size - 1)); // one byte, nearly always
            else ix = pair_put(ix, zig, size - 1);
            last = track;
        }
        const uint8_t* from = events[track];
        events[track] = from + size;
        if (UNLIKELY(off + size > paint)) paint = bar_place(off, size, (int)((index ? (track & 15) << 4 : 0) | (from[0] & 15)));
        if (size <= 16 && m->end - off >= 16) memcpy(ev + off, from, 16); // nearly all of them. the next group is written over what is too much
        else memcpy(ev + off, from, size);
        off += size;
        #ifdef ZSTD_EVENTS
        if (UNLIKELY(off >= m->evEnd))
        {
            m->off = off;
            out_flush(m);
            ev = m->ev;
        }
        #endif
    }
    if (index) m->indexN = ix - m->index;
    m->off = off;
    m->paint = paint;
    m->group = group;
    m->track = last;
}

// gives the memory of data up to upto back, from where the last call for it got to
#define RELEASE_MIN (128 * 1024) // at least this much at a time, every call is a system call
static void give_back(const uint8_t* data, int64_t* freed, int64_t upto)
{
    if (upto - *freed < RELEASE_MIN) return;
    #if defined(_WIN32) || defined(_WIN64)
    const uintptr_t pg = 4096;
    #else
    const uintptr_t pg = (uintptr_t)sysconf(_SC_PAGESIZE);
    #endif
    const uintptr_t a = ((uintptr_t)data + (uintptr_t)*freed + pg - 1) & ~(pg - 1), b = ((uintptr_t)data + (uintptr_t)upto) & ~(pg - 1);
    #if defined(_WIN32) || defined(_WIN64)
    if (b > a) DiscardVirtualMemory((void*)a, b - a); // it can be used for something else right away, and is not written to the page file
    #else
    if (b > a) madvise((void*)a, b - a, MADV_DONTNEED);
    #endif
    *freed = upto;
}

typedef struct { int64_t ev, groups; } TrackFreed;
static void track_done(const TrackScan* ts, TrackFreed* freed, const TrackPos* at)
{
    if (!ts->ev) return;
    give_back(ts->ev, &freed->ev, at->off);
    give_back(ts->groups, &freed->groups, at->p - ts->groups);
}

// ---- one chunk, a k-way merge with a heap. for few tracks with big gaps ----------------------------------------------------------
typedef struct
{
    int64_t tick;
    uint32_t track;
} MergeNode;

// ties go to the lower track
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

static MergeOut merge_heap(const TrackScan* ts, int32_t tracks, TrackFreed* freed)
{
    MergeOut m = out_start(0, 0, 0, (int64_t)bytecount);
    #ifdef ZSTD_EVENTS
    EvWriter writer = {0};
    out_open(&m, &writer);
    #endif
    MergeNode* heap = malloc(((size_t)tracks + 1) * sizeof(MergeNode));
    TrackPos* at = calloc((size_t)tracks + 1, sizeof(TrackPos)); // behind the group that is in the heap
    uint32_t* size = malloc(((size_t)tracks + 1) * sizeof(uint32_t));
    need_memory(heap && at && size, "the merge");
    int64_t n = 0;
    for (int32_t t = 0; t < tracks; t++)
        if (ts[t].groupCount > 0)
        {
            at[t].p = ts[t].groups;
            const int64_t tick = tp_next(&at[t], &size[t]);
            heap[n++] = (MergeNode){tick, (uint32_t)t};
        }
    for (int64_t i = n / 2 - 1; i >= 0; i--)
        merge_sift_down(heap, n, i);
    while (n > 0)
    {
        const uint32_t t = heap[0].track;
        if (heap[0].tick != m.tick) out_tick(&m, heap[0].tick);
        out_group(&m, t, size[t], ts[t].ev + at[t].off - size[t]);
        if ((m.group & 0xFFFF) == 0)
        {
            for (int32_t i = 0; i < tracks; i++) // what is in the heap is still needed
                if (ts[i].ev) track_done(&ts[i], &freed[i], &(TrackPos){.p = at[i].p, .off = at[i].off - size[i]});
        }
        if (at[t].n < ts[t].groupCount) heap[0].tick = tp_next(&at[t], &size[t]);
        else heap[0] = heap[--n];
        if (n > 1) merge_sift_down(heap, n, 0);
    }
    out_count(&m);
    #ifdef ZSTD_EVENTS
    out_flush(&m);
    ev_writer_free(&writer);
    #endif
    free(heap);
    free(at);
    free(size);
    return m;
}

// ---- many chunks at once, each by counting ------------------------------------------------------------------------------
// a bitmap of the ticks that have events gives each a dense rank in O(1) (popcount of the bits before it), so a chunk of so many ticks
// has a counter for each: count the groups that land on every tick, prefix sum, place them
typedef struct
{
    uint64_t* bits;
    uint32_t* before;   // set bits before every word
    int64_t words, count;
} TickSet;

static inline int64_t tick_rank(const TickSet* s, int64_t tick)
{
    return s->before[tick >> 6] + __builtin_popcountll(s->bits[tick >> 6] & ((1ull << (tick & 63)) - 1));
}

// the tick that has the given rank (r < count)
static int64_t tick_of_rank(const TickSet* s, int64_t r)
{
    int64_t lo = 0, hi = s->words - 1;
    while (lo < hi)
    {
        int64_t mid = lo + (hi - lo + 1) / 2;
        if (s->before[mid] <= r) lo = mid; else hi = mid - 1;
    }
    uint64_t x = s->bits[lo];
    for (int64_t k = r - s->before[lo]; k > 0; k--)
        x &= x - 1; // drop the lowest set bit
    return (lo << 6) + __builtin_ctzll(x);
}

typedef struct { uint64_t* bits; const TrackScan* ts; int64_t tracks, next; } MarkWork;
static void mark_ticks(void* ctx, int part, int parts)
{
    (void)part; (void)parts;
    MarkWork* w = ctx;
    uint64_t* bits = w->bits;
    for (int64_t t; (t = parallel_next(&w->next, 1)) < w->tracks;)
    {
        const uint8_t* p = w->ts[t].groups;
        int64_t tick = 0, word = 0;
        uint64_t mask = 0; // the ticks of the word. they are marked together, the other threads want the same cache line
        for (int64_t j = 0; j <= w->ts[t].groupCount; j++)
        {
            uint64_t dt, size;
            const int last = j == w->ts[t].groupCount;
            if (!last)
            {
                p = pair_get(p, &dt, &size);
                tick += (int64_t)dt;
            }
            if (last || tick >> 6 != word)
            {
                // most are already marked by another track, a plain read keeps the cache line shared
                if (mask & ~__atomic_load_n(&bits[word], __ATOMIC_RELAXED)) __atomic_fetch_or(&bits[word], mask, __ATOMIC_RELAXED);
                word = tick >> 6;
                mask = 0;
            }
            mask |= 1ull << (tick & 63);
        }
    }
}

// 0: the bitmap would be big next to the groups (very sparse, very long files), or there is no memory for it
static int tick_set(TickSet* s, const TrackScan* ts, int32_t tracks, int64_t groups)
{
    *s = (TickSet){.words = (maxTick >> 6) + 1};
    if (s->words * 8 > groups * 4) return 0;
    s->bits = calloc((size_t)s->words, sizeof(uint64_t));
    s->before = malloc((size_t)s->words * sizeof(uint32_t));
    if (s->bits && s->before)
    {
        MarkWork work = {s->bits, ts, tracks, 0};
        parallel_run(parallel_max(), mark_ticks, &work);
        for (int64_t w = 0; w < s->words; w++)
        {
            s->before[w] = (uint32_t)s->count;
            s->count += __builtin_popcountll(s->bits[w]);
        }
        if (s->count < UINT32_MAX) return 1;
    }
    free(s->bits);
    free(s->before);
    return 0;
}

#ifndef CHUNK_GROUPS
#define CHUNK_GROUPS (128 << 10) // groups per chunk, about: what a chunk works on stays in the cache
#endif

// at: where every track is at the start of the chunk, and stride further at the end of it. ranks: the ticks of the chunk
static void merge_chunk(MergeOut* m, const TrackScan* ts, int32_t tracks, const TrackPos* at, int64_t stride, int64_t groups, const TickSet* s, int64_t rank, int64_t rankEnd, int64_t firstTick)
{
    uint32_t* first = calloc((size_t)(rankEnd - rank) + 2, sizeof(uint32_t)); // of every tick, one further while they are counted and placed
    uint32_t* where = malloc((size_t)groups * sizeof(uint32_t) + 1);          // the tick of every group, in the order of the tracks
    Group* found = malloc((size_t)groups * sizeof(Group) + 1);
    Group* sorted = malloc((size_t)groups * sizeof(Group) + 1);
    const uint8_t** events = malloc((size_t)tracks * sizeof(uint8_t*));
    need_memory(first && where && found && sorted && events, "the merge");
    int64_t n = 0;
    for (int32_t t = 0; t < tracks; t++)
    {
        TrackPos p = at[t * stride];
        events[t] = ts[t].ev + p.off;
        for (const int64_t end = at[t * stride + 1].n; p.n < end; n++)
        {
            uint32_t size;
            where[n] = (uint32_t)(tick_rank(s, tp_next(&p, &size)) - rank);
            found[n] = (Group){(uint16_t)t, (uint16_t)size};
            first[where[n] + 2]++;
        }
    }
    for (int64_t r = 2; r <= rankEnd - rank; r++) first[r] += first[r - 1];
    for (int64_t i = 0; i < n; i++) sorted[first[where[i] + 1]++] = found[i];
    int64_t word = firstTick >> 6;
    uint64_t left = s->bits[word] & (~0ull << (firstTick & 63));
    for (int64_t r = 0, i = 0; r < rankEnd - rank; r++)
    {
        while (!left) left = s->bits[++word];
        out_tick(m, (word << 6) + __builtin_ctzll(left));
        left &= left - 1;
        out_groups(m, sorted + i, sorted + first[r + 1], events);
        i = first[r + 1];
    }
    out_count(m);
    #ifdef ZSTD_EVENTS
    out_flush(m);
    #endif
    free(first);
    free(where);
    free(found);
    free(sorted);
    free(events);
}

typedef struct
{
    const TrackScan* ts;
    TrackFreed* freed;
    const TickSet* s;
    const int64_t *rank, *tick; // of the start of every chunk
    TrackPos* at;               // where every track is there
    MergeOut* out;
    uint8_t* done;
    int64_t tracks, chunks, groups;
    int64_t next;
    int busy;
    int64_t below;              // all chunks below this are done, only touched by the thread that has busy
} ChunkWork;

static void find_chunks(void* ctx, int part, int parts)
{
    (void)part; (void)parts;
    ChunkWork* w = ctx;
    const int64_t chunks = w->chunks, *tick = w->tick;
    for (int64_t t; (t = parallel_next(&w->next, 1)) < w->tracks;)
    {
        TrackPos p = {.p = w->ts[t].groups};
        const int64_t count = w->ts[t].groupCount;
        for (int64_t c = 0; c <= chunks; c++)
        {
            while (p.n < count)
            {
                uint64_t dt, size;
                const uint8_t* next = pair_get(p.p, &dt, &size);
                if (p.tick + (int64_t)dt >= tick[c]) break;
                p = (TrackPos){next, p.tick + (int64_t)dt, p.off + (int64_t)size + 1, p.n + 1};
            }
            w->at[t * (chunks + 1) + c] = p;
        }
    }
}

static void do_chunks(void* ctx, int part, int parts)
{
    (void)part; (void)parts;
    ChunkWork* w = ctx;
    const int64_t chunks = w->chunks, stride = chunks + 1;
    MergeOut* out = w->out;
    #ifdef ZSTD_EVENTS
    EvWriter writer = {0};
    #endif
    for (int64_t c; (c = parallel_next(&w->next, 1)) < chunks;)
    {
        MergeOut m = out[c]; // not next to the ones of the other threads
        #ifdef ZSTD_EVENTS
        out_open(&m, &writer);
        #endif
        const int64_t count = (c + 1 < chunks ? out[c + 1].group : w->groups) - m.group;
        merge_chunk(&m, w->ts, (int32_t)w->tracks, w->at + c, stride, count, w->s, w->rank[c], w->rank[c + 1], w->tick[c]);
        m.time = realloc(m.time, (size_t)m.timeN + 1);
        m.index = realloc(m.index, (size_t)m.indexN + 1);
        out[c].time = m.time; out[c].timeN = m.timeN; out[c].timeCap = m.timeN + 1; // the others read group
        out[c].index = m.index; out[c].indexN = m.indexN;
        out[c].tick = m.tick; out[c].tickOff = m.tickOff;
        __atomic_store_n(&w->done[c], 1, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&w->busy, 1, __ATOMIC_ACQUIRE))
        {
            int64_t upto = w->below;
            while (upto < chunks && __atomic_load_n(&w->done[upto], __ATOMIC_ACQUIRE)) upto++;
            if (upto > w->below && upto < chunks)
            {
                for (int64_t t = 0; t < w->tracks; t++) track_done(&w->ts[t], &w->freed[t], &w->at[t * stride + upto]);
            }
            w->below = upto;
            __atomic_store_n(&w->busy, 0, __ATOMIC_RELEASE);
        }
    }
    #ifdef ZSTD_EVENTS
    ev_writer_free(&writer);
    #endif
}

static MergeOut* merge_chunks(const TrackScan* ts, int32_t tracks, TrackFreed* freed, int64_t groups, const TickSet* s, int64_t* chunkCount)
{
    // the table of where every track is at the start of every chunk is a limit when there are many tracks
    const int64_t chunks = MAX(1, MIN(MIN(groups / CHUNK_GROUPS, s->count / TIMING_BLOCK), (2 << 20) / tracks));
    const int64_t stride = chunks + 1;
    int64_t* rank = malloc((size_t)stride * sizeof(int64_t));
    int64_t* tick = malloc((size_t)stride * sizeof(int64_t));
    TrackPos* at = malloc((size_t)tracks * stride * sizeof(TrackPos));
    MergeOut* out = calloc((size_t)chunks, sizeof(MergeOut));
    uint8_t* done = calloc((size_t)chunks, 1);
    need_memory(rank && tick && at && out && done, "the merge");
    for (int64_t c = 0; c <= chunks; c++) // about the same number of ticks in each, and whole blocks of them
    {
        rank[c] = c < chunks ? s->count * c / chunks & ~(int64_t)(TIMING_BLOCK - 1) : s->count;
        tick[c] = c < chunks ? tick_of_rank(s, rank[c]) : maxTick + 1;
    }
    ChunkWork work = {ts, freed, s, rank, tick, at, out, done, tracks, chunks, groups, 0, 0, 0};
    parallel_run(parallel_max(), find_chunks, &work);
    int64_t group = 0, off = 0;
    for (int64_t c = 0; c < chunks; c++)
    {
        int64_t groupEnd = 0, end = 0, lastTick = -1;
        uint32_t lastTrack = 0; // of the group before the chunk, the index goes on from it
        for (int32_t t = 0; t < tracks; t++)
        {
            const TrackPos* p = &at[t * stride + c];
            if (p->n > 0 && p->tick >= lastTick) { lastTick = p->tick; lastTrack = (uint32_t)t; }
            groupEnd += at[t * stride + c + 1].n;
            end += at[t * stride + c + 1].off;
        }
        out[c] = out_start(rank[c], group, off, end);
        out[c].track = lastTrack;
        group = groupEnd;
        off = end;
    }
    work.next = 0;
    parallel_run((int)MIN(chunks, parallel_max()), do_chunks, &work);
    free(rank);
    free(tick);
    free(at);
    free(done);
    *chunkCount = chunks;
    return out;
}

typedef struct { MergeOut* out; const int64_t *timeAt, *indexAt; int64_t chunks, anchors, next; } JoinWork;
static void join_chunks(void* ctx, int part, int parts) // every one is freed as soon as it is copied
{
    (void)part; (void)parts;
    JoinWork* w = ctx;
    const MergeOut* out = w->out;
    const int64_t chunks = w->chunks, *timeAt = w->timeAt, *indexAt = w->indexAt;
    for (int64_t c; (c = parallel_next(&w->next, 1)) < chunks;)
    {
        for (int64_t b = out[c].firstBlock; b < (c + 1 < chunks ? out[c + 1].firstBlock : tmBlocks); b++)
            tmAnchorPos[b] += (uint64_t)timeAt[c];
        if (out[c].timeN) memcpy(tmStream + timeAt[c], out[c].time, (size_t)out[c].timeN);
        free(out[c].time);
        if (!keepIndex) { free(out[c].index); continue; }
        for (int64_t a = out[c].firstAnchor; a < (c + 1 < chunks ? out[c + 1].firstAnchor : w->anchors); a++)
            trackGroups.anchors[a].pos += indexAt[c];
        if (out[c].indexN) memcpy(trackGroups.data + indexAt[c], out[c].index, (size_t)out[c].indexN);
        free(out[c].index);
    }
}

// makes eventArr, the tick groups and the track index from the tracks, and frees those
static void merge_tracks(TrackScan* ts, int32_t tracks)
{
    int64_t groups = 0;
    int32_t used = 0;
    for (int32_t t = 0; t < tracks; t++)
    {
        groups += ts[t].groupCount;
        used += ts[t].groupCount > 0;
    }
    TrackFreed* freed = calloc((size_t)tracks + 1, sizeof(TrackFreed));
    TickSet set;
    const int parallel = used > 1 && tick_set(&set, ts, tracks, groups);
    // the heap merge finds out how many ticks there are, not more than there are groups. what is not touched is not used
    const int64_t entries = (parallel ? set.count : groups) + 1;
    const int64_t blocks = (entries + TIMING_BLOCK - 1) >> TIMING_BLOCK_SHIFT;
    tmAnchorTick = malloc((size_t)blocks * sizeof(int64_t));
    tmAnchorOff = malloc((size_t)blocks * sizeof(int64_t));
    tmAnchorPos = malloc((size_t)blocks * sizeof(uint64_t));
    noteAnchor = calloc((size_t)blocks, sizeof(uint64_t));
    if (keepIndex) trackGroups.anchors = malloc((size_t)(groups / TG_ANCHOR + 1) * sizeof(TrackAnchor));
    need_memory(freed && tmAnchorTick && tmAnchorOff && tmAnchorPos && noteAnchor && (trackGroups.anchors || !keepIndex), "the tick groups and the track index");

    MergeOut one, *out = &one;
    int64_t chunks = 1;
    if (parallel)
    {
        out = merge_chunks(ts, tracks, freed, groups, &set, &chunks);
        activetickcount = set.count;
        free(set.bits);
        free(set.before);
    }
    else
    {
        one = merge_heap(ts, tracks, freed);
        activetickcount = one.idx + 1;
    }
    for (int32_t t = 0; t < tracks; t++)
    {
        free(ts[t].ev);
        free(ts[t].groups);
    }
    free(freed);

    MergeOut* last = &out[chunks - 1]; // the end entry
    last->idx = activetickcount - 1;
    last->off = last->counted = (int64_t)bytecount;
    out_tick(last, INT64_MAX);
    tmBlocks = (activetickcount >> TIMING_BLOCK_SHIFT) + 1;
    tmTotalBytes = (int64_t)bytecount;

    // the chunks one after the other
    int64_t* timeAt = malloc((size_t)(chunks + 1) * sizeof(int64_t));
    int64_t* indexAt = malloc((size_t)(chunks + 1) * sizeof(int64_t));
    need_memory(timeAt && indexAt, "the merge");
    timeAt[0] = indexAt[0] = 0;
    uint64_t notes = 0;
    for (int64_t b = 0; b < blocks; b++) // from the note ons in every block to the ones before it
    {
        const uint64_t in = noteAnchor[b];
        noteAnchor[b] = notes;
        notes += in;
    }
    for (int64_t c = 0; c < chunks; c++)
    {
        timeAt[c + 1] = timeAt[c] + out[c].timeN;
        indexAt[c + 1] = indexAt[c] + out[c].indexN;
    }
    tmStreamBytes = timeAt[chunks];
    tmStream = malloc((size_t)tmStreamBytes + PAIR_MAX);
    if (keepIndex)
    {
        trackGroups.data = malloc((size_t)indexAt[chunks] + PAIR_MAX);
        trackGroups.count = groups;
        trackGroups.bytes = indexAt[chunks];
    }
    need_memory(tmStream && (trackGroups.data || !keepIndex), "the tick groups and the track index");
    const int64_t anchors = (groups + TG_ANCHOR - 1) / TG_ANCHOR;
    JoinWork work = {out, timeAt, indexAt, chunks, anchors, 0};
    parallel_run((int)MIN(chunks, parallel_max()), join_chunks, &work);
    if (out != &one) free(out);
    free(timeAt);
    free(indexAt);
}

static void free_track_index(void)
{
    free(trackGroups.data);
    free(trackGroups.anchors);
    trackGroups = (TrackGroupArr){0};
}

typedef struct { trackProperties_arr tracks; TrackScan* scans; int moretracks; } ReadWork;
static void read_tracks(void* ctx, int thread, int threads)
{
    (void)threads;
    static pthread_mutex_t turn = PTHREAD_MUTEX_INITIALIZER, sums = PTHREAD_MUTEX_INITIALIZER;
    ReadWork* w = ctx;
    for (;;)
    {
        // the next track: its header is right after the track before it. a thread that waits for its turn has no place in the
        // file, the one that has the turn may be waiting in io_want for everybody else to move on
        __atomic_store_n(&io_pos[thread].at, INT64_MAX, __ATOMIC_RELAXED);
        int32_t i = -1;
        trackProperties track = {0};
        pthread_mutex_lock(&turn);
        if (w->moretracks)
        {
            if (filePos < fileLen && trackAmount < MAX_TRACKS)
            {
                io_want(thread, (int64_t)filePos, (int64_t)filePos + 8);
                w->moretracks = IndexTrack(&w->tracks);
            }
            else
                w->moretracks = 0;
            if (w->moretracks)
            {
                i = trackAmount - 1;
                track = w->tracks.data[i];
                __atomic_store_n(&io_pos[thread].at, track.start, __ATOMIC_RELAXED);
            }
        }
        pthread_mutex_unlock(&turn);
        if (i < 0) break;
        TrackScan* ts = &w->scans[i];
        ScanTrack(filePtr + track.start, filePtr + track.start + track.length, ts, (uint32_t)i, thread);
        read_progress(ts, (uint32_t)i, track.start - 8, ts->status, (int64_t)track.length + 8, ts->notes, (Seen){ts->events, ts->bytes, ts->groupCount, ts->endtick}, 1); // 8: its header
        pthread_mutex_lock(&sums);
        eventcount += ts->events;
        bytecount += ts->bytes;
        totalnotes += ts->notes;
        if (ts->endtick > maxTick) maxTick = ts->endtick;
        pthread_mutex_unlock(&sums);
    }
}

int LoadMIDI(const char* filepath)
{
    UnloadMIDI();
    trackAmount = 0, totalnotes = 0, eventcount = 0, bytecount = 0, playednotes = 0, maxTick = 0;
    loading_says("initiating memory mapped file");
    
    if (!InitMMF(filepath)) 
        return midiloaded;
        
    VerifyHeader();
    loading_says("reading events");

    // how many tracks there are is only known at the end of the file, and looking ahead would be a seek per track. the tables
    // are of the most there can be, memory that is never touched is never used
    TrackScan* scans = calloc(MAX_TRACKS, sizeof(TrackScan));
    io_threads = parallel_max();
    io_pos = malloc((size_t)io_threads * sizeof(IoPos));
    need_memory(scans && io_pos, "the track tables");
    for (int i = 0; i < io_threads; i++)
        io_pos[i].at = INT64_MAX;
    double start = get_time();
    ReadWork work = {.scans = scans, .moretracks = 1};
    readBytes = (int64_t)filePos; // the header of the file
    readNotes = readTracks = 0;
    readEvents = readEv = readGroups = readTick = readTempos = readSysex = 0;
    progressTime = 0.0;
    new_palette();
    memset(barPieces, 0, sizeof(barPieces));
    Console_Bar(barPieces, BAR_PIECES, trackPalette);
    loading_show(filepath);
    parallel_run(io_threads, read_tracks, &work);
    print_progress(); // all of it
    free(io_pos);
    io_pos = NULL;
    munmap(filePtr, fileLen); // everything is in scans now
    filePtr = NULL;
    double end = get_time();
    counttime = end - start;
    playednotes = totalnotes;
    // exact now, whatever the threads had told of
    __atomic_store_n(&readNotes, (int64_t)totalnotes, __ATOMIC_RELAXED);

    // the meta events in the order of the tracks
    for (int32_t i = 0; i < trackAmount; i++)
    {
        TrackScan* ts = &scans[i];
        if (tempos.count == 0) // mostly there is one track that has them
        {
            TempoEvent_arr_free(&tempos);
            tempos = ts->tempos;
            ts->tempos = (TempoEvent_arr){0};
        }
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

#ifdef ZSTD_EVENTS
    if (!Events_Begin((int64_t)bytecount)) // the merge compresses them as it goes, the raw stream is never whole in memory
#endif
    {
        eventArr = calloc(bytecount + 16, 1); // spare bytes: they keep a decoder's lookahead inside the allocation
        need_memory(eventArr != NULL, "the event array");
        eventArr[bytecount] = 0x80; // the end of the last run
    }
    loading_says("merging the tracks");
    keepIndex = trackcolors;
    start = get_time();
    loading.mergeStart = start;
    mergedNotes = 0;
    __atomic_store_n(&loading.stage, LOADING_MERGE, __ATOMIC_RELEASE);
    merge_tracks(scans, trackAmount);
    Tables_Share();
    free(scans);
    mergetime = get_time() - start;
    __atomic_store_n(&loading.stage, LOADING_REST, __ATOMIC_RELEASE);
#ifdef ZSTD_EVENTS
    Events_End();
#endif
    loading_says("finalizing events and sorting metadata");
    SysExEvent sex = {.tick = INT64_MAX};
    SysExEvent_arr_push(&sysexs, sex);

    finalize_tempos();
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
    trackProperties_arr_free(&work.tracks);
    midiloaded = 1;
    retire_filename();
    owned_filename = (char*)getfilename(filepath);
    filename = owned_filename;
    Console_Bar(NULL, 0, NULL);
    Console_Status("%s", "");
    loading_show_end();
    printparsestatistics();
    return midiloaded;
}

void UnloadMIDI(void)
{
    if (!midiloaded) return;
    midiloaded = 0;
    Playback_StopAndWait(); // the playback thread reads the tables, don't free them under it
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
    noteAnchor = NULL;
    Console_Note("successfully freed midi");
}
