#ifdef BUILTIN_SYNTH
#if defined(__GNUC__)
    #pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#include "builtin.h"
#include <stdio.h>
// the synth is headers, all of it is compiled here
#define TSF_STATIC
#define TSF_RENDER_EFFECTSAMPLEBLOCK 32
#define TSF_IMPLEMENTATION
#include "sharksynth/winmath.h" // before all that calculates
#include "sharksynth/tsf.h"
#include "sharksynth/audio_engine.h"
#include "audio_io.h"
#include "sharksynth/fonts.h"
#include "sharksynth/sfz.h"
#include "sharksynth/load.h"
#include "sharksynth/settings.h"

static atomic_int active;
static int running;                                     // the engine is
static pthread_mutex_t fontLock = PTHREAD_MUTEX_INITIALIZER; // one drop at a time, and the settings
static int ownFonts;                                    // the ones in sharksynth.conf are not wanted: others were given at the start, or one of them was unloaded
static atomic_uint plays;

int Synth_IsFont(const char* path)
{
    return font_is(path);
}

static int start_engine(void)
{
    if (running) return 1;
    settings_switches(); // before the environment is read
    if (!audioStart()) { Console_Warn("no memory or thread for the synth"); return 0; }
    if (!settings.effects) atomic_store(&effectsEnabled, 0);
    if (settings.buffer) audioEngine.playTarget = audioEngine.leastTarget = settings_frames();
    // with a short buffer the device may only take as much at a time as the library lets it
    const int device = AudioOut_Open(RATE, audioEngine.leastTarget < 2048 ? BLOCK : 1024, pullAudioFromRing, &audioEngine.outputLatency);
    if (!device) Console_Warn("no audio device, the synth plays for nobody");
    audioRun(device);
    return running = audioEngine.engineThread != NULL;
}

// ---- the list of fonts. the first one that has an instrument plays it, so new ones go to the front ----
// one that is loaded has lost the instruments that others play before it, so they are all loaded again when the list changes
typedef struct { char* path; int fromConfig; } Font;
static Font fonts[MAX_FONTS];
static atomic_int numFonts;

static int list_find(const Font* list, int count, const char* path)
{
    for (int i = 0; i < count; i++)
        if (!strcmp(list[i].path, path)) return i;
    return -1;
}

// with fontLock. makes `list` the one that plays, without what can't be loaded. when that is all of it, or all of the first `wanted`, nothing changes. the
// paths are copied. returns whether it plays
static int use_list(const Font* list, int count, int wanted)
{
    Font next[MAX_FONTS];
    int n = 0;
    if (count)
    {
        char* paths[MAX_FONTS];
        uint8_t loaded[MAX_FONTS] = {0};
        for (int i = 0; i < count; i++) paths[i] = list[i].path;
        tsf* font = fonts_load(paths, count, loaded);
        int ok = font != NULL && !wanted;
        for (int i = 0; i < wanted; i++) ok = ok || loaded[i];
        if (!ok || !start_engine()) { if (font) tsf_close(font); return 0; }
        for (int i = 0; i < count; i++)
            if (loaded[i] && (next[n].path = strdup(paths[i]))) next[n++].fromConfig = list[i].fromConfig;
        postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SF, .ptr = font }, 1);
        atomic_store(&active, 1);
    }
    else if (atomic_exchange(&active, 0)) postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SF, .ptr = NULL }, 1);
    for (int i = 0; i < numFonts; i++) free(fonts[i].path);
    memcpy(fonts, next, (size_t)n * sizeof(Font));
    numFonts = n;
    if (!n) return 1;
    char text[4096];
    size_t size = (size_t)snprintf(text, sizeof(text), "soundfonts, the first one that has an instrument plays it:");
    for (int i = 0; i < n && size < sizeof(text); i++)
    {
        const char *slash = strrchr(fonts[i].path, '/'), *back = strrchr(fonts[i].path, '\\');
        if (back > slash) slash = back;
        size += (size_t)snprintf(text + size, sizeof(text) - size, "\n%d. %s%s", i + 1, slash ? slash + 1 : fonts[i].path, fonts[i].fromConfig ? C_DIM " (sharksynth.conf)" C_END : "");
    }
    Console_NoteAs("soundfonts", "%s", text);
    return 1;
}

int Synth_AddFonts(char* const* paths, int count)
{
    pthread_mutex_lock(&fontLock);
    Font list[MAX_FONTS];
    int n = 0;
    for (int i = count - 1; i >= 0 && n < MAX_FONTS; i--) // as if they had come one after the other
        if (list_find(list, n, paths[i]) < 0) list[n++] = (Font){ paths[i], 0 };
    const int added = n;
    for (int i = 0; i < numFonts; i++)
    {
        if (list_find(list, added, fonts[i].path) >= 0) continue; // it moves to the front
        if (n < MAX_FONTS) list[n++] = fonts[i];
        else Console_Warn("more than %d soundfonts, %s is left out\n", MAX_FONTS, fonts[i].path);
    }
    const int ok = added && use_list(list, n, added);
    if (added && !ok) Console_Warn("not loaded, the soundfonts stay as they were");
    pthread_mutex_unlock(&fontLock);
    return ok;
}

int Synth_RemoveFont(void)
{
    pthread_mutex_lock(&fontLock);
    if (numFonts)
    {
        const int fromConfig = fonts[0].fromConfig;
        if (!use_list(fonts + 1, numFonts - 1, 0)) Console_Warn("the other soundfonts can't be loaded anymore, they stay as they were");
        else if (fromConfig) ownFonts = 1;
    }
    const int left = numFonts;
    pthread_mutex_unlock(&fontLock);
    return left;
}

int Synth_Fonts(void) { return numFonts; }
int Synth_ToggleFullVelocity(void) { return synthFullVelocity = !synthFullVelocity; }

// returns whether the fonts in there are other ones than before
static int read_config(void) // with fontLock
{
    const int count = settings.numFonts, layers = settings.layers, effectsOn = settings.effects;
    char path[4096], *fonts[MAX_FONTS];
    int usual;
    memcpy(fonts, settings.fonts, sizeof(fonts));
    settings.numFonts = 0; // these are freed here
    settings_load(path, sizeof(path), &usual);
    audioSettings.volume = settings_volume();
    static int limit = LIMIT_USUAL;
    if (settings.limit != limit) Sound_SetLimit(limit = settings.limit); // otherwise it stays what it was set to with the key
    if (settings.layers != layers) Synth_SetLayers(settings.layers); // otherwise it stays what it was set to with the keys
    if (running && settings.effects != effectsOn) atomic_store(&effectsEnabled, settings.effects);
    if (running)
    {
        settings_switches();
        Console_NoteAs("switches", "stamps %s, adaptive %s, governor %s", settings.stamps ? "on" : "off", settings.adaptive ? "on" : "off", settings.governor ? "on" : "off");
    }
    int other = count != settings.numFonts;
    for (int i = 0; i < count; i++)
    {
        other = other || strcmp(fonts[i], settings.fonts[i]);
        free(fonts[i]);
    }
    return other;
}

static int configLoaded; // the last time the fonts in there were wanted they could be loaded
static void load_config_fonts(void) // with fontLock
{
    Font list[MAX_FONTS];
    int n = 0;
    for (int i = 0; i < numFonts; i++) // the dropped ones stay in front
        if (!fonts[i].fromConfig) list[n++] = fonts[i];
    const int dropped = n;
    for (int i = 0; i < settings.numFonts && n < MAX_FONTS; i++)
        if (list_find(list, n, settings.fonts[i]) < 0) list[n++] = (Font){ settings.fonts[i], 1 };
    configLoaded = use_list(list, n, 0) && (n == dropped || fonts[numFonts - 1].fromConfig);
}

void Synth_Init(char* const* paths, int count)
{
    pthread_mutex_lock(&fontLock);
    read_config();
    Font list[MAX_FONTS];
    int n = 0;
    for (int i = 0; i < count && n < MAX_FONTS; i++)
        if (list_find(list, n, paths[i]) < 0) list[n++] = (Font){ paths[i], 0 };
    ownFonts = n > 0 && use_list(list, n, 0);
    if (!ownFonts) load_config_fonts();
    pthread_mutex_unlock(&fontLock);
}

void Synth_ReadConfig(void)
{
    pthread_mutex_lock(&fontLock);
    const int other = read_config();
    if (!ownFonts && (other || !configLoaded)) load_config_fonts();
    pthread_mutex_unlock(&fontLock);
}

int Synth_Active(void) { return atomic_load_explicit(&active, memory_order_relaxed); }

void Synth_Close(void)
{
    if (!running) return;
    AudioOut_Close();
    audioStop();
    running = 0;
    atomic_store(&active, 0);
}

void Synth_OpenMidi(void) { feedOpenMidi(); }

unsigned Synth_Play(int64_t tick)
{
    const unsigned play = atomic_fetch_add(&plays, 1) + 1;
    int segment = feed_segment_at(tick);
    postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SEEK, .argA = (int)play, .argD = feed_sec(&segment, tick), .tick = tick }, 0);
    return play;
}

void Synth_Pause(int paused) { postAudioCommand((AudioCommand){ .type = AUDIO_CMD_PLAY, .argA = !paused }, 0); }

void Synth_Stop(void)
{
    postAudioCommand((AudioCommand){ .type = AUDIO_CMD_PLAY, .argA = 0 }, 1);
    feedStop();
}

int Synth_Position(unsigned play, double* tick)
{
    double pos, time;
    int moving;
    unsigned epoch, seq;
    do {
        seq = atomic_load_explicit(&audioEngine.heardSeq, memory_order_acquire);
        pos = atomic_load_explicit(&audioEngine.heardPos, memory_order_relaxed);
        time = atomic_load_explicit(&audioEngine.heardTime, memory_order_relaxed);
        moving = atomic_load_explicit(&audioEngine.heardMoving, memory_order_relaxed);
        epoch = atomic_load_explicit(&audioEngine.heardEpoch, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
    } while ((seq & 1) || seq != atomic_load_explicit(&audioEngine.heardSeq, memory_order_relaxed));

    // the callbacks come when the system likes, some ms early or late. the position goes by the clock, which is moved towards what they say
    static double offset, seenTime;
    static unsigned known;
    if (epoch != play) return 0;
    if (!moving)
    {
        known = 0;
        *tick = feedTickAt(pos);
        return 1;
    }
    if (known != play) offset = pos - time;
    else if (time != seenTime)
    {
        const double d = pos - time - offset;
        offset += fabs(d) > 0.05 ? d : d * 0.05;
    }
    known = play;
    seenTime = time;
    *tick = feedTickAt(get_time() + offset);
    return 2;
}

void Synth_Reset(void)
{
    if (Synth_Active()) postAudioCommand((AudioCommand){ .type = AUDIO_CMD_POOL, .argA = audioSettings.maxLayers }, 0);
}

int Synth_SetLayers(int layers)
{
    layers = layers < 1 ? 1 : layers > MAXL ? MAXL : layers;
    if (layers != audioSettings.maxLayers)
    {
        audioSettings.maxLayers = layers;
        if (running) postAudioCommand((AudioCommand){ .type = AUDIO_CMD_POOL, .argA = layers }, 0);
    }
    return layers;
}

int Synth_Layers(void) { return audioSettings.maxLayers; }
int Synth_Voices(void) { return atomic_load(&audioEngine.statActiveVoices) + atomic_load(&audioEngine.statStampedNotes); }
int Synth_Stamped(void) { return atomic_load(&audioEngine.statStampedNotes); }
float Synth_Load(void) { return (float)atomic_load(&audioEngine.statCpuLoad) / LOAD_SCALE; }
#endif
