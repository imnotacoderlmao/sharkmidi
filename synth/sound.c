// also thank conmidi for existing
#include "sound.h"
#include "../parse/midistorage.h"
#include "KDMAPI.h"
#include "limit.h"
#include "../misc/console.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

int issynthinitiated = 0, voicefetching = 0;
volatile int limitnotes = LIMIT_USUAL;
static int limitwanted = LIMIT_USUAL; // what it is when it is on

void Sound_Start(void) { limit_reset(); }

void Sound_SetLimit(int perSample)
{
    limitnotes = perSample < 0 ? 0 : perSample > LIMIT_MOST ? LIMIT_MOST : perSample;
    limitwanted = limitnotes ? limitnotes : LIMIT_USUAL;
}

void Sound_ToggleLimit(void)
{
    limitnotes = limitnotes ? 0 : limitwanted;
    if (limitnotes) Console_NoteAs("limit", "at most %d notes for every sample and key", limitnotes);
    else Console_NoteAs("limit", "all notes go to the synth");
}

#define LIMIT_PIECE 65536
static uint8_t* limited; // what limit.h has left of a piece
static size_t limitedSize;

void Sound_Send(const uint8_t* p, const uint8_t* end, double now)
{
    const int perSample = limitnotes;
    while (p < end)
    {
        const uint8_t *from = p, *to = end;
        if (perSample || limit_missing()) // else all of it is sent, as it is
        {
            const uint8_t* q = end - p > LIMIT_PIECE ? p + LIMIT_PIECE : end;
            while (q < end && !(*q & 0x80)) q++; // up to where a run starts
            const size_t need = (size_t)(q - p) + 1;
            if (need > limitedSize)
            {
                uint8_t* more = realloc(limited, need > LIMIT_PIECE + 256 ? need : LIMIT_PIECE + 256);
                if (more) { limited = more; limitedSize = need > LIMIT_PIECE + 256 ? need : LIMIT_PIECE + 256; }
            }
            if (need <= limitedSize)
            {
                uint8_t* last = limit_runs(p, q, limited, now, perSample);
                *last = 0x80; // the end of the last run
                from = limited;
                to = last;
            }
            else to = q;
            p = q;
        }
        else 
            p = end;
        EV_RUNS(from, to, st, third, key,
            const uint32_t head = st | (third << 16);,
            KDMAPI_SendDirectData(head | (key << 8)););
    }
}

static void terminate_stream(void)
{
    if (!issynthinitiated) return;
    KDMAPI_TerminateKDMAPIStream();
    issynthinitiated = 0;
    voicefetching = 0;
}

int Sound_Init(void)
{
    terminate_stream();
    if (!KDMAPI_Setup())
    {
        Console_Warn("This program requires OmniMIDI or a KDMAPI capable synth to have functioning audio!\n");
        return 0;
    }
    KDMAPI_InitializeKDMAPIStream();
    voicefetching = hasvoice;
    issynthinitiated = 1;
    return 1;
}

void Sound_Close(void)
{
    terminate_stream();
    free(limited);
    limited = NULL;
    limitedSize = 0;
    limit_free();
}

void AllNotesOFF(void)
{
    if (!issynthinitiated) return; // the builtin synth plays, there may be no KDMAPI at all
    for (int channel = 0; channel < 16; channel++)
        KDMAPI_SendDirectData((uint32_t)(0xB0 | channel) | (0x7B << 8));
}