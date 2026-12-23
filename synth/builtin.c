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
static int ownFonts;                                    // the fonts are not up to sharksynth.conf anymore: others were dropped, or they were unloaded
static atomic_uint plays;

int Synth_IsFont(const char* path)
{
    return font_is(path);
}

static int start_engine(void)
{
    if (running) return 1;
    settings_switches(); // before the environment is read
    if (!audioStart()) { puts("no memory or thread for the synth"); return 0; }
    if (!settings.effects) atomic_store(&effectsEnabled, 0);
    if (settings.buffer) audioEngine.playTarget = audioEngine.leastTarget = settings_frames();
    // with a short buffer the device may only take as much at a time as the library lets it
    const int device = AudioOut_Open(RATE, audioEngine.leastTarget < 2048 ? BLOCK : 1024, pullAudioFromRing, &audioEngine.outputLatency);
    if (!device) puts("no audio device, the synth plays for nobody");
    audioRun(device);
    return running = audioEngine.engineThread != NULL;
}

static int load_fonts(char* const* paths, int count) // with fontLock
{
    tsf* font = fonts_load(paths, count);
    if (!font) return 0;
    if (!start_engine()) { tsf_close(font); return 0; }
    postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SF, .ptr = font }, 1);
    atomic_store(&active, 1);
    return 1;
}

static void unload_fonts(void) // with fontLock
{
    if (atomic_exchange(&active, 0)) postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SF, .ptr = NULL }, 1);
}

int Synth_LoadFonts(char* const* paths, int count)
{
    pthread_mutex_lock(&fontLock);
    const int ok = load_fonts(paths, count);
    if (ok) ownFonts = 1;
    pthread_mutex_unlock(&fontLock);
    return ok;
}

void Synth_UnloadFonts(void)
{
    pthread_mutex_lock(&fontLock);
    unload_fonts();
    ownFonts = 1;
    pthread_mutex_unlock(&fontLock);
}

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
    if (settings.layers != layers) Synth_SetLayers(settings.layers); // otherwise it stays what it was set to with the keys
    if (running && settings.effects != effectsOn) atomic_store(&effectsEnabled, settings.effects);
    if (running)
    {
        settings_switches();
        printf("\nstamps %s, adaptive %s\n", settings.stamps ? "on" : "off", settings.adaptive ? "on" : "off");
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
    configLoaded = settings.numFonts && load_fonts(settings.fonts, settings.numFonts);
    if (!settings.numFonts) unload_fonts();
}

void Synth_Init(char* const* paths, int count)
{
    pthread_mutex_lock(&fontLock);
    read_config();
    ownFonts = count > 0 && load_fonts(paths, count);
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
float Synth_Load(void) { return (float)atomic_load(&audioEngine.statCpuLoad) / LOAD_SCALE; }
#endif
