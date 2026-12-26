#include "windower.h"
#include "renderer.h"
#include "../parse/midistorage.h"
#include "../playback/playback_thread.h"
#include "../playback/timer.h"
#include "../misc/util.h"
#include "../misc/console.h"
#include "../parse/parser.h"
#include "../synth/sound.h"
#include "../synth/builtin.h"
#include "../third_party/conmidi_digit_formatter.h"
#include "text_renderer.h"
#include <GLFW/glfw3.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int dynascroll = 0, uivisible = 1, PAD = 20;;
double scrollfactor = 1.0;
typedef struct
{
    int count;
    const char** filedirs;
} playlist_t;

static volatile int quitting = 0; // the window is gone, a playlist or drop that is still going on must not touch anything anymore

// one file at a time: another one can be dropped while the last one is still loading
static int load_midi(const char* file)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    Renderer_ResetForUnload(); // no frame until all of the new file is there, LoadMIDI frees the old one and says it is done before the renderer is
    const int ok = !quitting && LoadMIDI(file) && !quitting;
    if (ok) Renderer_InitForMIDI();
    pthread_mutex_unlock(&lock);
    return ok;
}

static void run_playlist(playlist_t* playlist)
{
    int playlist_cnt = playlist->count;
    const char** files = playlist->filedirs;
    for (int i = 0; i < playlist_cnt; i++)
    {
        if (quitting) return;
        if (load_midi(files[i]))
        {
            Console_Note("%d/%d files played, %s is up next\n", i + 1, playlist_cnt, files[i]);
            StartPlayback(singlethread);
            if (quitting) return; // Window_Shutdown unloads it
            Renderer_ResetForUnload();
            UnloadMIDI();
        }
    }
    for (int i = 0; i < playlist_cnt; i++)
        free((void*)files[i]);
    free(files);
    free(playlist);
}

static void run_load(char* filepath)
{
    load_midi(filepath);
    free(filepath);
}

static void ensure_synth(void)
{
    if (!issynthinitiated && !Synth_Active())
        Sound_Init(singlethread);
}

// every change of the soundfonts has a thread of its own, but they are done in the order they were asked for: that decides which one plays an instrument
static pthread_mutex_t fontLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fontDone = PTHREAD_COND_INITIALIZER;
static unsigned fontTurns, fontTurn; // given out by the window's thread, and the one that may go

static void font_begin(unsigned turn)
{
    pthread_mutex_lock(&fontLock);
    while (fontTurn != turn) pthread_cond_wait(&fontDone, &fontLock);
    pthread_mutex_unlock(&fontLock);
}

static void font_end(void)
{
    pthread_mutex_lock(&fontLock);
    fontTurn++;
    pthread_cond_broadcast(&fontDone);
    pthread_mutex_unlock(&fontLock);
}

static void run_remove_font(unsigned turn)
{
    font_begin(turn);
    if (!quitting && Synth_Fonts())
    {
        if (Synth_Fonts() == 1 && !stopping && !issynthinitiated) Sound_Init(singlethread); // it goes on with that one
        if (!Synth_RemoveFont()) Console_NoteAs("soundfonts", "no soundfonts left, KDMAPI plays again");
    }
    font_end();
}

// what was dropped: the soundfonts first, then the midis
typedef struct { playlist_t fonts, midis; unsigned turn; } drop_t;

static void run_drop(drop_t* drop)
{
    if (drop->fonts.count)
    {
        font_begin(drop->turn);
        if (!quitting) Synth_AddFonts((char* const*)drop->fonts.filedirs, drop->fonts.count);
        font_end();
    }
    for (int i = 0; i < drop->fonts.count; i++)
        free((void*)drop->fonts.filedirs[i]);
    free(drop->fonts.filedirs);
    if (drop->midis.count > 1)
    {
        ensure_synth();
        playlist_t* playlist = malloc(sizeof(playlist_t));
        *playlist = drop->midis;
        run_playlist(playlist);
    }
    else
    {
        if (drop->midis.count)
            run_load((char*)drop->midis.filedirs[0]);
        free(drop->midis.filedirs);
    }
    free(drop);
}

// the file from the command line, which starts right away
static void run_first(const char* filepath)
{
    if (!load_midi(filepath)) return;
    ensure_synth();
    if (!quitting) StartPlayback(singlethread);
}

THREAD_FN(first_thread_entry) { run_first((const char*)arg); THREAD_DONE; }
THREAD_FN(playback_thread_entry) { StartPlayback((int)(intptr_t)arg); THREAD_DONE; }
THREAD_FN(remove_font_thread_entry) { run_remove_font((unsigned)(uintptr_t)arg); THREAD_DONE; }
THREAD_FN(drop_thread_entry) { run_drop((drop_t*)arg); THREAD_DONE; }

static void spawn_playback_thread(int singlethread) { spawn_thread(playback_thread_entry, (void*)(intptr_t)singlethread); }

static GLFWwindow* win;

static void glfw_error_callback(int code, const char* desc)
{
    Console_Warn("GLFW error %d: %s", code, desc);
}

double delta_time = 0.0, last_time = 0.0, fps = 0.0;
int vsync = 1;

static void key_callback(GLFWwindow* w, int key, int scancode, int action, int mods)
{
    if (action == GLFW_PRESS)
    {
        if (key == GLFW_KEY_ESCAPE)
            glfwSetWindowShouldClose(w, GLFW_TRUE);
        if (key == GLFW_KEY_SPACE)
        {
            if (stopping)
            {
                ensure_synth();
                spawn_playback_thread(singlethread);
            }
            else
                clock_pause();
        }
        if (key == GLFW_KEY_U)
        {
            stopping = 1;    
            Renderer_ResetForUnload();
            UnloadMIDI();
        }
        if (key == GLFW_KEY_H)
        {
            uivisible = !uivisible;
            PAD = uivisible? 20 : 0;
        }
        if (key == GLFW_KEY_T)
        {
            EnableTransparency = !EnableTransparency;
            EnableTransparency? glEnable(GL_BLEND) : glDisable(GL_BLEND);
        }
        if (key == GLFW_KEY_C)
        {
            trackcolors = !trackcolors;
            Console_NoteAs("track coloring", "track coloring is %s on next load", trackcolors ? C_GREEN "TRUE" C_END : C_RED "FALSE" C_END);
        }
        if (key == GLFW_KEY_D)
        {
            dynascroll = !dynascroll;
            if (dynascroll) 
            {
                stationarynotes = 0;
                scrollfactor = MAX((int)(WindowTicks / tickscale), 1);
            }
        }
        if (key == GLFW_KEY_S)
        {
            stationarynotes = !stationarynotes;
            if (stationarynotes) 
            {
                dynascroll = 0;
                int64_t m = TimeSig_MeasureAt(current_clock); // the current window, in measures of the current time signature
                scrollfactor = MAX((int)(WindowTicks / MAX(TimeSig_MeasureStart(m + 1) - TimeSig_MeasureStart(m), 1)), 1);
            }
        }
        if (key == GLFW_KEY_V)
        {
            vsync = !vsync;
            glfwSwapInterval(vsync);
        }
        if (key == GLFW_KEY_B)
        {
            singlethread = !singlethread;
            Console_NoteAs("singlethread", "singlethread is now %s.", singlethread ? C_GREEN "TRUE" C_END : C_RED "FALSE" C_END);
        }
        if (key == GLFW_KEY_L)
            Sound_ToggleLimit();
        if (key == GLFW_KEY_Q)
        {
            Synth_ReadConfig();
            if (Synth_Active()) Synth_Reset();
            else Sound_Init(singlethread);
        }
        if (key == GLFW_KEY_F)
            spawn_thread(remove_font_thread_entry, (void*)(uintptr_t)fontTurns++); // the others are loaded again, that can take a while
        if (key == GLFW_KEY_P)
            enablepitchbendvisualizations = !enablepitchbendvisualizations;
        if (key == GLFW_KEY_M)
            stretchmeasures = !stretchmeasures;
        if (key == GLFW_KEY_R)
            stopping = 1;
        if (key == GLFW_KEY_G)
            EnableGlow = !EnableGlow;
    }
    if (action != GLFW_RELEASE)
    {
        if (Synth_Active() && (key == GLFW_KEY_LEFT_BRACKET || key == GLFW_KEY_RIGHT_BRACKET))
            Console_NoteAs("layers", "up to %d voices per key", Synth_SetLayers(key == GLFW_KEY_RIGHT_BRACKET? Synth_Layers() * 2 : Synth_Layers() / 2));

        if (key == GLFW_KEY_RIGHT)
            clock_skip(tickscale);

        if (key == GLFW_KEY_LEFT)
            clock_skip(-tickscale);

        if (key == GLFW_KEY_UP)
        {
            if (dynascroll)
            {
                if (scrollfactor <= 0.5)
                    scrollfactor = MAX(scrollfactor / 2, 0.1);
                else
                    scrollfactor -= 0.1; 
            }
            else if (stationarynotes)
                scrollfactor = MAX(scrollfactor - 1, 1);
            else
                WindowTicks /= 1.1;
        }

        if (key == GLFW_KEY_DOWN)
        {
            if (dynascroll)
            {
                if (scrollfactor <= 0.5)
                    scrollfactor *= 2;
                else
                    scrollfactor += 0.1; 
            }
            else if (stationarynotes)
                scrollfactor += 1;
            else
                WindowTicks = (WindowTicks * 1.1) + 1;   
        }
    }
}

static void drop_callback(GLFWwindow* w, int count, const char** paths)
{
    drop_t* drop = calloc(1, sizeof(drop_t));
    drop->fonts.filedirs = malloc(sizeof(char*) * count);
    drop->midis.filedirs = malloc(sizeof(char*) * count);
    for (int i = 0; i < count; i++)
    {
        playlist_t* list = Synth_IsFont(paths[i])? &drop->fonts : &drop->midis; // what is no soundfont is taken for a midi
        list->filedirs[list->count++] = strdup(paths[i]);
    }
    if (drop->fonts.count) drop->turn = fontTurns++;
    spawn_thread(drop_thread_entry, drop);
}

static void fb_resize_callback(GLFWwindow* w, int width, int height)
{
    fbWidth = width;
    fbHeight = height;
    glViewport(0, 0, fbWidth, fbHeight);
}

char filename_truncated[33];
double lastscrollupdate = 0.0;
int filenamepos = 0;
const char* scrollfilenameifover32characters(const char* filename)
{
    if (filename_len <= 32) return filename;

    double now = get_time();
    if ((now - lastscrollupdate) < 0.1) return filename_truncated;
    lastscrollupdate = now;

    for (int i = 0; i < 32; i++)
        filename_truncated[i] = filename[(filenamepos + i) % filename_len];

    filename_truncated[32] = '\0';
    filenamepos = (filenamepos + 1) % filename_len;
    
    return filename_truncated;
}

int Window_Init(void)
{
    glfwSetErrorCallback(glfw_error_callback);
    if (!glfwInit())
    {
        Console_Warn("glfwInit failed");
        return 0;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
#endif

    win = glfwCreateWindow(1280, 720, "sharkmidi", NULL, NULL);
    if (!win)
    {
        Console_Warn("glfwCreateWindow failed");
        glfwTerminate();
        return 0;
    }

    glfwMakeContextCurrent(win);
    glfwSwapInterval(0);

    if (!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress))
    {
        Console_Warn("gladLoadGLLoader failed");
        glfwTerminate();
        return 0;
    }

    glfwSetKeyCallback(win, key_callback);

    Console_Note("GL_VERSION: %s", glGetString(GL_VERSION));
    Console_Note("GL_RENDERER: %s", glGetString(GL_RENDERER));
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    return 1;
}

void Window_Run(const char* filepath)
{
    Renderer_Init();
    Text_Init();
    trackcolors = 1;

    glfwSetDropCallback(win, drop_callback);
    glfwSetFramebufferSizeCallback(win, fb_resize_callback); 
    glfwGetFramebufferSize(win, &fbWidth, &fbHeight); // there may be no resize event at the start
    glViewport(0, 0, fbWidth, fbHeight);
    glfwSwapInterval(vsync);
    RollingAvg fpsavg = {0};
    double smoothed_fps = 0.0;
    last_time = get_time();
    if (filepath != NULL) spawn_thread(first_thread_entry, (void*)filepath); // the window shows how far it is

    while (!glfwWindowShouldClose(win))
    {
        delta_time = get_time() - last_time;
        last_time += delta_time;

        glClear(GL_COLOR_BUFFER_BIT);

        StationaryBars = MAX((int)scrollfactor, 1);
        if (midiloaded)
            Renderer_Render(clock_visual(), PAD);

        if (dynascroll)
            WindowTicks = (int)(tickscale * scrollfactor);

        if (current_clock > maxTick)
            stopping = 1; 

        smoothed_fps = rolling_avg_update(&fpsavg, 1.0 / delta_time, delta_time);
#ifndef DEDICATED_STATS_THREAD
        // 60 times a second like the headless build: it prints to the terminal, which can take longer than drawing the frame
        const double sincestats = get_time() - laststatsupdate;
        if (!stopping && sincestats >= onesixtyh)
            update_playback_stats(sincestats);
#endif
        if (uivisible)
        {
            Text_Queue(5, 4, 1.75f, 0.0f, 1.0f, 0.0f,
                "tick: %s | zoom: %d %s | QoS: %s | bpm: %.2f | fps: %s",
                AddCommas(current_clock), stationarynotes? (int)scrollfactor : WindowTicks, stationarynotes? "bars" : "ticks", AddCommas(NotesDrawnLastFrame), bpm, AddCommas(smoothed_fps));
            const char* name = __atomic_load_n(&filename, __ATOMIC_ACQUIRE);
            if (!midiloaded) // what is there instead of a name: a hint, or how far the loading is
                Text_Queue(5, fbHeight - 16, 1.75f, 0.0f, 0.7f, 1.0f, "%s", name);
            else Text_Queue(5, fbHeight - 16, 1.75f, 0.0f, 0.7f, 1.0f,
                "%s | notes: %s / %s (%s/s)", scrollfilenameifover32characters(name), AddCommas(playednotes), AddCommas(totalnotes), AddCommas(notespersec));
            Text_Flush();
        }
        glfwSwapBuffers(win);
        glfwPollEvents();
    }
    stopping = 1;
}

void Window_Shutdown(void)
{
    quitting = 1;
    Playback_StopAndWait();
    Sound_Close();
    UnloadMIDI();
    Text_Dispose();
    Renderer_Dispose();    
    glfwDestroyWindow(win);
    glfwTerminate();
}
