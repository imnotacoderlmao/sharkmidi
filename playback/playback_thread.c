#include "../parse/midistorage.h"
#include "../parse/parser.h"
#include "../misc/util.h"
#include "timer.h"
#include "../synth/sound.h"
#include "../third_party/conmidi_digit_formatter.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

int64_t playednotes = 0, playednotes2 = 0, notespersec = 0;
double now = 0.0, last = 0.0, delta = 0.0, tick = 0.0;
double bpm = 120.0, tickscale = 0.0;
double laststatsupdate = 0.0, nextstatsupdate = 0.0;
volatile int paused = 0, stopping = 1;
int64_t current_clock = 0;
static atomic_int playback_running = 0;
_Atomic double playback_next_due = 0.0;
static _Atomic int64_t pending_skip = 0;
double spin_margin = DEFAULT_SPIN_US * 1e-6;
static TempoEvent* g_tempo_cursor = NULL;
static RollingAvg mnps_avg = {0};
volatile int64_t timing_idx = 0; // the tick group the playback thread is at, the stats read it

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
    last = get_time();
    bpm = 120.0;
    tick = 0.0;
    current_clock = 0;
    tickscale = (bpm * ppq) / 60.0;
    paused = 0;
    atomic_store(&pending_skip, 0);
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

static inline double clock_getTick(void)
{
    if (pending_skip)
    {
        tick = MAX(0.0, tick + (double)pending_skip);
        resync_tempo_cursor();
        pending_skip = 0;
    }
    now = get_time();
    delta = now - last;
    last = now;
    if (paused) { os_sleep_ms(1); return tick; }
    double remaining = MIN(delta, onesixtyh);
    const double advance = remaining * tickscale;
    if (g_tempo_cursor->tick - tick > advance)
    {
        tick += advance;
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
    return tick;
}

void clock_skip(double ticks)
{
    atomic_fetch_add(&pending_skip, (int64_t)ticks);
}

void clock_pause(void)
{
    if(!paused)
    {
        clock_getTick();
        paused = 1;
        AllNotesOFF();
    }
    else 
    {
        last = get_time();
        paused = 0;
    }
}
double sdt = 0.0;
#ifndef DEDICATED_STATS_THREAD
void update_playback_stats(double sdt)
{   
    laststatsupdate = get_time();

    playednotes = Notes_Before(timing_idx);
    int64_t delta_notes = playednotes - playednotes2;
    playednotes2 = playednotes;
    
    notespersec = rolling_avg_update(&mnps_avg, (double)delta_notes / sdt, sdt);

    printf("tick: %s / %s | notes: %s / %s (%s/s) | bpm: %.2lf | midi thread: %10s fps",
        AddCommas(current_clock), AddCommas(maxTick), AddCommas(playednotes), AddCommas(totalnotes),
        AddCommas(notespersec), bpm, AddCommas(1 / delta));
    if (voicefetching)
        printf(" | %s voices", AddCommas(KDMAPI_GetVoiceCount()));
    fputs("    \r", stdout);
}
#else
void stats_thread()
{   
    while (!stopping)
    {
        if (current_clock > maxTick) 
            stopping = 1;
        playednotes = Notes_Before(timing_idx);
        int64_t delta_notes = playednotes - playednotes2;
        playednotes2 = playednotes;
        
        notespersec = rolling_avg_update(&mnps_avg, (double)delta_notes / onesixtyh, onesixtyh);
        
        printf("tick: %s / %s | notes: %s / %s (%s/s) | bpm: %.2lf | midi thread: %10s fps",
            AddCommas(current_clock), AddCommas(maxTick), AddCommas(playednotes), AddCommas(totalnotes),
            AddCommas(notespersec), bpm, AddCommas(1 / delta));
        if (voicefetching)
            printf(" | %s voices", AddCommas(KDMAPI_GetVoiceCount()));
        fputs("    \r", stdout);
        os_sleep_ms(16);
    }
}
THREAD_FN(stats_thread_entry) { stats_thread(); THREAD_DONE; }
#endif

void SubmitSysEx(SysExEvent sysex)
{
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
            printf("sysex prepare,send,unprepare returned (%d,%d,%d)\n", prepare, send, unprepare);
    #else
        uint32_t send = KDMAPI_SendDirectLongData(sysex.message, sysex.size);
        if (send != 0)
            printf("sysex send returned (%d)\n", send);
    #endif
}

void Playback_StopAndWait(void)
{
    stopping = 1;
    while (atomic_load(&playback_running))
        os_sleep_ms(1);
}

void StartPlayback(int singlethread)
{
    if (!midiloaded)
    {
        puts("no midi loaded!!!!!!!");
        return;
    }
    if (!issynthinitiated) { puts("no synth initiated!!!!!!!"); return; }
    if (atomic_exchange(&playback_running, 1))
        return;
    stopping = 0, playednotes = 0, playednotes2 = 0;
    EvReader reader = {0};
#ifdef ZSTD_EVENTS
    reader.winBlocks = 2; // a refill is a stall of the thread that keeps time, so it reads little at a time
#endif
#ifdef DEDICATED_STATS_THREAD
    spawn_thread(stats_thread_entry, NULL);
#endif
    TimingCursor timing; // the group that is due next
    Timing_Seek(&timing, 0);
    timing_idx = 0;
    g_tempo_cursor = tempoArr;
    SysExEvent* sysex = sysexArr;
    int64_t played = 0;
    clock_start();
    os_timer_init();
    if (getenv("SHARKMIDI_SPIN_US"))
        spin_margin = atof(getenv("SHARKMIDI_SPIN_US")) * 1e-6;
    if (!singlethread && !audiothread_entry())
        singlethread = 1;
    TimingCursor second = timing; // the group after the first
    if (activetickcount > 0) Timing_Next(&second);
    if (activetickcount > 0 && second.tick > (tickscale * 5))
    {
        tick = second.tick - ppq;
        resync_tempo_cursor();
    }
    while(!stopping)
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
            const int64_t due = timing.tick;
            Timing_Next(&timing);
            int64_t count = timing.off;
            const uint8_t* eventptr = ev_base(&reader, played, count);
            if (!singlethread)
                Sound_Send(eventptr + played, eventptr + count);
            else
                EV_RUNS(eventptr + played, eventptr + count, st, third, key, const uint32_t head = st | (third << 16);, KDMAPI_SendDirectData(head | (key << 8)););
            played = count;
            current_clock = due;
            timing_idx = timing.idx;
        }
        while (sysex->tick <= clock)
        {
            SubmitSysEx(*sysex);
            sysex++;
        }
        current_clock = clock;
#ifndef NOT_HEADLESS
        if((sdt = (now - laststatsupdate)) >= onesixtyh) // this is cursed, i dont like this syntax - Copy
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
    clock_start();
    AllNotesOFF();
    uint8_t rolandreset[] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7};
    SubmitSysEx((SysExEvent){0, 11, rolandreset});    
    notespersec = 0, notespersec = 0, playednotes = 0, playednotes2 = 0;
    puts("\nPlayback finished...");
    ev_reader_free(&reader);
    rolling_avg_clear(&mnps_avg);
    atomic_store(&playback_running, 0);
}
