#include "misc/console.h"
#define TIMER_SAY(...) Console_Note(__VA_ARGS__)
#include "parse/parser.h"
#include "playback/playback_thread.h"
#define TIMER_IMPL
#ifdef NOT_HEADLESS
    #include "render/windower.h"
#else
    #include "synth/sound.h"
    #include "misc/util.h"
#endif
#include "synth/builtin.h"
#include "playback/timer.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#if defined(_WIN32) || defined(_WIN64)
#ifdef NOT_HEADLESS
// the drivers look for these in the program: a laptop with two gpus is to use the fast one
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
#endif

// a program whose window is covered or minimized gets slow cores and coarse timers on Windows 11, but this one goes on playing
static void full_speed(void)
{
    PROCESS_POWER_THROTTLING_STATE state = { PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0 };
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)); // before Windows 10 1709 it only fails
    #ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
        #define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
    #endif
    state.ControlMask |= PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION; // only Windows 11 knows it, the others refuse both then
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}
#endif
#ifndef NOT_HEADLESS
// ---- the keys, the same as in the window where there is something to do for them ----
static volatile int playing, done;

static void remove_font(void)
{
    if (!Synth_Fonts()) return;
    if (Synth_Fonts() == 1 && !issynthinitiated && !Sound_Init(singlethread))
    {
        Console_Warn("without this soundfont there is nothing left to play with, so it stays");
        return;
    }
    if (!Synth_RemoveFont()) Console_NoteAs("soundfonts", "no soundfonts left, KDMAPI plays again");
}

THREAD_FN(key_thread_entry)
{
    (void)arg;
    for (int key; (key = Console_Key(250)) >= 0 && !done;)
    {
        if (key == KEY_ESCAPE)
        {
            if (!playing) exit(0); // it is still loading
            stopping = 1;
        }
        if (!playing) continue;
        switch (key)
        {
            case ' ': clock_pause(); break;
            case KEY_RIGHT: clock_skip(tickscale); break;
            case KEY_LEFT: clock_skip(-tickscale); break;
            case KEY_UP: clock_skip(10 * tickscale); break;
            case KEY_DOWN: clock_skip(-10 * tickscale); break;
            case 'r': clock_skip(-(double)current_clock - 1.0); break;
            case 'q':
                Synth_ReadConfig();
                if (Synth_Active()) Synth_Reset();
                else Sound_Init(singlethread);
                break;
            case 'f': remove_font(); break;
            case 'l': Sound_ToggleLimit(); break;
            case '[': case ']':
                if (Synth_Active()) Console_NoteAs("layers", "up to %d voices per key", Synth_SetLayers(key == ']' ? Synth_Layers() * 2 : Synth_Layers() / 2));
                break;
        }
    }
    THREAD_DONE;
}
#endif

int main(int argc, char* argv[])
{
    char welcome[] = 
    "========== sharkmidi commit forgot ==========\n"
#ifdef USE_TSC_CLOCK
    "you are using a build of sharkmidi that uses __rdtsc() for time fetches. playback might drift a little.\n"
#endif
#ifdef ZSTD_EVENTS
    "zstd compression enabled in this build, playback and render might be slower, but memory usage is also a lot lower\n"
#endif
#ifndef NOT_HEADLESS
    "you are using a build of sharkmidi thats headless, hopefully for people that run in pentium 3's\n"
    "optionally, you could also enabled buffered sends here, like:\n"
    "   ./sharkmidi (midi file directory) (single threaded playback bool) (soundfonts)\n"
#else
    "optionally, you could add a file path after the executable for the it to load a midi immediately, like:\n"
    "   ./sharkmidi (single threaded playback bool) (midi file directory) (soundfonts)\n"
#endif
#ifdef BUILTIN_SYNTH
    "with soundfonts (.sf2, .sfz) the builtin synth plays instead of KDMAPI. of several the first one that has an instrument plays it\n"
    "they can also be in sharksynth.conf, see the readme\n"
    #ifdef NOT_HEADLESS
    "you can also drag and drop them to the window like midis, that adds them in front of the others\n"
    #endif
#endif
    "controls are:\n"   
#ifdef NOT_HEADLESS
    "   up = zoom in, down = zoom out\n"
    "   right = seek fwd, left = seek back\n"
    "   space = start/pause playback\n"
    "   r = reset playback\n"
    "   b = toggle buffered sending\n"
    "   l = toggle the limit of notes per key, off: all of them go to the synth\n"
    "   u = unload midi\n"
    "   s = music sheet style\n"
    "   d = dynamic scroll speed\n"
    "   t = note transparency linear to velocity\n"
    "   g = toggle note glow\n"
    "   c = track colors (applies on next load)\n"
    "   v = toggle fps cap\n"
    "   q = reinitialize synth\n"
    #ifdef BUILTIN_SYNTH
    "   f = unload the soundfont that was added last\n"
    "   [ ] = less/more voices per key (soundfonts only)\n"
    #endif
    "   p = pitchbend visualization\n"
    "   esc = quit\n"
#else
    "   space = pause playback\n"
    "   right = seek fwd, left = seek back (up and down: 10 seconds)\n"
    "   r = from the start again\n"
    "   l = toggle the limit of notes per key, off: all of them go to the synth\n"
    "   q = reinitialize synth\n"
    #ifdef BUILTIN_SYNTH
    "   f = unload the soundfont that was added last\n"
    "   [ ] = less/more voices per key (soundfonts only)\n"
    #endif
    "   esc or ctrl+C = quit\n"
    "   ctrl+Z = suspend (resume depends on your terminal's way of continuing a job)\n"
#endif
    "===========================================";
    
#if defined(_WIN32) || defined(_WIN64)
    full_speed();
#endif
    puts(welcome);
    setbuf(stdout, NULL); // just for printf to print everytime its called
    Console_Init();
    timer_calibrate();
    Synth_Init(argv + 3, argc - 3);
#ifdef NOT_HEADLESS
    if (!Window_Init())
        return 1;
    Window_Run((argc >= 3)? argv[2] : NULL); // argv[2] only exists when argc >= 3
    Window_Shutdown();
    Synth_Close();
#else
    if (argc < 2) { puts("headless mode, please input a file after the executable!"); return 0; }
    if (!Synth_Active()) Sound_Init(singlethread);
    spawn_thread(key_thread_entry, NULL);
    LoadMIDI(argv[1]);
    int singlethread = (argc >= 3) && !strcmp(argv[2], "false")? 0 : 1;
    playing = 1;
    StartPlayback(singlethread);
    done = 1;
    UnloadMIDI();
    Sound_Close();
    Synth_Close();
#endif
    return 0;
}
