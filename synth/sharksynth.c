// sharksynth: the builtin synth of sharkmidi as a library with the functions of KDMAPI, for any player that can use OmniMIDI. "make sharksynth" builds it
#ifdef SYNTH_LIVE
#if defined(__GNUC__)
    #pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#include <stdio.h>
#include <wchar.h>
#if !defined(_WIN32) && !defined(_WIN64)
    #include <sys/stat.h>
#endif
// the synth is headers, all of it is compiled here
#define TSF_STATIC
#define TSF_RENDER_EFFECTSAMPLEBLOCK 32
#define TSF_IMPLEMENTATION
#include "sharksynth/tsf.h"
#include "sharksynth/audio_engine.h"
#include "audio_io.h"
#include "sharksynth/load.h"
#if defined(_WIN32) || defined(_WIN64)
    #include <windows.h> // after tsf.h, it has "near" and "far" as macros
    #include <mmsystem.h>
    #define EXPORT __declspec(dllexport)
    #define CALL WINAPI
#else
    #define EXPORT __attribute__((visibility("default")))
    #define CALL
#endif

static pthread_mutex_t apiLock = PTHREAD_MUTEX_INITIALIZER; // starting, stopping and loading, one at a time. sending does not wait for it

// ---- settings: lines of `name = value`, # starts a comment ----
#define MAX_FONTS 64
static struct
{
    char* fonts[MAX_FONTS];
    int numFonts;
    int layers, buffer, effects;    // buffer: milliseconds
    float volume;                   // 1 is as loud as sharkmidi
} settings;

static void add_font(const char* base, const char* name)
{
    if (settings.numFonts == MAX_FONTS || !*name) return;
    const int absolute = *name == '/' || *name == '\\' || (*name && name[1] == ':');
    const char* home = *name == '~' && name[1] == '/' ? getenv("HOME") : NULL;
    const char *slash = strrchr(base, '/'), *back = strrchr(base, '\\');
    if (back > slash) slash = back;
    const int dir = absolute || home || !slash ? 0 : (int)(slash - base) + 1;
    const size_t size = strlen(name) + (home ? strlen(home) : 0) + (size_t)dir + 1;
    char* path = malloc(size);
    if (!path) return;
    snprintf(path, size, "%.*s%s%s", dir, base, home ? home : "", home ? name + 1 : name);
    settings.fonts[settings.numFonts++] = path;
}

static void clear_fonts(void)
{
    while (settings.numFonts) free(settings.fonts[--settings.numFonts]);
}

static char* trim(char* s)
{
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && strchr(" \t\r\n", s[n - 1])) s[--n] = 0;
    if (n > 1 && *s == '"' && s[n - 1] == '"') { s[n - 1] = 0; s++; }
    return s;
}

static int read_settings(const char* path)
{
    FILE* f = font_open(path);
    if (!f) return 0;
    char line[4096];
    while (fgets(line, sizeof(line), f))
    {
        char *name = trim(line), *value = strchr(name, '=');
        if (*name == '#' || !value) continue;
        *value++ = 0;
        name = trim(name);
        value = trim(value);
        if (!strcmp(name, "font")) add_font(path, value);
        else if (!strcmp(name, "layers")) settings.layers = atoi(value);
        else if (!strcmp(name, "buffer")) settings.buffer = atoi(value);
        else if (!strcmp(name, "effects")) settings.effects = atoi(value) != 0;
        else if (!strcmp(name, "volume")) settings.volume = (float)atof(value);
        else SYNTH_LOG("sharksynth: %s: there is no setting \"%s\"\n", path, name);
    }
    fclose(f);
    return 1;
}

// written when there is no file yet. everything is commented out: what is not changed keeps following the defaults
static const char firstSettings[] =
    "# sharksynth settings. they are read at synth start. not live. re-init the synth to apply changes you change something here.\n"
    "# remove the # in front of a line to use it\n"
    "\n"
    "# soundfonts, .sf2 or .sfz. there can be several of these lines, the first font with an instrument plays it\n"
    "# WITHOUT ONE THERE IS NO SOUND\n"
#if defined(_WIN32) || defined(_WIN64)
    "#font = C:\\soundfonts\\piano.sf2\n"
#else
    "#font = ~/soundfonts/piano.sf2\n"
#endif
    "\n"
    "# notes that can sound at once per key, 1 to 1024\n"
    "#layers = 32\n"
    "\n"
    "# milliseconds of sound made in advance, 11 to 170. more if it stutters\n"
    "#buffer = 21\n"
    "\n"
    "# 0 to 4\n"
    "#volume = 1\n"
    "\n"
    "# reverb and chorus, 1 or 0\n"
    "#effects = 1\n";

// an environment variable, in utf-8
static int get_env(const char* name, char* out, size_t size)
{
    *out = 0;
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide[64], value[4096];
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 64);
    const DWORD n = GetEnvironmentVariableW(wide, value, 4096);
    if (n == 0 || n >= 4096 || !WideCharToMultiByte(CP_UTF8, 0, value, -1, out, (int)size, NULL, NULL)) *out = 0;
#else
    const char* value = getenv(name);
    if (value && strlen(value) < size) strcpy(out, value);
#endif
    return *out != 0;
}

// makes the folder of a file, and the ones it is in
static void make_folder(const char* file)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s", file);
    for (char* p = path + 1; *p; p++)
    {
        if (*p != '/') continue;
        *p = 0;
#if defined(_WIN32) || defined(_WIN64)
        wchar_t wide[4096];
        if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096)) _wmkdir(wide);
#else
        mkdir(path, 0755);
#endif
        *p = '/';
    }
}

static int write_first_settings(const char* path)
{
    make_folder(path);
    // x: never over a file that is there
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide[4096];
    FILE* f = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096) ? _wfopen(wide, L"wx") : NULL;
#else
    FILE* f = fopen(path, "wx");
#endif
    if (!f) return 0;
    const int ok = fputs(firstSettings, f) >= 0;
    return fclose(f) == 0 && ok;
}

static void load_settings(void)
{
    clear_fonts();
    settings.layers = 32;
    settings.buffer = 21;
    settings.effects = 1;
    settings.volume = 1.f;
    char dir[3072], path[4096];
    int usual = 0; // the path is the usual one, and there is a folder to make it in
    if (get_env("SHARKSYNTH_CONF", dir, sizeof(dir))) snprintf(path, sizeof(path), "%s", dir);
    else
    {
#if defined(_WIN32) || defined(_WIN64)
        const char* sub = "";
        usual = get_env("APPDATA", dir, sizeof(dir));
#else
        const char* sub = "";
        usual = get_env("XDG_CONFIG_HOME", dir, sizeof(dir));
        if (!usual) { usual = get_env("HOME", dir, sizeof(dir)); sub = "/.config"; }
#endif
        snprintf(path, sizeof(path), "%s%s/sharksynth/sharksynth.conf", usual ? dir : ".", sub);
    }
    if (!read_settings(path))
    {
        if (usual && write_first_settings(path)) SYNTH_LOG("sharksynth: made %s, put a soundfont in there\n", path);
        else SYNTH_LOG("sharksynth: can't read %s\n", path);
    }
    else if (!settings.numFonts) SYNTH_LOG("sharksynth: no \"font = ...\" in %s\n", path);
    settings.layers = settings.layers < 1 ? 1 : settings.layers > MAXL ? MAXL : settings.layers;
    settings.buffer = settings.buffer < 11 ? 11 : settings.buffer > 170 ? 170 : settings.buffer;
    settings.volume = settings.volume < 0.f ? 0.f : settings.volume > 4.f ? 4.f : settings.volume;
}

// a list of OmniMIDI ("sf.path=..." and "sf.enabled=0"), or just a path on every line
static void read_font_list(const char* path)
{
    FILE* f = font_open(path);
    if (!f) { SYNTH_LOG("can't open %s\n", path); return; }
    char line[4096];
    int last = -1; // the font the lines are about
    while (fgets(line, sizeof(line), f))
    {
        char *name = trim(line), *value = strchr(name, '=');
        const int before = settings.numFonts;
        if (!strncmp(name, "sf.start", 8)) last = -1;
        else if (value && !strncmp(name, "sf.path", 7)) add_font(path, trim(value + 1));
        else if (value && !strncmp(name, "sf.enabled", 10) && !atoi(value + 1) && last >= 0 && last == settings.numFonts - 1) free(settings.fonts[--settings.numFonts]);
        else if (font_is(name)) add_font(path, name);
        if (settings.numFonts > before) last = before;
    }
    fclose(f);
}

// ---- the engine ----
static void use_fonts(void)
{
    tsf* font = fonts_load(settings.fonts, settings.numFonts);
    if (font || !settings.numFonts) postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SF, .ptr = font }, 1);
}

static float masterVolume = 1.f;
static void set_volume(void) { audioSettings.volume = 0.7f * settings.volume * masterVolume; }

static void engine_stop(void)
{
    atomic_store(&live.running, 0);
    AudioOut_Close();
    if (audioEngine.engineThread) postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SF, .ptr = NULL }, 1);
    audioStop();
    stampFree();
    for (int i = 0; i < audioEngine.numWorkers; i++) SDL_DestroySemaphore(audioEngine.workerGo[i]);
    SDL_DestroySemaphore(audioEngine.workerDone);
    SDL_DestroySemaphore(audioEngine.needRenderSem);
    free(audioEngine.cmdMutex);
    alignedFree(audioEngine.voiceTiming);
    free(audioEngine.voiceLoop);
    free(audioEngine.voiceOwner);
    free(audioEngine.freeVoiceBuf);
    free(audioEngine.activeVoiceBuf);
    feedGive(audioEngine.slice);
    feedGive(audioEngine.nextSlice);
    // as if it had never run: the next start finds zeros. the program may also unload the library now
    memset((void*)&audioEngine, 0, sizeof(audioEngine));
    memset((void*)&effects, 0, sizeof(effects));
    memset((void*)&compressor, 0, sizeof(compressor));
    memset(keyBanks, 0, sizeof(keyBanks));
    memset(voiceLanes, 0, sizeof(voiceLanes));
    liveFree();
}

static int engine_start(void)
{
    load_settings();
    audioSettings.maxLayers = settings.layers;
    set_volume();
    if (!audioStart()) { SYNTH_LOG("sharksynth: no memory or thread\n"); return 0; }
    atomic_store(&effectsEnabled, settings.effects);
    audioEngine.playTarget = audioEngine.leastTarget = (settings.buffer * RATE / 1000 + BLOCK - 1) / BLOCK * BLOCK;
    const int device = AudioOut_Open(RATE, BLOCK, pullAudioFromRing, &audioEngine.outputLatency);
    if (!device) SYNTH_LOG("sharksynth: no audio device\n");
    audioRun(device);
    if (!audioEngine.engineThread) { engine_stop(); return 0; }
    use_fonts();
    postAudioCommand((AudioCommand){ .type = AUDIO_CMD_SEEK }, 0);
    postAudioCommand((AudioCommand){ .type = AUDIO_CMD_PLAY, .argA = 1 }, 1);
    atomic_store(&live.running, 1);
    return 1;
}

// ---- KDMAPI ----
typedef int32_t Bool;

EXPORT Bool CALL ReturnKDMAPIVer(uint32_t* major, uint32_t* minor, uint32_t* build, uint32_t* revision)
{
    if (!major || !minor || !build || !revision) return 0;
    *major = 4;
    *minor = 1;
    *build = 0;
    *revision = 0;
    return 1;
}

EXPORT Bool CALL IsKDMAPIAvailable(void) { return 1; }

EXPORT Bool CALL InitializeKDMAPIStream(void)
{
    pthread_mutex_lock(&apiLock);
    const int ok = atomic_load(&live.running) || engine_start();
    pthread_mutex_unlock(&apiLock);
    return ok;
}

EXPORT Bool CALL TerminateKDMAPIStream(void)
{
    pthread_mutex_lock(&apiLock);
    if (atomic_load(&live.running)) engine_stop();
    pthread_mutex_unlock(&apiLock);
    return 1;
}

EXPORT void CALL SendDirectData(uint32_t message) { liveSend(message); }
EXPORT void CALL SendDirectDataNoBuf(uint32_t message) { liveSend(message); }
EXPORT void CALL ResetKDMAPIStream(void) { liveSend(LIVE_RESET); }

static void send_long(const uint8_t* m, uint32_t n)
{
    if (!m) return;
    if (sysex_is_reset(m, (int32_t)n)) liveSend(LIVE_RESET);
    else if (n >= 8 && m[0] == 0xF0 && m[1] == 0x7F && m[3] == 4 && m[4] == 1) // master volume
    {
        masterVolume = (float)((m[6] & 127) << 7 | (m[5] & 127)) / 16383.f;
        masterVolume *= masterVolume;
        set_volume();
    }
}

#if defined(_WIN32) || defined(_WIN64)
EXPORT UINT CALL SendDirectLongData(MIDIHDR* h, UINT size)
{
    (void)size;
    if (!h) return MMSYSERR_INVALPARAM;
    if (!(h->dwFlags & MHDR_PREPARED)) return MIDIERR_UNPREPARED;
    send_long((const uint8_t*)h->lpData, h->dwBytesRecorded ? h->dwBytesRecorded : h->dwBufferLength);
    h->dwFlags |= MHDR_DONE;
    return MMSYSERR_NOERROR;
}
EXPORT UINT CALL PrepareLongData(MIDIHDR* h, UINT size) { (void)size; if (!h) return MMSYSERR_INVALPARAM; h->dwFlags |= MHDR_PREPARED; return MMSYSERR_NOERROR; }
EXPORT UINT CALL UnprepareLongData(MIDIHDR* h, UINT size) { (void)size; if (!h) return MMSYSERR_INVALPARAM; h->dwFlags &= ~(DWORD)MHDR_PREPARED; return MMSYSERR_NOERROR; }
#else
// there is no MIDIHDR here: the bytes and how many
EXPORT uint32_t SendDirectLongData(const uint8_t* data, uint32_t size) { send_long(data, size); return 0; }
EXPORT uint32_t PrepareLongData(void* data, uint32_t size) { (void)data; (void)size; return 0; }
EXPORT uint32_t UnprepareLongData(void* data, uint32_t size) { (void)data; (void)size; return 0; }
#endif
EXPORT uint32_t CALL SendDirectLongDataNoBuf(const char* data, uint32_t size) { send_long((const uint8_t*)data, size); return 0; }

EXPORT uint64_t CALL GetVoiceCount(void) { return (uint64_t)(atomic_load(&audioEngine.statActiveVoices) + atomic_load(&audioEngine.statStampedNotes)); }
EXPORT float CALL GetRenderingTime(void) { return (float)atomic_load(&audioEngine.statCpuLoadPct); }

typedef struct
{
    float renderingTime;
    uint32_t activeVoices[16];
    double asioInputLatency, asioOutputLatency, healthThreadTime, atThreadTime, epThreadTime, cookedThreadTime;
    uint32_t currentSfList;
    double audioLatency;
    uint32_t audioBufferSize;
} DebugInfo;

EXPORT DebugInfo* CALL GetDriverDebugInfo(void)
{
    static DebugInfo info;
    info.renderingTime = GetRenderingTime();
    info.activeVoices[0] = (uint32_t)GetVoiceCount(); // they are not counted by channel, the sum is right
    info.audioBufferSize = (uint32_t)audioEngine.playTarget;
    info.audioLatency = 1000.0 * (audioEngine.outputLatency + (double)audioEngine.playTarget / RATE);
    return &info;
}

// the few settings that mean something here
EXPORT Bool CALL DriverSettings(uint32_t setting, uint32_t mode, void* value, uint32_t size)
{
    enum { OM_SET, OM_GET, OM_MANAGE, OM_LEAVE, OM_ENABLESFX = 0x10004, OM_AUDIOFREQ = 0x10018, OM_BUFFERLENGTH = 0x10020, OM_OUTPUTVOLUME = 0x10024 };
    if (mode == OM_MANAGE || mode == OM_LEAVE) return 1;
    if (!value || size != 4) return 0;
    uint32_t v;
    memcpy(&v, value, 4);
    if (mode == OM_SET)
    {
        if (setting == OM_ENABLESFX) atomic_store(&effectsEnabled, v != 0);
        else if (setting == OM_OUTPUTVOLUME) { settings.volume = (float)(v > 40000 ? 40000 : v) / 10000.f; set_volume(); }
        else return 0;
        return 1;
    }
    if (mode != OM_GET) return 0;
    if (setting == OM_ENABLESFX) v = (uint32_t)atomic_load(&effectsEnabled);
    else if (setting == OM_AUDIOFREQ) v = RATE;
    else if (setting == OM_BUFFERLENGTH) v = (uint32_t)(audioEngine.playTarget * 1000 / RATE);
    else if (setting == OM_OUTPUTVOLUME) v = (uint32_t)(settings.volume * 10000.f + 0.5f);
    else return 0;
    memcpy(value, &v, 4);
    return 1;
}

// a path in UTF-16 (Windows) or wchar_t, and where there are no such paths in plain chars. the first character shows which one it is
EXPORT void CALL LoadCustomSoundFontsList(const void* directory)
{
    const uint8_t* p = directory;
    if (!p || !(p[0] | p[1])) return;
    char path[4096];
    size_t n = 0;
    if (p[0] && p[1]) snprintf(path, sizeof(path), "%s", (const char*)p);
    else
    {
        const int wide = !p[2] && !p[3] ? 4 : 2;
        for (size_t i = 0; n + 5 < sizeof(path); i++)
        {
            uint32_t c;
            if (wide == 4) memcpy(&c, p + 4 * i, 4);
            else
            {
                uint16_t u[2];
                memcpy(u, p + 2 * i, 2);
                c = u[0];
                if ((c & 0xFC00) == 0xD800) { memcpy(u + 1, p + 2 * ++i, 2); c = 0x10000 + ((c & 0x3FF) << 10 | (u[1] & 0x3FF)); }
            }
            if (!c) break;
            if (c < 0x80) path[n++] = (char)c;
            else if (c < 0x800) { path[n++] = (char)(0xC0 | c >> 6); path[n++] = (char)(0x80 | (c & 63)); }
            else if (c < 0x10000) { path[n++] = (char)(0xE0 | c >> 12); path[n++] = (char)(0x80 | (c >> 6 & 63)); path[n++] = (char)(0x80 | (c & 63)); }
            else { path[n++] = (char)(0xF0 | (c >> 18 & 7)); path[n++] = (char)(0x80 | (c >> 12 & 63)); path[n++] = (char)(0x80 | (c >> 6 & 63)); path[n++] = (char)(0x80 | (c & 63)); }
        }
        path[n] = 0;
    }
    pthread_mutex_lock(&apiLock);
    if (atomic_load(&live.running))
    {
        clear_fonts();
        if (font_is(path)) add_font("", path); else read_font_list(path);
        use_fonts();
    }
    else SYNTH_LOG("sharksynth: LoadCustomSoundFontsList before InitializeKDMAPIStream\n");
    pthread_mutex_unlock(&apiLock);
}

EXPORT uint64_t CALL timeGetTime64(void) { return (uint64_t)(get_time() * 1000.0); }

// there to be found by programs that ask for them, but they do nothing
EXPORT Bool CALL SendCustomEvent(uint32_t type, uint32_t channel, uint32_t value) { (void)type; (void)channel; (void)value; return 0; }
EXPORT uint32_t CALL modMessage(uint32_t device, uint32_t message, uintptr_t user, uintptr_t a, uintptr_t b) { (void)device; (void)message; (void)user; (void)a; (void)b; return 8; } // MMSYSERR_NOTSUPPORTED
EXPORT Bool CALL InitializeCallbackFeatures(void* midi, uintptr_t callback, uintptr_t instance, uintptr_t user, uint32_t mode) { (void)midi; (void)callback; (void)instance; (void)user; (void)mode; return 1; }
EXPORT void CALL RunCallbackFunction(uint32_t message, uintptr_t a, uintptr_t b) { (void)message; (void)a; (void)b; }
#endif
