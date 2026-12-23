#include "parse/parser.h"
#include "playback/playback_thread.h"
#define TIMER_IMPL
#ifdef NOT_HEADLESS
    #include "render/windower.h"
#else
    #include "synth/sound.h"
#endif
#include "synth/builtin.h"
#include "playback/timer.h"
#include <stdio.h>
#include <string.h>
int main(int argc, char* argv[])
{
    char welcome[] = 
    "========== sharkmidi commit #51 ==========\n"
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
    "   ctrl+C = quit\n"
    "   ctrl+Z = pause (resume depends on your terminal's way of continuing a job)\n"
#endif
    "===========================================";
    
    puts(welcome);
    timer_calibrate();
    setbuf(stdout, NULL); // just for printf to print everytime its called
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
    LoadMIDI(argv[1]);
    int singlethread = (argc >= 3) && !strcmp(argv[2], "false")? 0 : 1;
    StartPlayback(singlethread);
    UnloadMIDI();
    Sound_Close();
    Synth_Close();
#endif
    return 0;
}
