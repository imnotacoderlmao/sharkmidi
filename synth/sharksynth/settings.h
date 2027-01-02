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
    int aggressiveConvolution;      // see stamp.h
    int linearCoalesce;             // see audio_midi.h
    int fullVelocity;
    int governor;                   // see layersForLoad
    int limit;                      // see limit.h and feed.h. sharkmidi's, the library gets what is sent to it
    int buffer;                     // milliseconds, 0: not set
    float volume;                   // 1 is the usual one
} settings;

// what a new file has in it, and what is added to one that lacks some of these. everything is commented out: what is not changed keeps following the defaults
static const char settingsHead[] =
    "# sharksynth settings. they are read at synth start. not live. re-init the synth to apply changes you change something here.\n"
    "# remove the # in front of a line to use it\n";
static const struct { const char *name, *text; } settingLines[] =
{
    { "font",
      "# soundfonts, .sf2 or .sfz. there can be several of these lines, the first font with an instrument plays it\n"
      "# WITHOUT ONE THERE IS NO SOUND\n"
#if defined(_WIN32) || defined(_WIN64)
      "#font = C:\\soundfonts\\piano.sf2\n" },
#else
      "#font = ~/soundfonts/piano.sf2\n" },
#endif
    { "layers",
      "# notes that can sound at once per key, 1 to 1024\n"
      "#layers = 32\n" },
    { "buffer",
      "# milliseconds of sound made in advance, 11 to 170. more if it stutters\n"
      "#buffer = 21\n" },
    { "volume",
      "# 0 to 4\n"
      "#volume = 1\n" },
    { "effects",
      "# reverb and chorus, 1 or 0\n"
      "#effects = 1\n" },
    { "stamps",
      "# piles of notes on a key are played as one sound instead of voice by voice, so that none are cut off. 1 or 0\n"
      "#stamps = 1\n" },
    { "aggressive_convolution",
      "# notes of channels whose pitch wheel jitters are played as one sound too, which is then bent as a whole. close to the real thing, not exact. true or false\n"
      "#aggressive_convolution = true\n" },
    { "linear_coalesce",
      "# notes of a key that start at the same instant are as loud as if each had a voice of its own. much louder in dense parts, the limiter works harder. true or false\n"
      "#linear_coalesce = false\n" },
    { "full_velocity",
      "# every note is played at velocity 127, whatever the midi says. true or false\n"
      "#full_velocity = false\n" },
    { "adaptive",
      "# single frequencies that get far too loud (notes repeated hundreds of times a second) are turned down by themselves, not the whole mix with them. 1 or 0\n"
      "#adaptive = 0\n" },
    { "governor",
      "# load governor: when the cpu can't keep up, fewer notes per key than `layers` until it can again. 1 or 0\n"
      "#governor = 0\n" },
    { "limit",
      "# sharkmidi only, also when it plays with another synth: notes for every sample (1/48000 s) that a key gets at most, 1 to 32. the quietest notes go first,\n"
      "# the higher this is the more of them stay. 0: all notes go to the synth\n"
      "#limit = 2\n" },
};
#define NUM_SETTINGS (int)(sizeof(settingLines) / sizeof(*settingLines))

// which: a bit for each of settingLines
static void settings_text(char* out, size_t size, const char* head, unsigned which)
{
    size_t n = (size_t)snprintf(out, size, "%s", head);
    for (int i = 0; i < NUM_SETTINGS && n < size; i++)
        if (which >> i & 1) n += (size_t)snprintf(out + n, size - n, "\n%s", settingLines[i].text);
}

static int settings_write(const char* path, const char* mode, const char* text)
{
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide[4096], how[8];
    FILE* f = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096) && MultiByteToWideChar(CP_UTF8, 0, mode, -1, how, 8) ? _wfopen(wide, how) : NULL;
#else
    FILE* f = fopen(path, mode);
#endif
    if (!f) return 0;
    const int ok = fputs(text, f) >= 0;
    return fclose(f) == 0 && ok;
}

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

// missing: a bit for each of settingLines that is not in there, not even commented out. openEnd: the last line has no end
static int read_settings(const char* path, unsigned* missing, int* openEnd)
{
    *missing = 0;
    *openEnd = 0;
    FILE* f = font_open(path);
    if (!f) return 0;
    char line[4096];
    unsigned seen = 0;
    const int first = fgetc(f), utf16 = first == 0xff || first == 0xfe; // notepad can save that. it can't be read, and must not be added to
    rewind(f);
    while (fgets(line, sizeof(line), f))
    {
        char *name = trim(line), *value = strchr(name, '=');
        if (!value) continue;
        const int off = *name == '#';
        *value++ = 0;
        while (*name == '#') name++;
        name = trim(name);
        for (int i = 0; i < NUM_SETTINGS; i++)
            if (!strcmp(name, settingLines[i].name)) seen |= 1u << i;
        if (off) continue;
        value = trim(value);
        if (!strcmp(name, "font")) add_font(path, value);
        else if (!strcmp(name, "layers")) settings.layers = atoi(value);
        else if (!strcmp(name, "buffer")) settings.buffer = atoi(value) > 0 ? atoi(value) : 1;
        else if (!strcmp(name, "effects")) settings.effects = atoi(value) != 0;
        else if (!strcmp(name, "stamps")) settings.stamps = atoi(value) != 0;
        else if (!strcmp(name, "adaptive")) settings.adaptive = atoi(value) != 0;
        else if (!strcmp(name, "aggressive_convolution")) settings.aggressiveConvolution = !strcmp(value, "true") || atoi(value) != 0;
        else if (!strcmp(name, "linear_coalesce")) settings.linearCoalesce = !strcmp(value, "true") || atoi(value) != 0;
        else if (!strcmp(name, "full_velocity")) settings.fullVelocity = !strcmp(value, "true") || atoi(value) != 0;
        else if (!strcmp(name, "governor")) settings.governor = atoi(value) != 0;
        else if (!strcmp(name, "limit")) settings.limit = atoi(value);
        else if (!strcmp(name, "volume")) settings.volume = (float)atof(value);
        else SYNTH_WARN("sharksynth: %s: there is no setting \"%s\"\n", path, name);
    }
    if (!ferror(f) && !utf16)
    {
        *missing = ~seen & ((1u << NUM_SETTINGS) - 1);
        *openEnd = fseek(f, -1, SEEK_END) == 0 && fgetc(f) != '\n';
    }
    fclose(f);
    return 1;
}

// settings that are newer than the file, or were removed from it
static void add_missing(const char* path, unsigned missing, int openEnd)
{
    char text[4096], names[256] = "";
    settings_text(text, sizeof(text), openEnd ? "\n" : "", missing);
    for (int i = 0; i < NUM_SETTINGS; i++)
        if (missing >> i & 1) snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s%s", *names ? ", " : "", settingLines[i].name);
    if (settings_write(path, "a", text)) SYNTH_LOG("sharksynth: added to %s, commented out: %s\n", path, names);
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

// reads the file, and adds what it lacks if it is the usual one. path: where it is, usual: that is the usual place, and there is a folder to make it in. returns whether it is there, what is not
// in it has its default
static int settings_load(char* path, size_t size, int* usual)
{
    clear_fonts();
    settings.layers = 32;
    settings.buffer = 0;
    settings.effects = 1;
    settings.stamps = 1;
    settings.adaptive = 0;
    settings.aggressiveConvolution = 1;
    settings.linearCoalesce = 0;
    settings.fullVelocity = 0;
    settings.governor = 0;
    settings.limit = 2;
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
    unsigned missing;
    int openEnd;
    const int there = read_settings(path, &missing, &openEnd);
    if (missing && *usual) add_missing(path, missing, openEnd);
    settings.layers = settings.layers < 1 ? 1 : settings.layers > MAXL ? MAXL : settings.layers;
    if (settings.buffer) settings.buffer = settings.buffer < 11 ? 11 : settings.buffer > 170 ? 170 : settings.buffer;
    settings.volume = settings.volume < 0.f ? 0.f : settings.volume > 4.f ? 4.f : settings.volume;
    return there;
}

static void settings_switches(void) // the ones that can change while it plays
{
    atomic_store(&stampsEnabled, settings.stamps);
    atomic_store(&aggressiveConvolution, settings.aggressiveConvolution);
    atomic_store(&linearCoalesce, settings.linearCoalesce);
    atomic_store(&spikesEnabled, settings.adaptive);
    atomic_store(&governorEnabled, settings.governor);
    synthFullVelocity = settings.fullVelocity;
}
static float settings_volume(void) { return 0.7f * settings.volume; }                                  // for audioSettings.volume
static int settings_frames(void) { return (settings.buffer * RATE / 1000 + BLOCK - 1) / BLOCK * BLOCK; } // for audioEngine.playTarget
#endif
