#include "../parse/midistorage.h"
#include "../parse/parser.h"
#include "../misc/util.h"
#include "../misc/console.h"
#include "timer.h"
#include "../synth/sound.h"
#include "../synth/builtin.h"
#include "../third_party/conmidi_digit_formatter.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

int64_t playednotes = 0, playednotes2 = 0, notespersec = 0;
double now = 0.0, last = 0.0, delta = 0.0, tick = 0.0;
double bpm = 120.0, tickscale = 0.0;
double laststatsupdate = 0.0;
volatile int paused = 0, stopping = 1;
int64_t current_clock = 0;
static atomic_int playback_running = 0;
_Atomic double playback_next_due = 0.0;
static _Atomic int64_t pending_skip = 0;
double spin_margin = DEFAULT_SPIN_US * 1e-6;
static TempoEvent* g_tempo_cursor = NULL;
static RollingAvg mnps_avg = {0};
volatile int64_t timing_idx = 0; // the tick group the playback thread is at, the stats read it

// ---- the clock for the screen ---------------------------------------------------------------------------------------------
// the thread sleeps between the notes and its clock stands still meanwhile, which makes a scroll that goes by it uneven. but
// until the next tempo event the tick is a straight line over time. that line is written down when it changes (tempo, seek,
// pause, a stall), not every time around the loop, and whoever draws works out where on it a frame is
static struct { _Atomic double time, tick, scale, end; } line; // end: the tick of the next tempo event, the line ends there
static atomic_uint lineSeq;  // odd while it is written. only the playback thread writes
static int lineMoved;        // the line is not right anymore
static _Atomic int64_t unsent; // the first tick whose events are not sent yet. the screen does not go past it, so what it shows is
                               // where playback really is: when a pile of events takes long the picture goes on as they are sent
#define PUT(to, v) atomic_store_explicit(&(to), (v), memory_order_relaxed)
#define GET(from) atomic_load_explicit(&(from), memory_order_relaxed)

static void line_put(double scale, double end)
{
    const unsigned seq = GET(lineSeq);
    PUT(lineSeq, seq + 1);
    atomic_thread_fence(memory_order_release);
    PUT(line.time, now);
    PUT(line.tick, tick);
    PUT(line.scale, scale);
    PUT(line.end, end);
    atomic_store_explicit(&lineSeq, seq + 2, memory_order_release);
    lineMoved = 0;
}

double clock_visual(void)
{
    double time, from, scale, end, looked;
    unsigned seq;
    __atomic_load(&last, &looked, __ATOMIC_ACQUIRE); // before the line: it is stored after it
    do {
        seq = atomic_load_explicit(&lineSeq, memory_order_acquire);
        time = GET(line.time);
        from = GET(line.tick);
        scale = GET(line.scale);
        end = GET(line.end);
        atomic_thread_fence(memory_order_acquire);
    } while ((seq & 1) || seq != GET(lineSeq));
    if (scale == 0.0) return from;
    // when the playback thread hangs its clock goes on by onesixtyh at most, so this one waits there too
    const double t = MIN(get_time(), looked + onesixtyh) - time;
    return MIN(MIN(from + MAX(t, 0.0) * scale, end), (double)GET(unsent));
}

static void wait_for_next_tick(int64_t due)
{
    double ticks_to_due = (double)due - tick;
    if (ticks_to_due < spin_margin * tickscale)
    {
        static int64_t published = -1; // the moment the next group is due, handed to the audio thread once per group, not once per spin
        if (due != published)
        {
            atomic_store_explicit(&playback_next_due, last + ticks_to_due / tickscale, memory_order_relaxed);
            published = due;
        }
        return;
    }

    double dt = ticks_to_due / tickscale;
    if (g_tempo_cursor->tick > tick)
    {
        double to_tempo = (g_tempo_cursor->tick - tick) / tickscale;
        if (to_tempo < dt)
            dt = to_tempo;
    }
    if (dt > MAX_SLEEP_US * 1e-6) 
        dt = MAX_SLEEP_US * 1e-6;
    atomic_store_explicit(&playback_next_due, last + dt, memory_order_relaxed);
    double wake = last + dt - spin_margin;
    if (wake - get_time() > 0.0)
        os_sleep_until(wake);
    else
        os_cpu_relax();
}

void clock_start(void)
{
    now = get_time();
    bpm = 120.0;
    tick = 0.0;
    current_clock = 0;
    tickscale = (bpm * ppq) / 60.0;
    paused = 0;
    atomic_store(&pending_skip, 0);
    PUT(unsent, INT64_MAX);
    line_put(0.0, 0.0);
    __atomic_store(&last, &now, __ATOMIC_RELEASE); // after the line, clock_visual counts on that
    lineMoved = 1; // it stands until the first look at the clock
}

void SetBPM(int32_t microsec)
{
    bpm = 60000000.0 / microsec;
    tickscale = (bpm * ppq) / 60.0;
}

static void resync_tempo_cursor(void)
{
    while (g_tempo_cursor > tempoArr && g_tempo_cursor->tick > tick)
        g_tempo_cursor--;
    if (g_tempo_cursor->tick > tick)
        SetBPM(500000);
    while (g_tempo_cursor->tick <= tick)
    {
        SetBPM(g_tempo_cursor->microsec);
        g_tempo_cursor++;
    }
}

// tick, brought to now
static inline double clock_advance(void)
{
    if (pending_skip)
    {
        tick = MAX(0.0, tick + (double)pending_skip);
        resync_tempo_cursor();
        pending_skip = 0;
        lineMoved = 1;
    }
    now = get_time();
    delta = now - last;
    static int waspaused;
    const int stop = paused, stopped = waspaused;
    waspaused = stop;
    if (stop && stopped)
    {
        if (lineMoved) line_put(0.0, 0.0);
        os_sleep_ms(1);
        return tick;
    }
    if (UNLIKELY(stop != stopped || delta > onesixtyh)) lineMoved = 1; // when it stops the time up to now still counts, it was on the screen
    double remaining = MIN(delta, onesixtyh);
    const double advance = remaining * tickscale;
    if (g_tempo_cursor->tick - tick > advance)
    {
        tick += advance;
        if (UNLIKELY(lineMoved)) line_put(stop ? 0.0 : tickscale, (double)g_tempo_cursor->tick);
        return tick;
    }
    while (remaining > 0.0)
    {
        double ticks_to_next_tempo = g_tempo_cursor->tick - tick;
        double time_to_next_tempo = ticks_to_next_tempo / tickscale;
        if (time_to_next_tempo > remaining)
        {
            tick += remaining * tickscale;
            break;
        }
        if (ticks_to_next_tempo > 0.0)
            tick = g_tempo_cursor->tick;
        remaining -= time_to_next_tempo;
        SetBPM(g_tempo_cursor->microsec);
        g_tempo_cursor++;
    }
    line_put(stop ? 0.0 : tickscale, (double)g_tempo_cursor->tick);
    return tick;
}

static inline double clock_getTick(void)
{
    const double t = clock_advance();
    __atomic_store(&last, &now, __ATOMIC_RELEASE);
    return t;
}

void clock_skip(double ticks)
{
    atomic_fetch_add(&pending_skip, (int64_t)ticks);
}

void clock_pause(void)
{
    paused = !paused; // the playback thread sees it within MAX_SLEEP_US
    if (paused) AllNotesOFF();
}

void update_playback_stats(double sdt)
{   
    laststatsupdate = get_time();

    playednotes = Notes_Before(timing_idx);
    int64_t delta_notes = playednotes - playednotes2;
    playednotes2 = playednotes;
    
    notespersec = rolling_avg_update(&mnps_avg, (double)delta_notes / sdt, sdt);

    #define SEP C_DIM " | " C_END
    char synth[192] = "";
    if (Synth_Active()) // the playback thread only follows it, once a millisecond: how fast that is says nothing
    {
        const float load = Synth_Load();
        const int stamped = Synth_Stamped(), real = MAX(Synth_Voices() - stamped, 0);
        char kinds[80] = "voices";
        if (stamped) snprintf(kinds, sizeof(kinds), "\"voices\" (%s real, %s stamped)", AddCommas(real), AddCommas(stamped));
        snprintf(synth, sizeof(synth), SEP "%s %s" SEP "%s%.1f%%" C_END " load", AddCommas(real + stamped), kinds, load < 50.0f ? C_GREEN : load < 80.0f ? C_YELLOW : C_RED, load);
    }
    else
    {
        const int size = snprintf(synth, sizeof(synth), SEP "midi thread: %10s fps", AddCommas(1 / delta));
        if (voicefetching) snprintf(synth + size, sizeof(synth) - (size_t)size, SEP "%s voices", AddCommas(KDMAPI_GetVoiceCount()));
    }
    Console_Status("%stick: %s / %s" SEP "notes: %s / %s (" C_CYAN "%s/s" C_END ")\nbpm: %.2lf%s", paused ? C_YELLOW "paused" C_END SEP : "",
        AddCommas(current_clock), AddCommas(maxTick), AddCommas(playednotes), AddCommas(totalnotes),
        AddCommas(notespersec), bpm, synth);
}

#ifdef DEDICATED_STATS_THREAD
THREAD_FN(stats_thread_entry)
{
    (void)arg;
    while (!stopping)
    {
        if (current_clock > maxTick)
            stopping = 1;
        update_playback_stats(onesixtyh);
        os_sleep_ms(16);
    }
    THREAD_DONE;
}
#endif

void SubmitSysEx(SysExEvent sysex)
{
    if (!issynthinitiated) return;
    #if defined(_WIN32) || defined(_WIN64)
        MIDIHDR header = 
        {
            sysex.message,
            (uint32_t)sysex.size,
            (uint32_t)sysex.size,
            0
        };
        uint32_t size = (uint32_t)sizeof(MIDIHDR);
        uint32_t send = 255, unprepare = 255;
        uint32_t prepare = KDMAPI_PrepareLongData(&header, size);
        if (prepare == 0)
        {
            send = KDMAPI_SendDirectLongData(&header, size);
            while ((unprepare = KDMAPI_UnprepareLongData(&header, size)) == 65 && send == 0)
                os_sleep_ms(1);
        }
        if (prepare != 0 || send != 0 || unprepare != 0)
            Console_Warn("sysex prepare,send,unprepare returned (%d,%d,%d)\n", prepare, send, unprepare);
    #else
        uint32_t send = KDMAPI_SendDirectLongData(sysex.message, sysex.size);
        if (send != 0)
            Console_Warn("sysex send returned (%d)\n", send);
    #endif
}

void Playback_StopAndWait(void)
{
    stopping = 1;
    while (atomic_load(&playback_running))
        os_sleep_ms(1);
}

// about as much as is sent at once. straight to the synth nothing is won by a big piece, and the screen gets to know after each
#define SEND_BYTES (RINGBUFFER_SIZE / 8)
#define SEND_BYTES_DIRECT 1024

// the tick to start at: a long silence after the first group is skipped
static double first_tick(void)
{
    if (activetickcount <= 0) return 0.0;
    TimingCursor second;
    Timing_Seek(&second, 1);
    return second.tick > (tickscale * 5) && second.tick != INT64_MAX ? (double)(second.tick - ppq) : 0.0;
}

// sends the events to KDMAPI when they are due, from tick `from` on (-1: the start) until it is told to stop or the builtin synth takes over
static void play_kdmapi(int singlethread, int64_t from)
{
    const int keep = from >= 0 && paused;
    EvReader reader = {0};
#ifdef ZSTD_EVENTS
    reader.winBlocks = 2; // a refill is a stall of the thread that keeps time, so it reads little at a time
#endif
    TimingCursor timing; // the group that is due next
    Timing_Seek(&timing, 0);
    timing_idx = 0;
    g_tempo_cursor = tempoArr;
    SysExEvent* sysex = sysexArr;
    int64_t played = 0;
    clock_start();
    paused = keep;
    if (getenv("SHARKMIDI_SPIN_US"))
        spin_margin = atof(getenv("SHARKMIDI_SPIN_US")) * 1e-6;
    if (!singlethread && !audiothread_entry())
        singlethread = 1;
    tick = from < 0 ? first_tick() : (double)from;
    resync_tempo_cursor();
    if (from > 0)
    {
        current_clock = from;
        Timing_Seek(&timing, Timing_FindTick(from));
        timing_idx = timing.idx;
        played = timing.off;
        while (sysex->tick < from) sysex++;
    }
    const int64_t piece = singlethread ? SEND_BYTES_DIRECT : SEND_BYTES;
    while(!stopping && !Synth_Active())
    {
        int64_t clock = (int64_t)clock_getTick();
        if (clock < current_clock)
        {
            int64_t back = Timing_FindTick(clock + 1) - 1; // the last group at or before the clock
            Timing_Seek(&timing, back > 0 ? back : 0);
            timing_idx = timing.idx;
            played = timing.off;
            while (sysex > sysexArr && sysex->tick > clock)
                sysex--;
            if (!singlethread)
                Sound_Flush();
        }
        while (timing.tick <= clock)
        {
            // all that is due goes out as one piece, in some files thousands of ticks are due every time
            do {
                const int64_t block = (timing.idx >> TIMING_BLOCK_SHIFT) + 1;
                if (block < tmBlocks && tmAnchorTick[block] <= clock && tmAnchorOff[block] - played <= piece)
                    Timing_Seek(&timing, block << TIMING_BLOCK_SHIFT);
                else
                    Timing_Next(&timing);
            } while (timing.tick <= clock && timing.off - played < piece);
            const int64_t count = timing.off;
            const uint8_t* eventptr = ev_base(&reader, played, count);
            if (!singlethread)
                Sound_Send(eventptr + played, eventptr + count);
            else
                EV_RUNS(eventptr + played, eventptr + count, st, third, key, const uint32_t head = st | (third << 16);, KDMAPI_SendDirectData(head | (key << 8)););
            played = count;
            timing_idx = timing.idx;
            PUT(unsent, timing.tick);
            current_clock = MIN(timing.tick, clock);
        }
        while (sysex->tick <= clock)
        {
            SubmitSysEx(*sysex);
            sysex++;
        }
        current_clock = clock;
#ifndef NOT_HEADLESS
        const double sdt = now - laststatsupdate;
        if (sdt >= onesixtyh)
            update_playback_stats(sdt);
        if (clock > maxTick) 
            stopping = 1;
#endif
        int64_t next = MIN(timing.tick, sysex->tick);
        if (clock < next)
            wait_for_next_tick(next);
    }
    if (!singlethread)
        audiothread_join();
    AllNotesOFF();
    ev_reader_free(&reader);
}

// the builtin synth reads the events by itself and says where it is, the clock goes by that
static void play_builtin(int64_t from)
{
    const int keep = from >= 0 && paused;
    TimingCursor timing;
    g_tempo_cursor = tempoArr;
    clock_start();
    paused = keep;
    Synth_OpenMidi();
    tick = from < 0 ? first_tick() : (double)from;
    if (from < 0 && Notes_Before(1) > 0) tick = 0.0; // it does not play what is before the start
    double start = tick;
    unsigned play = Synth_Play((int64_t)start);
    Synth_Pause(keep);
    int waspaused = keep, sought = 1;
    while (!stopping && Synth_Active())
    {
        const int64_t skip = atomic_exchange(&pending_skip, 0);
        if (skip)
        {
            start = tick = MIN(MAX(0.0, tick + (double)skip), (double)maxTick);
            play = Synth_Play((int64_t)start);
            sought = 1;
        }
        if (paused != waspaused)
            Synth_Pause(waspaused = paused);
        now = get_time();
        delta = now - last;
        double heard;
        const int state = Synth_Position(play, &heard);
        if (state && heard > start) tick = heard; // until something is heard it stands where it starts
        resync_tempo_cursor();
        line_put(state == 2 ? tickscale : 0.0, (double)g_tempo_cursor->tick);
        __atomic_store(&last, &now, __ATOMIC_RELEASE);
        const int64_t clock = (int64_t)tick;
        if (sought)
            Timing_Seek(&timing, Timing_FindTick(clock));
        sought = 0;
        while (timing.tick <= clock)
        {
            const int64_t block = (timing.idx >> TIMING_BLOCK_SHIFT) + 1;
            if (block < tmBlocks && tmAnchorTick[block] <= clock)
                Timing_Seek(&timing, block << TIMING_BLOCK_SHIFT);
            else
                Timing_Next(&timing);
        }
        timing_idx = timing.idx;
        current_clock = clock;
#ifndef NOT_HEADLESS
        const double sdt = now - laststatsupdate;
        if (sdt >= onesixtyh)
            update_playback_stats(sdt);
        if (clock > maxTick)
            stopping = 1;
#endif
        os_sleep_ms(1);
    }
    Synth_Stop();
}

void StartPlayback(int singlethread)
{
    if (!midiloaded)
    {
        Console_Warn("no midi loaded!!!!!!!");
        return;
    }
    if (!issynthinitiated && !Synth_Active()) { Console_Warn("no synth initiated!!!!!!!"); return; }
    if (atomic_exchange(&playback_running, 1))
        return;
    stopping = 0, playednotes = 0, playednotes2 = 0;
#ifdef DEDICATED_STATS_THREAD
    spawn_thread(stats_thread_entry, NULL);
#endif
    os_timer_init();
    int64_t from = -1;
    while (!stopping) // soundfonts can be loaded and unloaded in the middle of it, then the other synth goes on
    {
        if (Synth_Active()) play_builtin(from);
        else if (issynthinitiated) play_kdmapi(singlethread, from);
        else break;
        from = current_clock;
    }
    stopping = 1;
    clock_start();
    uint8_t rolandreset[] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7};
    SubmitSysEx((SysExEvent){0, 11, rolandreset});    
    notespersec = 0, playednotes = 0, playednotes2 = 0;
    Console_Status("%s", "");
    Console_Note("Playback finished...");
    rolling_avg_clear(&mnps_avg);
    atomic_store(&playback_running, 0);
}
