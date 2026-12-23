// fonts.h - loads .sf2 files, and makes one soundfont of several: the first one that has an instrument plays it
#ifndef SHARKSYNTH_FONTS_H
#define SHARKSYNTH_FONTS_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tsf.h"

#define FONT_GAIN_DB -10.f
#define FONT_MAX_SAMPLES 0x7FFFFF00u // positions in the samples are signed 32 bit numbers in places

static FILE* font_open(const char* path) // glfw gives utf-8
{
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096)) return _wfopen(wide, L"rb");
#endif
    return fopen(path, "rb");
}

static void* font_read_file(const char* path, size_t* size) // with a zero after the end
{
    FILE* f = font_open(path);
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    if (fseek(f, 0, SEEK_END) == 0)
    {
        const long end = ftell(f);
        if (end > 0) cap = (size_t)end + 1;
        fseek(f, 0, SEEK_SET);
    }
    char* data = malloc(cap + 1);
    while (data)
    {
        const size_t got = fread(data + n, 1, cap - n, f);
        n += got;
        if (got == 0) break;
        if (n < cap) continue;
        char* grown = realloc(data, (cap *= 2) + 1);
        if (!grown) { free(data); data = NULL; }
        else data = grown;
    }
    fclose(f);
    if (!data) return NULL;
    data[n] = 0;
    *size = n;
    return data;
}

static tsf* sf2_load(const char* path)
{
    FILE* f = font_open(path);
    if (!f) { SYNTH_WARN("can't open %s\n", path); return NULL; }
    unsigned char head[32];
    if (fread(head, 1, sizeof(head), f) == sizeof(head) && !memcmp(head + 20, "INFOifil", 8))
    {
        fseek(f, 28 + 4, SEEK_SET);
        unsigned char version[2];
        if (fread(version, 1, 2, f) == 2 && version[0] >= 3)
        {
            SYNTH_WARN("%s has compressed samples (sf3), only sf2 is supported\n", path);
            fclose(f);
            return NULL;
        }
    }
    fseek(f, 0, SEEK_SET);
    struct tsf_stream stream = { f, (int (*)(void*, void*, unsigned int))&tsf_stream_stdio_read, (int (*)(void*, unsigned int))&tsf_stream_stdio_skip };
    tsf* font = tsf_load(&stream);
    fclose(f);
    if (!font) SYNTH_WARN("%s is not a soundfont\n", path);
    return font;
}

// samples up to the last one a region uses
static size_t font_samples(const tsf* f)
{
    size_t n = 0;
    for (int p = 0; p < f->presetNum; p++)
        for (int r = 0; r < f->presets[p].regionNum; r++)
        {
            const struct tsf_region* g = &f->presets[p].regions[r];
            if (g->end > n) n = g->end;
            if (g->loop_end > n) n = g->loop_end;
        }
    return n;
}

// puts the instruments of `from` that `to` does not have into it, `from` is gone after that. how many there were, -1: out of memory
static int font_add(tsf* to, tsf* from)
{
    int added = 0;
    for (int p = 0; p < from->presetNum; p++)
        added += tsf_get_presetindex(to, from->presets[p].bank, from->presets[p].preset) < 0;
    if (added)
    {
        const size_t before = font_samples(to) + TSF_SAMPLE_PADDING, more = font_samples(from);
        short* samples = before + more <= FONT_MAX_SAMPLES ? realloc(to->fontSamples, (before + more + TSF_SAMPLE_PADDING) * sizeof(short)) : NULL;
        if (samples) to->fontSamples = samples;
        struct tsf_preset* presets = samples ? realloc(to->presets, (size_t)(to->presetNum + added) * sizeof(*presets)) : NULL;
        if (!presets) { tsf_close(from); return -1; }
        to->presets = presets;
        memset(samples + before - TSF_SAMPLE_PADDING, 0, TSF_SAMPLE_PADDING * sizeof(short));
        memcpy(samples + before, from->fontSamples, more * sizeof(short));
        memset(samples + before + more, 0, TSF_SAMPLE_PADDING * sizeof(short));
        const int had = to->presetNum;
        for (int p = 0; p < from->presetNum; p++)
        {
            struct tsf_preset* preset = &from->presets[p];
            int taken = 0;
            for (int i = 0; i < had && !taken; i++) taken = presets[i].bank == preset->bank && presets[i].preset == preset->preset;
            if (taken) continue;
            for (int r = 0; r < preset->regionNum; r++)
            {
                struct tsf_region* g = &preset->regions[r];
                g->offset += (unsigned int)before;
                g->end += (unsigned int)before;
                g->loop_start += (unsigned int)before;
                g->loop_end += (unsigned int)before;
                g->steady.end = (int)g->end;
            }
            presets[to->presetNum++] = *preset;
            preset->regions = NULL;
        }
    }
    tsf_close(from);
    return added;
}
#endif
