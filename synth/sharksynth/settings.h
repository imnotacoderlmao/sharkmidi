// settings.h - sharksynth.conf: lines of `name = value`, # starts a comment. the library and the synth in sharkmidi read the same one
#ifndef SHARKSYNTH_SETTINGS_H
#define SHARKSYNTH_SETTINGS_H
#include "load.h"
#include "audio_config.h"

#define MAX_FONTS 64
static struct
{
    char* fonts[MAX_FONTS];
    int numFonts;
    int layers, effects;
    int stamps, adaptive;           // see stamp.h and spikes.h
    int buffer;                     // milliseconds, 0: not set
    float volume;                   // 1 is the usual one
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
        else if (!strcmp(name, "buffer")) settings.buffer = atoi(value) > 0 ? atoi(value) : 1;
        else if (!strcmp(name, "effects")) settings.effects = atoi(value) != 0;
        else if (!strcmp(name, "stamps")) settings.stamps = atoi(value) != 0;
        else if (!strcmp(name, "adaptive")) settings.adaptive = atoi(value) != 0;
        else if (!strcmp(name, "volume")) settings.volume = (float)atof(value);
        else SYNTH_WARN("sharksynth: %s: there is no setting \"%s\"\n", path, name);
    }
    fclose(f);
    return 1;
}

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

// reads the file. path: where it is, usual: that is the usual place, and there is a folder to make it in. returns whether it is there, what is not
// in it has its default
static int settings_load(char* path, size_t size, int* usual)
{
    clear_fonts();
    settings.layers = 32;
    settings.buffer = 0;
    settings.effects = 1;
    settings.stamps = 1;
    settings.adaptive = 0;
    settings.volume = 1.f;
    char dir[3072];
    *usual = 0;
    if (get_env("SHARKSYNTH_CONF", dir, sizeof(dir))) snprintf(path, size, "%s", dir);
    else
    {
        const char* sub = "";
#if defined(_WIN32) || defined(_WIN64)
        *usual = get_env("APPDATA", dir, sizeof(dir));
#else
        *usual = get_env("XDG_CONFIG_HOME", dir, sizeof(dir));
        if (!*usual) { *usual = get_env("HOME", dir, sizeof(dir)); sub = "/.config"; }
#endif
        snprintf(path, size, "%s%s/sharksynth/sharksynth.conf", *usual ? dir : ".", sub);
    }
    const int there = read_settings(path);
    settings.layers = settings.layers < 1 ? 1 : settings.layers > MAXL ? MAXL : settings.layers;
    if (settings.buffer) settings.buffer = settings.buffer < 11 ? 11 : settings.buffer > 170 ? 170 : settings.buffer;
    settings.volume = settings.volume < 0.f ? 0.f : settings.volume > 4.f ? 4.f : settings.volume;
    return there;
}

static void settings_switches(void) // the ones that can change while it plays
{
    atomic_store(&stampsEnabled, settings.stamps);
    atomic_store(&spikesEnabled, settings.adaptive);
}
static float settings_volume(void) { return 0.7f * settings.volume; }                                  // for audioSettings.volume
static int settings_frames(void) { return (settings.buffer * RATE / 1000 + BLOCK - 1) / BLOCK * BLOCK; } // for audioEngine.playTarget
#endif
