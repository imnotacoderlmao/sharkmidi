// load.h - several soundfonts as one: the first one that has an instrument is the one that plays it
#ifndef SHARKSYNTH_LOAD_H
#define SHARKSYNTH_LOAD_H
#include <strings.h>
#include "fonts.h"
#include "sfz.h"

static const char* extension(const char* path)
{
    const char* dot = strrchr(path, '.');
    return dot && !strpbrk(dot, "/\\") ? dot : "";
}

static int font_is(const char* path)
{
    const char* e = extension(path);
    return !strcasecmp(e, ".sf2") || !strcasecmp(e, ".sfz");
}

// for AUDIO_CMD_SF, NULL when none of them could be loaded. loaded: which ones could, may be NULL
static tsf* fonts_load(char* const* paths, int count, uint8_t* loaded)
{
    tsf* font = NULL;
    for (int i = 0; i < count; i++)
    {
        SYNTH_STEP("\nloading %s\n", paths[i]);
        const double start = get_time();
        tsf* next = strcasecmp(extension(paths[i]), ".sfz") ? sf2_load(paths[i]) : sfz_load(paths[i]);
        if (!next) continue;
        const int all = next->presetNum;
        int used = all;
        if (!font) font = next;
        else used = font_add(font, next);
        if (used < 0) { SYNTH_WARN("out of memory for this one\n"); continue; }
        if (loaded) loaded[i] = 1;
        SYNTH_STEP("%s: %d of its %d instruments are used, took %.2f s\n", paths[i], used, all, get_time() - start);
    }
    if (font) tsf_set_output(font, TSF_STEREO_INTERLEAVED, RATE, FONT_GAIN_DB);
    return font;
}
#endif
