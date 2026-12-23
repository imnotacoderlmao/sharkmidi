// sfz.h - loads an .sfz file into the same form as an .sf2, as one instrument (bank 0, program 0).
//
// the paths in there were mostly written on windows: they have backslashes, and upper and lower case is not always as the files have it. see sfz_find.
// what the synth has no counterpart for is left out: round robins (the first one is taken), release and controller triggered samples, key switches (the
// default one is taken), and everything that a controller would change while a note plays
#ifndef SHARKSYNTH_SFZ_H
#define SHARKSYNTH_SFZ_H
#include <ctype.h>
#include <dirent.h>
#include <strings.h>
#include "fonts.h"
#include "../audio_io.h"

#define SFZ_MAX_INCLUDES 32
#define SFZ_ONE_SHOT_RELEASE 100.f // seconds, for samples that don't care about the end of the note

typedef struct
{
    int file;                   // index in Sfz.files, -1: none
    int lokey, hikey, lovel, hivel, keycenter, keytrack; // keycenter -1: as the sample says
    float tune, volume, extraVolume[3], amplitude, pan, veltrack; // extraVolume: global_, master_ and group_volume
    int transpose;
    int64_t offset, end, loopStart, loopEnd; // -1: not given
    int loopMode;               // -1: as the sample says, 3: one shot
    uint32_t group, offBy;
    float delay, attack, hold, decay, sustain, release;
    float cutoff, resonance;
    int lowpass;
    float filDepth, filDelay, filAttack, filHold, filDecay, filSustain, filRelease;
    int skip;                   // has no counterpart
    int swLast;                 // -1: does not care
    int seqPosition;
    float lorand;
    uint8_t locc[128], hicc[128];
} SfzRegion;

typedef struct { char* name; char* path; AudioFile sound; size_t at; int used, ok; } SfzFile;
typedef struct { char* name; char* value; } SfzDefine;

typedef struct
{
    char* dir;                  // of the .sfz, with a slash at the end, or empty
    char* defaultPath;
    SfzDefine* defines;
    int numDefines;
    SfzFile* files;
    int numFiles, capFiles;
    int* table;                 // files by name, a hash table
    int tableSize;
    SfzRegion* regions;
    int numRegions, capRegions;
    SfzRegion level[4];         // global, master, group, region
    int at;                     // the level opcodes go to, 4: <control>, 5: a header that is ignored
    int noteOffset, octaveOffset, swDefault, swFirst;
    uint8_t cc[128];
    int depth;
    _Atomic int next;           // for the threads that decode
} Sfz;

// ---- finding files ----------------------------------------------------------------------------------------------------------------
static int sfz_readable(const char* path)
{
    DIR* d = opendir(path); // fopen opens folders too
    if (d) { closedir(d); return 0; }
    FILE* f = font_open(path);
    if (f) fclose(f);
    return f != NULL;
}

// the folder that was looked through last, mostly the samples are all in one
typedef struct { char* path; char** names; int num; } SfzFolder;

static void sfz_folder_free(SfzFolder* f)
{
    for (int i = 0; i < f->num; i++) free(f->names[i]);
    free(f->names);
    free(f->path);
    *f = (SfzFolder){0};
}

static int sfz_folder_open(SfzFolder* f, const char* path)
{
    if (f->path && !strcmp(f->path, path)) return 1;
    sfz_folder_free(f);
    DIR* d = opendir(*path ? path : ".");
    if (!d) return 0;
    int cap = 0;
    for (struct dirent* e; (e = readdir(d));)
    {
        if (f->num == cap)
        {
            char** grown = realloc(f->names, (size_t)(cap = cap * 2 + 64) * sizeof(*grown));
            if (!grown) break;
            f->names = grown;
        }
        if ((f->names[f->num] = strdup(e->d_name))) f->num++;
    }
    closedir(d);
    f->path = strdup(path);
    return f->path != NULL;
}

// the file that `name` means, seen from the folder dir. NULL when there is none
static char* sfz_find(const char* dir, const char* name)
{
    static _Thread_local SfzFolder folder;
    if (!dir) { sfz_folder_free(&folder); return NULL; } // to clean up
    const size_t n = strlen(dir), size = n + strlen(name) + 2;
    char* path = malloc(size);
    if (!path) return NULL;
    snprintf(path, size, "%s%s", dir, name);
    for (char* p = path + n; *p; p++)
        if (*p == '\\') *p = '/';
    if (sfz_readable(path)) return path;

    // one part of the path after the other: as it is written, or else the one that is the same but for upper and lower case
    size_t from = n;
    while (path[from] == '/') from++;
    while (path[from])
    {
        const size_t len = strcspn(path + from, "/");
        char* part = path + from;
        const char after = part[len];
        if (len && !(len == 1 && part[0] == '.') && !(len == 2 && part[0] == '.' && part[1] == '.'))
        {
            char* parent = strdup(path);
            if (!parent) break;
            parent[from] = 0;
            const int open = sfz_folder_open(&folder, parent);
            free(parent);
            if (!open) { free(path); return NULL; }
            const char* found = NULL;
            for (int i = 0; i < folder.num; i++)
            {
                if (strlen(folder.names[i]) != len || strncasecmp(folder.names[i], part, len)) continue;
                found = folder.names[i];
                if (!strncmp(found, part, len)) break; // exactly this one
            }
            if (!found) { free(path); return NULL; }
            memcpy(part, found, len);
        }
        from += len;
        if (!after) break;
        while (path[from] == '/') from++;
    }
    if (sfz_readable(path)) return path;
    free(path);
    return NULL;
}

// ---- the text --------------------------------------------------------------------------------------------------------------------
static char* sfz_copy(const char* s, size_t n) // strndup, windows has none
{
    char* copy = malloc(n + 1);
    if (!copy) return NULL;
    memcpy(copy, s, n);
    copy[n] = 0;
    return copy;
}

static uint32_t sfz_hash(const char* s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static int sfz_file(Sfz* z, const char* name) // its index in files
{
    if (z->numFiles * 2 >= z->tableSize)
    {
        const int size = z->tableSize ? z->tableSize * 2 : 1024;
        int* table = malloc((size_t)size * sizeof(*table));
        feed_need(table);
        for (int i = 0; i < size; i++) table[i] = -1;
        for (int i = 0; i < z->numFiles; i++)
        {
            uint32_t h = sfz_hash(z->files[i].name) & (uint32_t)(size - 1);
            while (table[h] >= 0) h = (h + 1) & (uint32_t)(size - 1);
            table[h] = i;
        }
        free(z->table);
        z->table = table;
        z->tableSize = size;
    }
    uint32_t h = sfz_hash(name) & (uint32_t)(z->tableSize - 1);
    for (; z->table[h] >= 0; h = (h + 1) & (uint32_t)(z->tableSize - 1))
        if (!strcmp(z->files[z->table[h]].name, name)) return z->table[h];
    if (z->numFiles == z->capFiles)
    {
        z->files = realloc(z->files, (size_t)(z->capFiles = z->capFiles * 2 + 64) * sizeof(*z->files));
        feed_need(z->files);
    }
    z->files[z->numFiles] = (SfzFile){ .name = strdup(name) };
    feed_need(z->files[z->numFiles].name);
    return z->table[h] = z->numFiles++;
}

static int sfz_note(const Sfz* z, const char* v) // a number, or a name like c#4 (c4 is 60)
{
    int note;
    if (isalpha((unsigned char)*v))
    {
        static const int8_t steps[7] = { 9, 11, 0, 2, 4, 5, 7 }; // a to g
        const int c = tolower((unsigned char)*v++) - 'a';
        if (c > 6) return -1;
        note = steps[c];
        if (*v == '#') { note++; v++; }
        else if (*v == 'b') { note--; v++; }
        if (*v != '-' && !isdigit((unsigned char)*v)) return -1;
        note += (atoi(v) + 1) * 12;
    }
    else note = atoi(v);
    return note < 0 ? note : note + z->noteOffset + 12 * z->octaveOffset;
}

static void sfz_defaults(SfzRegion* r)
{
    *r = (SfzRegion){ .file = -1, .hikey = 127, .hivel = 127, .keycenter = 60, .keytrack = 100, .amplitude = 100.f, .veltrack = 100.f, .end = -1,
                      .loopStart = -1, .loopEnd = -1, .loopMode = -1, .sustain = 100.f, .release = 0.001f, .lowpass = 1, .filSustain = 100.f,
                      .swLast = -1, .seqPosition = 1 };
    memset(r->hicc, 127, sizeof(r->hicc));
}

static int sfz_cc(const char* name, const char* prefix) // the number after the prefix, -1 when it does not start with it
{
    const size_t n = strlen(prefix);
    if (strncmp(name, prefix, n) || !isdigit((unsigned char)name[n])) return -1;
    const int cc = atoi(name + n);
    return cc < 128 ? cc : -1;
}

static void sfz_opcode(Sfz* z, const char* name, const char* v)
{
    int cc;
    if (z->at == 4)
    {
        if (!strcmp(name, "default_path")) { free(z->defaultPath); z->defaultPath = strdup(v); }
        else if (!strcmp(name, "note_offset")) z->noteOffset = atoi(v);
        else if (!strcmp(name, "octave_offset")) z->octaveOffset = atoi(v);
        else if ((cc = sfz_cc(name, "set_cc")) >= 0) z->cc[cc] = (uint8_t)(atoi(v) & 127);
        return;
    }
    if (z->at > 3) return;
    SfzRegion* r = &z->level[z->at];
    const float f = (float)atof(v);
    #define IS(x) (!strcmp(name, x))
    if (IS("sample"))
    {
        const char* base = z->defaultPath ? z->defaultPath : "";
        const size_t size = strlen(base) + strlen(v) + 1;
        char* full = malloc(size);
        feed_need(full);
        snprintf(full, size, "%s%s", *v == '*' ? "" : base, v);
        r->file = sfz_file(z, full);
        free(full);
    }
    else if (IS("key")) { r->lokey = r->hikey = r->keycenter = sfz_note(z, v); }
    else if (IS("lokey")) r->lokey = sfz_note(z, v);
    else if (IS("hikey")) r->hikey = sfz_note(z, v);
    else if (IS("pitch_keycenter")) r->keycenter = !strcmp(v, "sample") ? -1 : sfz_note(z, v);
    else if (IS("lovel")) r->lovel = atoi(v);
    else if (IS("hivel")) r->hivel = atoi(v);
    else if (IS("pitch_keytrack")) r->keytrack = atoi(v);
    else if (IS("transpose")) r->transpose = atoi(v);
    else if (IS("tune") || IS("pitch")) r->tune = f;
    else if (IS("volume") || IS("gain")) r->volume = f;
    else if (IS("global_volume")) r->extraVolume[0] = f;
    else if (IS("master_volume")) r->extraVolume[1] = f;
    else if (IS("group_volume")) r->extraVolume[2] = f;
    else if (IS("amplitude")) r->amplitude = f;
    else if (IS("pan")) r->pan = f;
    else if (IS("amp_veltrack")) r->veltrack = f;
    else if (IS("offset")) r->offset = atoll(v);
    else if (IS("end")) { r->end = atoll(v); if (r->end < 0) r->skip = 1; }
    else if (IS("loop_start") || IS("loopstart")) r->loopStart = atoll(v);
    else if (IS("loop_end") || IS("loopend")) r->loopEnd = atoll(v);
    else if (IS("loop_mode") || IS("loopmode"))
        r->loopMode = !strcmp(v, "one_shot") ? 3 : !strcmp(v, "loop_continuous") ? TSF_LOOPMODE_CONTINUOUS : !strcmp(v, "loop_sustain") ? TSF_LOOPMODE_SUSTAIN : TSF_LOOPMODE_NONE;
    else if (IS("group") || IS("polyphony_group")) r->group = (uint32_t)atoll(v);
    else if (IS("off_by") || IS("offby")) r->offBy = (uint32_t)atoll(v);
    else if (IS("ampeg_delay")) r->delay = f;
    else if (IS("ampeg_attack")) r->attack = f;
    else if (IS("ampeg_hold")) r->hold = f;
    else if (IS("ampeg_decay")) r->decay = f;
    else if (IS("ampeg_sustain")) r->sustain = f;
    else if (IS("ampeg_release")) r->release = f;
    else if (IS("cutoff")) r->cutoff = f;
    else if (IS("resonance")) r->resonance = f;
    else if (IS("fil_type") || IS("filtype")) r->lowpass = !strncmp(v, "lpf", 3);
    else if (IS("fileg_depth")) r->filDepth = f;
    else if (IS("fileg_delay")) r->filDelay = f;
    else if (IS("fileg_attack")) r->filAttack = f;
    else if (IS("fileg_hold")) r->filHold = f;
    else if (IS("fileg_decay")) r->filDecay = f;
    else if (IS("fileg_sustain")) r->filSustain = f;
    else if (IS("fileg_release")) r->filRelease = f;
    else if (IS("trigger")) r->skip = strcmp(v, "attack") && strcmp(v, "first");
    else if (IS("seq_position")) r->seqPosition = atoi(v);
    else if (IS("lorand")) r->lorand = f;
    else if (IS("sw_default")) z->swDefault = sfz_note(z, v);
    else if (IS("sw_last"))
    {
        r->swLast = sfz_note(z, v);
        if (z->swFirst < 0) z->swFirst = r->swLast;
    }
    else if (IS("sw_down")) r->skip = 1;
    else if ((cc = sfz_cc(name, "locc")) >= 0) r->locc[cc] = (uint8_t)(atoi(v) & 127);
    else if ((cc = sfz_cc(name, "hicc")) >= 0) r->hicc[cc] = (uint8_t)(atoi(v) & 127);
    else if (!strncmp(name, "on_locc", 7) || !strncmp(name, "on_hicc", 7) || !strncmp(name, "start_locc", 10) || !strncmp(name, "start_hicc", 10)) r->skip = 1;
    #undef IS
}

static void sfz_region_done(Sfz* z)
{
    if (z->at != 3) return;
    if (z->numRegions == z->capRegions)
    {
        z->regions = realloc(z->regions, (size_t)(z->capRegions = z->capRegions * 2 + 256) * sizeof(*z->regions));
        feed_need(z->regions);
    }
    z->regions[z->numRegions++] = z->level[3];
}

static void sfz_header(Sfz* z, const char* name)
{
    sfz_region_done(z);
    z->at = 5;
    if (!strcmp(name, "control")) z->at = 4;
    else if (!strcmp(name, "global")) z->at = 0;
    else if (!strcmp(name, "master")) z->at = 1;
    else if (!strcmp(name, "group")) z->at = 2;
    else if (!strcmp(name, "region")) z->at = 3;
    if (z->at == 0) sfz_defaults(&z->level[0]);
    else if (z->at < 4) z->level[z->at] = z->level[z->at - 1];
    for (int i = z->at + 1; i < 4 && z->at < 3; i++) z->level[i] = z->level[z->at]; // a region right below a <global> or <master>
}

// [p, end) with the $variables put in
static char* sfz_expand(const Sfz* z, const char* p, const char* end)
{
    size_t n = 0, cap = (size_t)(end - p) + 64;
    char* out = malloc(cap);
    feed_need(out);
    while (p < end)
    {
        const SfzDefine* best = NULL;
        size_t len = 0;
        for (int i = 0; *p == '$' && i < z->numDefines; i++) // the longest name that fits
        {
            const size_t l = strlen(z->defines[i].name);
            if (l > len && l <= (size_t)(end - p) && !strncmp(p, z->defines[i].name, l)) { best = &z->defines[i]; len = l; }
        }
        const char* from = best ? best->value : p;
        const size_t add = best ? strlen(best->value) : 1;
        if (n + add + 1 > cap) { out = realloc(out, cap = (n + add) * 2 + 1); feed_need(out); }
        memcpy(out + n, from, add);
        n += add;
        p += best ? len : 1;
    }
    out[n] = 0;
    return out;
}

static int sfz_blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static void sfz_text(Sfz* z, const char* p);

static const char* sfz_directive(Sfz* z, const char* p)
{
    const char* line = p + strcspn(p, "\r\n");
    if (!strncmp(p, "#define", 7) && sfz_blank(p[7]))
    {
        for (p += 7; p < line && sfz_blank(*p); p++) {}
        const char* name = p;
        while (p < line && !sfz_blank(*p)) p++;
        const char* nameEnd = p;
        while (p < line && sfz_blank(*p)) p++;
        const char* value = p;
        while (p < line && !sfz_blank(*p)) p++; // several can be in one line
        if (*name == '$' && nameEnd - name > 1)
        {
            char* n = sfz_copy(name, (size_t)(nameEnd - name));
            char* v = sfz_expand(z, value, p);
            feed_need(n);
            int i = 0;
            while (i < z->numDefines && strcmp(z->defines[i].name, n)) i++;
            if (i < z->numDefines) { free(z->defines[i].name); free(z->defines[i].value); }
            else
            {
                z->defines = realloc(z->defines, (size_t)++z->numDefines * sizeof(*z->defines));
                feed_need(z->defines);
            }
            z->defines[i] = (SfzDefine){ n, v };
        }
        return p;
    }
    if (!strncmp(p, "#include", 8))
    {
        const char* a = memchr(p, '"', (size_t)(line - p));
        const char* b = a ? memchr(a + 1, '"', (size_t)(line - a - 1)) : NULL;
        if (b)
        {
            char* name = sfz_expand(z, a + 1, b);
            char* path = sfz_find(z->dir, name);
            size_t size;
            char* text = path && z->depth < SFZ_MAX_INCLUDES ? font_read_file(path, &size) : NULL;
            if (text) { z->depth++; sfz_text(z, text); z->depth--; }
            else SYNTH_WARN("sfz: can't include %s\n", name);
            free(text);
            free(path);
            free(name);
            return b + 1;
        }
    }
    return line;
}

static void sfz_text(Sfz* z, const char* p)
{
    if (!strncmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    while (*p)
    {
        if (sfz_blank(*p)) { p++; continue; }
        if (p[0] == '/' && p[1] == '/') { p += strcspn(p, "\r\n"); continue; }
        if (p[0] == '/' && p[1] == '*')
        {
            const char* e = strstr(p + 2, "*/");
            if (!e) return;
            p = e + 2;
            continue;
        }
        if (*p == '#') { p = sfz_directive(z, p); continue; }
        if (*p == '<')
        {
            const size_t n = strcspn(p + 1, ">\r\n");
            char name[32];
            snprintf(name, sizeof(name), "%.*s", (int)(n < 31 ? n : 31), p + 1);
            sfz_header(z, name);
            p += 1 + n + (p[1 + n] == '>');
            continue;
        }
        const char* eq = p + strcspn(p, "= \t\r\n<");
        if (*eq != '=') { p = eq > p ? eq : p + 1; continue; } // no opcode
        const char* v = eq + 1;
        // the value goes on, spaces and all, until the next opcode, header, comment or line
        const char* e = v;
        while (*e && *e != '\r' && *e != '\n' && *e != '<' && !(e[0] == '/' && e[1] == '/' && (e == v || sfz_blank(e[-1])))) e++;
        for (const char* q = v; q < e; q++)
        {
            if (*q != '=') continue;
            const char* w = q;
            while (w > v && !sfz_blank(w[-1])) w--;
            if (w == v || w == q) continue; // it is part of the value
            e = w;
            break;
        }
        const char* next = e;
        while (e > v && sfz_blank(e[-1])) e--;
        char* name = sfz_expand(z, p, eq);
        char* value = sfz_expand(z, v, e);
        for (char* c = name; *c; c++) *c = (char)tolower((unsigned char)*c);
        sfz_opcode(z, name, value);
        free(name);
        free(value);
        p = next;
    }
}

// ---- the samples ------------------------------------------------------------------------------------------------------------------
static void* sfz_decode_thread(void* arg)
{
    Sfz* z = arg;
    for (int i; (i = atomic_fetch_add(&z->next, 1)) < z->numFiles;)
    {
        SfzFile* f = &z->files[i];
        if (!f->used || *f->name == '*') continue; // *: a wave the player makes, like *sine
        f->path = sfz_find(z->dir, f->name);
        size_t size = 0;
        void* data = f->path ? font_read_file(f->path, &size) : NULL;
        f->ok = data && AudioFile_Decode(data, size, &f->sound);
        free(data);
    }
    sfz_find(NULL, NULL);
    return NULL;
}

static int sfz_plays(const Sfz* z, const SfzRegion* r)
{
    if (r->skip || r->file < 0 || r->hikey < 0 || r->hikey < r->lokey || r->hivel < r->lovel || r->hivel < 1) return 0;
    if (r->seqPosition > 1 || r->lorand > 0.f) return 0;
    if (r->swLast >= 0 && r->swLast != (z->swDefault >= 0 ? z->swDefault : z->swFirst)) return 0;
    for (int i = 0; i < 128; i++)
        if (z->cc[i] < r->locc[i] || z->cc[i] > r->hicc[i]) return 0;
    return 1;
}

static float sfz_dB(float gain) { return gain > 1e-5f ? 20.f * log10f(gain) : -100.f; }

// one channel of a sample as a region of the soundfont
static struct tsf_region sfz_convert(const Sfz* z, const SfzRegion* r, int channel, int channels)
{
    const AudioFile* sound = &z->files[r->file].sound;
    const int64_t frames = (int64_t)sound->frames;
    const size_t at = z->files[r->file].at + (size_t)channel * (size_t)(frames + TSF_SAMPLE_PADDING);
    struct tsf_region g;
    tsf_region_clear(&g, TSF_FALSE);
    #define CLAMP(x, lo, hi) ((x) < (lo) ? (lo) : (x) > (hi) ? (hi) : (x))
    g.lokey = (unsigned char)CLAMP(r->lokey, 0, 127);
    g.hikey = (unsigned char)CLAMP(r->hikey, 0, 127);
    g.lovel = (unsigned char)CLAMP(r->lovel, 0, 127);
    g.hivel = (unsigned char)CLAMP(r->hivel, 0, 127);
    g.sample_rate = sound->rate;
    g.pitch_keycenter = r->keycenter >= 0 ? r->keycenter : sound->rootKey >= 0 ? sound->rootKey : 60;
    g.pitch_keytrack = r->keytrack;
    g.transpose = r->transpose;
    g.tune = (int)lrintf(r->tune);

    // attenuation can't be below 0, what is louder goes to boost
    float volume = r->volume + r->extraVolume[0] + r->extraVolume[1] + r->extraVolume[2] + sfz_dB(r->amplitude * 0.01f);
    const float pan = CLAMP(r->pan, -100.f, 100.f) * 0.01f;
    if (channels == 1) g.pan = pan * 0.5f;
    else
    {
        g.pan = channel ? 0.5f : -0.5f;
        if (channel ? pan < 0.f : pan > 0.f) volume += sfz_dB(1.f - fabsf(pan));
    }
    g.attenuation = volume < 0.f ? -volume : 0.f;
    g.boost = volume > 0.f ? volume : 0.f;
    for (int i = 0; i < TSF_LIVE_MODS; i++) g.live[i] = tsf_live_mods[i].modAmount;
    g.live[TSF_LIVE_VELOCITY] *= CLAMP(r->veltrack, 0.f, 100.f) * 0.01f;

    int64_t end = r->end >= 0 && r->end + 1 < frames ? r->end + 1 : frames;
    const int64_t offset = CLAMP(r->offset, 0, end - 1);
    int64_t loopStart = r->loopStart >= 0 ? r->loopStart : sound->hasLoop ? sound->loopStart : 0;
    int64_t loopEnd = r->loopEnd >= 0 ? r->loopEnd : sound->hasLoop ? sound->loopEnd : frames - 1;
    int mode = r->loopMode >= 0 ? r->loopMode : sound->hasLoop || r->loopEnd > 0 ? TSF_LOOPMODE_CONTINUOUS : TSF_LOOPMODE_NONE;
    if (loopEnd > frames - 1) loopEnd = frames - 1;
    if (mode != 3 && (loopStart >= loopEnd || mode == TSF_LOOPMODE_NONE)) { mode = TSF_LOOPMODE_NONE; loopStart = loopEnd = 0; }
    if (mode == TSF_LOOPMODE_CONTINUOUS || mode == TSF_LOOPMODE_SUSTAIN) { if (end <= loopEnd) end = loopEnd + 1; }
    else loopStart = loopEnd = 0;
    g.loop_mode = mode == 3 ? TSF_LOOPMODE_NONE : mode;
    g.offset = (unsigned int)(at + (size_t)offset);
    g.end = (unsigned int)(at + (size_t)end);
    g.loop_start = (unsigned int)(at + (size_t)loopStart);
    g.loop_end = (unsigned int)(at + (size_t)loopEnd);

    g.ampenv = (struct tsf_envelope){ r->delay, r->attack, r->hold, r->decay, CLAMP(r->sustain, 0.f, 100.f) * 0.01f, r->release, 0.f, 0.f };
    if (mode == 3) g.ampenv.release = SFZ_ONE_SHOT_RELEASE;
    if (g.ampenv.release < TSF_MINRELEASETIME) g.ampenv.release = TSF_MINRELEASETIME;
    g.modenv = (struct tsf_envelope){ r->filDelay, r->filAttack, r->filHold, r->filDecay, CLAMP(r->filSustain, 0.f, 100.f) * 0.01f, r->filRelease, 0.f, 0.f };
    g.delayModLFO = g.delayVibLFO = 0.f;
    if (r->cutoff > 0.f && r->lowpass)
    {
        const float cents = 1200.f * log2f(r->cutoff / 8.176f);
        g.initialFilterFc = (int)CLAMP(cents, 1500.f, 13500.f);
        g.initialFilterQ = (int)(CLAMP(r->resonance, 0.f, 96.f) * 10.f);
        g.modEnvToFilterFc = (int)CLAMP(r->filDepth, -12000.f, 12000.f);
    }
    #undef CLAMP
    g.steady.cutoff = (float)g.initialFilterFc;
    g.steady.modEnvToCutoff = (float)g.modEnvToFilterFc;
    g.steady.end = (int)g.end;
    g.steady.plain = 1;
    return g;
}

static tsf* sfz_build(Sfz* z, const char* path)
{
    int kept = 0, missing = 0;
    for (int i = 0; i < z->numRegions; i++)
    {
        SfzRegion* r = &z->regions[i];
        if (!sfz_plays(z, r)) continue;
        z->files[r->file].used = 1;
        z->regions[kept++] = *r;
    }
    SYNTH_LOG("%s: %d of %d regions can be played\n", path, kept, z->numRegions);
    z->numRegions = kept;
    if (!kept) return NULL;

    pthread_t threads[16];
    int num = SDL_GetCPUCount() - 1, started = 0;
    for (; started < num && started < 16; started++)
        if (pthread_create(&threads[started], NULL, sfz_decode_thread, z) != 0) break;
    sfz_decode_thread(z);
    for (int i = 0; i < started; i++) pthread_join(threads[i], NULL);

    // all samples one after the other, the channels of a stereo one too
    size_t total = 0;
    for (int i = 0; i < z->numFiles; i++)
    {
        SfzFile* f = &z->files[i];
        if (!f->used) continue;
        if (!f->ok)
        {
            if (missing++ < 5) SYNTH_WARN("sfz: %s %s\n", f->path || *f->name == '*' ? "can't play (only wav and flac)" : "can't find", f->name);
            continue;
        }
        f->at = total;
        total += (size_t)(f->sound.frames + TSF_SAMPLE_PADDING) * (f->sound.channels > 1 ? 2 : 1);
    }
    if (missing > 5) SYNTH_WARN("sfz: and %d more\n", missing - 5);
    if (!total) return NULL;
    if (total > FONT_MAX_SAMPLES) { SYNTH_WARN("%s is too big, there is room for 2 billion samples\n", path); return NULL; }

    tsf* font = calloc(1, sizeof(*font));
    feed_need(font);
    font->fontSamples = malloc((total + TSF_SAMPLE_PADDING) * sizeof(short));
    font->presets = calloc(1, sizeof(*font->presets));
    struct tsf_region* regions = malloc((size_t)kept * 2 * sizeof(*regions));
    if (!font->fontSamples || !font->presets || !regions)
    {
        SYNTH_WARN("out of memory for %s\n", path);
        free(regions);
        tsf_close(font);
        return NULL;
    }
    memset(font->fontSamples + total, 0, TSF_SAMPLE_PADDING * sizeof(short));
    for (int i = 0; i < z->numFiles; i++)
    {
        SfzFile* f = &z->files[i];
        if (!f->ok) continue;
        const uint64_t frames = f->sound.frames;
        const uint32_t stride = f->sound.channels;
        for (uint32_t c = 0; c < (stride > 1 ? 2u : 1u); c++)
        {
            short* to = font->fontSamples + f->at + (size_t)c * (size_t)(frames + TSF_SAMPLE_PADDING);
            const int16_t* from = f->sound.pcm + c;
            for (uint64_t k = 0; k < frames; k++) to[k] = from[k * stride];
            memset(to + frames, 0, TSF_SAMPLE_PADDING * sizeof(short));
            tsf_prefilter(to, (unsigned int)frames);
        }
        free(f->sound.pcm);
        f->sound.pcm = NULL;
    }
    int n = 0;
    for (int i = 0; i < kept; i++)
    {
        const SfzRegion* r = &z->regions[i];
        if (!z->files[r->file].ok) continue;
        // sounds that cut each other off are a class. "off_by" can name another group, then the two are one
        uint32_t class = r->group;
        if (r->offBy) class = r->group && r->group < r->offBy ? r->group : r->offBy;
        else
        {
            int named = 0;
            for (int k = 0; class && k < kept && !named; k++) named = z->regions[k].offBy == class;
            if (!named) class = 0;
        }
        const int channels = z->files[r->file].sound.channels > 1 ? 2 : 1;
        for (int c = 0; c < channels; c++)
        {
            regions[n] = sfz_convert(z, r, c, channels);
            regions[n++].group = class ? (class - 1) % 255 + 1 : 0;
        }
    }
    font->presetNum = 1;
    font->presets[0].regions = regions;
    font->presets[0].regionNum = n;
    snprintf(font->presets[0].presetName, sizeof(font->presets[0].presetName), "sfz");
    return font;
}

static tsf* sfz_load(const char* path)
{
    size_t size;
    char* text = font_read_file(path, &size);
    if (!text) { SYNTH_WARN("can't open %s\n", path); return NULL; }
    Sfz* z = calloc(1, sizeof(*z));
    feed_need(z);
    size_t dir = strlen(path);
    while (dir && path[dir - 1] != '/' && path[dir - 1] != '\\') dir--;
    z->dir = sfz_copy(path, dir);
    feed_need(z->dir);
    z->at = 5;
    z->swDefault = z->swFirst = -1;
    z->cc[7] = 100;
    z->cc[10] = 64;
    z->cc[11] = 127;
    for (int i = 0; i < 4; i++) sfz_defaults(&z->level[i]);
    sfz_text(z, text);
    sfz_region_done(z);
    free(text);
    tsf* font = sfz_build(z, path);
    sfz_find(NULL, NULL);
    for (int i = 0; i < z->numFiles; i++) { free(z->files[i].name); free(z->files[i].path); free(z->files[i].sound.pcm); }
    for (int i = 0; i < z->numDefines; i++) { free(z->defines[i].name); free(z->defines[i].value); }
    free(z->files);
    free(z->defines);
    free(z->table);
    free(z->regions);
    free(z->defaultPath);
    free(z->dir);
    free(z);
    return font;
}
#endif
