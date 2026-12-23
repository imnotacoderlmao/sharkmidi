#include "renderer.h"
#include <math.h>
#include "shaders.h"
#include "stretch.h"
#include "grid.h"
#include "../parse/midistorage.h"
#include "../parse/parser.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "../misc/util.h"
#include "../playback/playback_thread.h"

// two ways to draw the notes: from the grid (grid.h), and when channels can be bent one by one, as notes can be between rows then
#define MAX_WINDOW_TICKS (1 << 27) // keeps viewStart + WindowTicks inside int range

int WindowTicks = 2000;
int NotesDrawnLastFrame = 0;
int EnableGlow = 1;
int EnableTransparency = 0;
int stationarynotes = 0;
int StationaryBars = 1;
float PortamentoSeconds = 1.0f;
float BendRange = 2.0f; // semitones of a full pitch bend until the file sets the bend range (RPN 0)
int fbWidth = 0, fbHeight = 0, enablepitchbendvisualizations = 0, stretchmeasures = 1;

static GLuint emptyVAO, paletteTex;  // emptyVAO: for draws whose vertex shader makes the vertices
static int paletteUploadPending = 0, isInitialized = 0;
static Stretch stretch;      // the page being drawn, n is 0 when it is not stretched
static int gridValid;        // the grid has the columns of the frame before
static int notesValid;       // the bent notes are the ones of the frame before. at most one of the two is
static int cursorValid;      // the decoder at the cursor is where it was in the frame before

// with more bytes of events in a frame than this the columns are made backwards, see backwards.h. some millions of notes per second are fewer.
// it stays like that for some frames after the last one, because to start the decoder again takes a while
#ifndef FRAME_BYTES
#define FRAME_BYTES (1 << 20)
#define VIEW_BYTES (64 << 20) // the same for a view that is all new
#endif
#define BACK_FRAMES 30

// ---- pitch ----------------------------------------------------------------------------------------------------
// a channel's pitch at the cursor, in semitones: its bend (times the bend range), the fine and coarse tuning. the events come
// from bendArr (the parser collects them) and are applied in tick order up to the cursor tick, from the start when the cursor
// goes back. the shader moves every note of the channel by it, so the whole channel bends at once, whatever the note's
// own time. the shader finds it by the colour index, (track & 15) << 4 | channel, so tracks that share it also share the shift
typedef struct
{
    uint16_t bend, fine;  // 14 bit, 8192 is none
    uint8_t sel[2];       // the selected RPN, msb and lsb (127, 127: none)
    uint8_t data[2];      // data entry msb and lsb
    int8_t coarse;        // semitones
    uint8_t portaOn, portaTime; // CC 65 (64 and up is on), CC 5
    float range;          // semitones for a full bend
} PitchState;
static PitchState* pitchSt;
static int64_t pitchKeys, pitchNext, pitchTick = -1;
static float pitchOut[256];
static float glideSec[256]; // portamento glide time of the channel at the cursor, 0 when it is off

static void pitch_reset(void)
{
    for (int64_t i = 0; i < pitchKeys; i++)
        pitchSt[i] = (PitchState){8192, 8192, {127, 127}, {0, 0}, 0, 0, 0, BendRange};
    memset(pitchOut, 0, sizeof(pitchOut));
    memset(glideSec, 0, sizeof(glideSec));
    pitchNext = 0;
    pitchTick = -1;
}

static void pitch_free(void)
{
    free(pitchSt);
    pitchSt = NULL;
    pitchKeys = 0;
    memset(pitchOut, 0, sizeof(pitchOut));
    memset(glideSec, 0, sizeof(glideSec));
}

static void pitch_init(void)
{
    pitch_free();
    uint32_t maxKey = 0;
    for (int64_t i = 0; i < bendCount; i++)
        if (bendArr[i].key > maxKey) maxKey = bendArr[i].key;
    if (bendCount == 0) return;
    pitchSt = (PitchState*)malloc(((size_t)maxKey + 1) * sizeof(PitchState));
    if (!pitchSt) return;
    pitchKeys = (int64_t)maxKey + 1;
    pitch_reset();
}

static void pitch_apply(const BendEvent* e)
{
    PitchState* s = &pitchSt[e->key];
    switch (e->type)
    {
        case 0:   s->bend = e->value; break;
        case 84: return; // the key the next note glides from, the sweep reads it
        case 65:  s->portaOn = e->value >= 64; break;
        case 5:   s->portaTime = (uint8_t)e->value; break;
        case 101: s->sel[0] = (uint8_t)e->value; break;
        case 100: s->sel[1] = (uint8_t)e->value; break;
        case 6:
        case 38:
            s->data[e->type == 38] = (uint8_t)e->value;
            if (s->sel[0] == 0 && s->sel[1] == 0) s->range = s->data[0] + s->data[1] / 100.0f;                 // semitones, cents
            else if (s->sel[0] == 0 && s->sel[1] == 1) s->fine = (uint16_t)((s->data[0] << 7) | s->data[1]);   // +-100 cents
            else if (s->sel[0] == 0 && s->sel[1] == 2) s->coarse = (int8_t)(s->data[0] - 64);                  // semitones
            break;
    }
    const uint32_t track = trackGroups.data ? e->key >> 4 : 0; // without the track index every note is of track 0
    const uint32_t id = ((track & 15) << 4) | (e->key & 15);
    pitchOut[id] = ((float)((int)s->bend - 8192) / 8192.0f) * s->range + (float)s->coarse + (float)((int)s->fine - 8192) / 8192.0f;
    glideSec[id] = s->portaOn ? (float)(s->portaTime * s->portaTime) / (127.0f * 127.0f) * PortamentoSeconds : 0.0f;
}

// the shift of every channel at tick. 0: no channel is bent or glides
static int pitch_update(int64_t tick)
{
    if (!pitchSt) return 0;
    if (tick < pitchTick) pitch_reset(); // the cursor went back
    pitchTick = tick;
    while (pitchNext < bendCount && bendArr[pitchNext].tick <= tick)
        pitch_apply(&bendArr[pitchNext++]);
    for (int i = 0; i < 256; i++)
        if (pitchOut[i] != 0.0f || glideSec[i] > 0.0f) return 1;
    return 0;
}

// ---- bent notes ---------------------------------------------------------------------------------------------------------
// the notes of the view in the order they start, so a later one is drawn on top. they are in memory here, and what changed since the
// last frame is copied to the same place in the vertex buffer, a chunk at a time. a chunk is not drawn anymore when all its notes ended
// left of the view, and when there are many of those they are taken out
typedef struct
{
    int32_t start;
    int32_t end;         // 0: still sounding
    uint32_t packed;     // keys from where it glides:8 << 24 | colour index:8 << 16 | key:8 << 8 | velocity:8
} Note;
#define CHUNK_SHIFT 12
#define CHUNK_NOTES (1 << CHUNK_SHIFT)
typedef struct
{
    int32_t open;        // notes that still sound
    int32_t maxEnd;      // the last end of the others
    int32_t dirty;       // it is not in the buffer as it is here
} Chunk;
static Note* notes;
static uint32_t noteN, noteCap, noteCompactAt;
static Chunk* chunks;
static uint32_t noteGpuCap;
static GLuint noteShader, noteVAO, noteVBO, frameUBO;
static int64_t portaNext;    // the first event of bendArr the notes have not looked at
static uint32_t* noteBelow;  // the note under it in the stack of its slot, see grid.h

typedef struct
{
    float uMetrics[3];
    int32_t uGlowEnabled;
    int32_t uViewStart;
    int32_t uViewEnd;
    int32_t uCurrentTick;
    int32_t uTransparencyEnabled;
    float uViewFrac;     // ticks the view starts after uViewStart (it starts on a whole pixel)
    float uPad_[3];
    float uPitch[256];   // semitones, by colour index (track & 15) << 4 | channel; the shader reads it as vec4[64]
    float uGlide[256];   // portamento glide in ticks, 0 is none, the same index
    int32_t uStretch[4]; // x: pieces of the page's tick to x map (0: linear), y: measures of the page
    int32_t uPieceT[STRETCH_PIECES][4];
    float uPieceF[STRETCH_PIECES][4];
} FrameUniforms;

static void __attribute__((noinline)) notes_grow(void)
{
    noteCap = noteCap ? noteCap * 2 : 1 << 16;
    notes = (Note*)realloc(notes, (size_t)noteCap * sizeof(Note));
    chunks = (Chunk*)realloc(chunks, (noteCap >> CHUNK_SHIFT) * sizeof(Chunk));
    noteBelow = (uint32_t*)realloc(noteBelow, (size_t)noteCap * sizeof(uint32_t));
    if (!notes || !chunks || !noteBelow) grid_oom();
    for (uint32_t i = 0; i < noteN >> CHUNK_SHIFT; i++)
        chunks[i].dirty = 1; // the buffer is made again too
}

static void notes_free(void)
{
    free(notes);
    free(chunks);
    free(noteBelow);
    notes = NULL;
    chunks = NULL;
    noteBelow = NULL;
    noteN = noteCap = noteGpuCap = 0;
    notesValid = 0;
    glBindBuffer(GL_ARRAY_BUFFER, noteVBO);
    glBufferData(GL_ARRAY_BUFFER, 0, NULL, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// CC 84 (portamento control) up to tick: the key the next note of the channel glides from
static void __attribute__((noinline)) apply_porta(int64_t tick)
{
    for (; portaNext < bendCount && bendArr[portaNext].tick <= tick; portaNext++)
    {
        const BendEvent* e = &bendArr[portaNext];
        if (e->type == 84)
            gkInfo[gk_block(&grid, trackGroups.data ? e->key >> 4 : 0, e->key & 15)].src = (uint8_t)e->value;
    }
}

// the events of one track at one tick
static inline __attribute__((always_inline)) void note_events(Decoder* d, const uint8_t* p, const uint8_t* end, uint32_t track, uint32_t tick)
{
    if (UNLIKELY(portaNext < bendCount && bendArr[portaNext].tick <= (int64_t)tick)) apply_porta(tick);
    while (p < end)
    {
        uint32_t st, velocity;
        p = ev_head(p, &st, &velocity);
        if ((st & 0xE0) != 0x80) // not a note
        {
            do p++; while (!(*p & 0x80));
            continue;
        }
        const uint32_t block = gk_block(d, track, st & 0x0F);
        uint32_t *held = d->held + (size_t)block * 128, *newest = d->extra + (size_t)block * 128;
        GridBlock* info = &gkInfo[block];
        do {
            const uint32_t key = *p++;
            if ((st & 0xF0) == 0x80)
            {
                if (held[key] == 0) continue;
                held[key]--;
                const uint32_t n = newest[key];
                Chunk* c = &chunks[n >> CHUNK_SHIFT];
                notes[n].end = c->maxEnd = tick ? (int32_t)tick : 1;
                c->open--;
                c->dirty = 1;
                newest[key] = noteBelow[n];
                continue;
            }
            if (UNLIKELY((noteN & (CHUNK_NOTES - 1)) == 0))
            {
                if (noteN == noteCap) notes_grow();
                chunks[noteN >> CHUNK_SHIFT] = (Chunk){0, 0, 1};
            }
            chunks[noteN >> CHUNK_SHIFT].open++;
            chunks[noteN >> CHUNK_SHIFT].dirty = 1;
            noteBelow[noteN] = held[key]++ > 0 ? newest[key] : 0;
            newest[key] = noteN;
            const uint32_t from = info->src != 0xFF ? info->src : info->last; // CC 84 first
            const uint32_t glide = from == 0xFF ? 0 : (uint8_t)(from - key);
            info->src = 0xFF;
            info->last = (uint8_t)key;
            notes[noteN++] = (Note){(int32_t)tick, 0, glide << 24 | (uint32_t)info->color << 16 | key << 8 | velocity};
        } while (!(*p & 0x80));
    }
}

static inline uint32_t chunk_count(void) { return (noteN + CHUNK_NOTES - 1) >> CHUNK_SHIFT; }
static inline int chunk_seen(uint32_t i, int viewStart) { return chunks[i].open > 0 || chunks[i].maxEnd >= viewStart; }
static inline uint32_t note_moved(const uint32_t* moved, uint32_t n) { return moved[n >> CHUNK_SHIFT] << CHUNK_SHIFT | (n & (CHUNK_NOTES - 1)); }

// takes the chunks out that are not seen anymore
static void notes_compact(int viewStart)
{
    const uint32_t count = chunk_count();
    uint32_t* moved = (uint32_t*)calloc(count, sizeof(uint32_t)); // where a chunk went
    if (!moved) grid_oom();
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        if (i < count - 1 && !chunk_seen(i, viewStart)) continue; // the last one is still being filled
        moved[i] = n;
        if (n != i)
        {
            memcpy(notes + ((size_t)n << CHUNK_SHIFT), notes + ((size_t)i << CHUNK_SHIFT), CHUNK_NOTES * sizeof(Note));
            chunks[n] = chunks[i];
            chunks[n].dirty = 1;
        }
        const uint32_t used = MIN(noteN - (i << CHUNK_SHIFT), CHUNK_NOTES); // the last one is not full, what is after its notes is garbage
        for (uint32_t k = 0; k < used; k++) // an older note that still sounds has been moved already
            noteBelow[(n << CHUNK_SHIFT) + k] = note_moved(moved, noteBelow[(i << CHUNK_SHIFT) + k]);
        n++;
    }
    for (size_t i = 0; i < (size_t)grid.blocks * 128; i++)
        if (grid.held[i] > 0) grid.extra[i] = note_moved(moved, grid.extra[i]);
    noteN -= (count - n) << CHUNK_SHIFT;
    free(moved);
}

// brings the notes to the view. from: where to start when they can't go on from the frame before
static void notes_update(int viewStart, int viewEnd, int64_t from)
{
    static int lastViewStart, lastViewEnd;
    int64_t jump = -1;
    if (notesValid && viewStart > lastViewEnd) jump = walk_jump(&grid, viewStart);
    if (jump < 0)
    {
        if (walkJumps == 2) notesValid = 0;
        walkJumps = 0;
    }
    if (!notesValid || viewStart < lastViewStart || jump >= 0)
    {
        grid_silence(&grid);
        for (uint32_t i = 0; i < gkBlocks; i++)
            gkInfo[i].last = gkInfo[i].src = 0xFF;
        noteN = 0;
        noteCompactAt = 1 << 16;
        if (jump < 0) portaNext = 0;
        walk_seek(&grid, jump < 0 ? MIN(from, walk_back(viewStart, 0)) : jump);
        notesValid = 1;
    }
    walk_to(&grid, viewEnd, note_events);
    lastViewStart = viewStart;
    lastViewEnd = viewEnd;
    if (noteN < noteCompactAt) return;
    notes_compact(viewStart);
    noteCompactAt = noteN + noteN / 2 + (1 << 16);
}

// the start of the oldest note that is seen
static int64_t notes_oldest(int viewStart)
{
    for (uint32_t i = 0; i < chunk_count(); i++)
        if (chunk_seen(i, viewStart)) return MIN(notes[i << CHUNK_SHIFT].start, viewStart);
    return viewStart;
}

static void notes_upload(void)
{
    glBindBuffer(GL_ARRAY_BUFFER, noteVBO);
    if (noteGpuCap != noteCap)
    {
        noteGpuCap = noteCap;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)noteCap * sizeof(Note), NULL, GL_DYNAMIC_DRAW);
    }
    for (uint32_t i = 0, j, count = chunk_count(); i < count; i = j + 1)
    {
        for (j = i; j < count && chunks[j].dirty; j++) chunks[j].dirty = 0;
        if (j == i) continue;
        const uint32_t first = i << CHUNK_SHIFT, end = MIN(j << CHUNK_SHIFT, noteN);
        glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)first * sizeof(Note), (GLsizeiptr)(end - first) * sizeof(Note), notes + first);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

static void notes_render(int32_t tick, int viewStart, int viewEnd, float viewFrac, float yBottom, float yTop)
{
    notes_upload();
    FrameUniforms u = {
        .uMetrics = { 2.0f / WindowTicks, yBottom, (yTop - yBottom) / 128.0f },
        .uGlowEnabled = EnableGlow,
        .uViewFrac = viewFrac,
        .uViewStart = viewStart,
        .uViewEnd = viewEnd,
        .uCurrentTick = tick,
        .uTransparencyEnabled = EnableTransparency,
        .uStretch = { stretch.n, stretch.bars },
    };
    memcpy(u.uPieceT, stretch.pieceT, sizeof(stretch.pieceT));
    memcpy(u.uPieceF, stretch.pieceF, sizeof(stretch.pieceF));
    memcpy(u.uPitch, pitchOut, sizeof(pitchOut));
    const float ticksPerSec = (float)((double)ppq * bpm / 60.0);
    for (int i = 0; i < 256; i++)
        u.uGlide[i] = glideSec[i] * ticksPerSec;
    glBindBuffer(GL_UNIFORM_BUFFER, frameUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(u), &u);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    glUseProgram(noteShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_1D, paletteTex);
    glBindVertexArray(noteVAO);
    NotesDrawnLastFrame = 0;
    for (uint32_t i = 0, j, count = chunk_count(); i < count; i = j + 1) // chunks next to each other are one draw
    {
        for (j = i; j < count && chunk_seen(j, viewStart); j++) {}
        if (j == i) continue;
        const uint32_t first = i << CHUNK_SHIFT, n = MIN(j << CHUNK_SHIFT, noteN) - first;
        glDrawArraysInstancedBaseInstance(GL_TRIANGLE_STRIP, 0, 4, (GLsizei)n, first);
        NotesDrawnLastFrame += (int)n;
    }
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_1D, 0);
    glUseProgram(0);
}

static void notes_init(void)
{
    noteShader = build_shader(QuadVertSrc, QuadFragSrc);
    glUseProgram(noteShader);
    glUniform1i(glGetUniformLocation(noteShader, "uPalette"), 0);
    glUseProgram(0);

    glGenBuffers(1, &frameUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, frameUBO);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(FrameUniforms), NULL, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, frameUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    glGenVertexArrays(1, &noteVAO);
    glGenBuffers(1, &noteVBO);
    glBindVertexArray(noteVAO);
    glBindBuffer(GL_ARRAY_BUFFER, noteVBO);
    for (int i = 0; i < 3; i++) // the fields of a Note
    {
        glEnableVertexAttribArray(i);
        glVertexAttribIPointer(i, 1, i == 2 ? GL_UNSIGNED_INT : GL_INT, sizeof(Note), (void*)(intptr_t)(4 * i));
        glVertexAttribDivisor(i, 1);
    }
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// ---- the grid ---------------------------------------------------------------------------------------------------------
// the cells are a texture of 128 x columns (a column of the screen is a row of it, so a column is uploaded in one piece), used as a
// ring: a frame that scrolls writes the columns that came in over the ones that went out, nothing moves. one triangle puts it on
// the screen
static GLuint gridTex, gridLitTex, gridShader; // gridLitTex: see grid_light
#define LIT_W 1024
#define LIT_KEY (GRID_OPEN / 2) // notes per key
static GLint ugOff, ugCols, ugPad, ugLanes, ugGlow, ugTick, ugCursor;
static int gridTexW, gridWT, gridStationary, gridViewStart;
static int64_t gridBase;     // the pixel (from tick 0) that is in row 0 of the ring, the next one is in row 1 and so on, modulo the width
static int64_t gridEnd;      // the pixel after the last one the grid has
static Stretch gridStretch;
static int gridBack;         // the frames that are still made backwards, the decoder is not where the grid is then

static void grid_texture(GLuint tex, GLint format, int w, int h, GLenum layout)
{
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, layout, GL_UNSIGNED_INT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
}

static void grid_init(void)
{
    gridShader = build_shader(ScreenVertSrc, GridFragSrc);
    glUseProgram(gridShader);
    glUniform1i(glGetUniformLocation(gridShader, "uGrid"), 0);
    glUniform1i(glGetUniformLocation(gridShader, "uLit"), 1);
    glUniform1i(glGetUniformLocation(gridShader, "uPalette"), 2);
    glUseProgram(0);
    ugOff   = glGetUniformLocation(gridShader, "uOff");
    ugCols  = glGetUniformLocation(gridShader, "uCols");
    ugPad   = glGetUniformLocation(gridShader, "uPad");
    ugLanes = glGetUniformLocation(gridShader, "uLanes");
    ugGlow  = glGetUniformLocation(gridShader, "uGlow");
    ugTick  = glGetUniformLocation(gridShader, "uTick");
    ugCursor = glGetUniformLocation(gridShader, "uCursor");
    glGenTextures(1, &gridTex);
    glGenTextures(1, &gridLitTex);
    grid_texture(gridLitTex, GL_R32UI, LIT_W, 1 + 128 * LIT_KEY / LIT_W, GL_RED_INTEGER);
}

// the last tick that is at or before the middle of column c of the view
static int64_t column_tick(int c, int viewStart, int64_t originPx)
{
    const int64_t W = fbWidth;
    if (!stationarynotes)
        return ((2 * (originPx + c) + 1) * WindowTicks) / (2 * W);
    if (stretch.n == 0)
        return viewStart + ((2 * (int64_t)c + 1) * WindowTicks) / (2 * W);
    const double x = (2.0 * c + 1.0) / (double)W - 1.0;
    int g = 0;
    for (int k = 1; k < stretch.n; k++)
        if (x >= stretch.pieceF[k][0]) g = k;
    return stretch.pieceT[g][0] + (int64_t)floor((x - stretch.pieceF[g][0]) / stretch.pieceF[g][1]);
}

// row i of the view the grid has now
static inline int grid_row(int64_t i) { return (int)((gridEnd - gcW - gridBase + i) % gcW); }

static inline int go_over(GridOpen a, GridOpen b) // a is on top of b
{
    if (a.start != b.start) return a.start > b.start;
    const uint32_t ca = gkInfo[a.slot >> 7].channel, cb = gkInfo[b.slot >> 7].channel;
    return ca != cb ? ca > cb : a.place > b.place;
}

// the decoder has to start again for a view that starts at tick t. what sounds there is in the column of the old view at t, if it has
// one, and the notes that are covered there are in the columns after it, where they come out. those are put back and the decoder
// goes on from that column. but a note that was covered all the time is not known, and its note off would end another one of its slot.
// so when all that were found started not too long ago (walk_back) the decoder starts with silence before them, and then all is as it
// should be. it does that too without a column at t, not after from
#define GRID_HELD 16
static void grid_restart(int64_t t, int64_t from)
{
    static GridOpen held[128][GRID_HELD]; // per key, oldest first
    int n[128] = {0};
    int lo = 0, hi = gridValid ? gcW : 0;
    while (lo < hi) // columns at or before t
    {
        const int mid = lo + (hi - lo) / 2;
        if (gcTick[grid_row(mid)] <= t) lo = mid + 1; else hi = mid;
    }
    if (lo > 0)
    {
        int64_t oldest = from = gcTick[grid_row(lo - 1)];
        const GridCell* prev = NULL;
        for (int c = lo - 1; c < gcW; c++)
        {
            const int row = grid_row(c);
            const GridCell* cell = gcCell + (size_t)row * 128;
            for (int i = 0; i < 256; i++)
            {
                const int k = i >> 1, l = i & 1;
                const uint32_t id = cell[k].id[l];
                if (id == 0 || (prev && prev[k].id[l] == id) || n[k] == GRID_HELD) continue;
                const int64_t start = cell_start(id, gcTick[row]);
                if (start > from) continue;
                const GridSlots* s = &gcSlot[(size_t)row * 128 + k];
                const GridOpen o = {s->of[l], (uint32_t)start, s->place[l]};
                int have = 0, at = n[k];
                for (int j = 0; j < n[k]; j++) have |= held[k][j].slot == o.slot && held[k][j].place == o.place;
                if (have) continue;
                for (; at > 0 && go_over(held[k][at - 1], o); at--) held[k][at] = held[k][at - 1];
                held[k][at] = o;
                n[k]++;
                oldest = MIN(oldest, start);
            }
            prev = cell;
        }
        const int64_t back = walk_back(from, 0);
        if (oldest >= back)
        {
            memset(n, 0, sizeof(n));
            from = back;
        }
        else
            from++;
    }
    else if (from > 0)
        from = MIN(from, walk_back(t, 0));
    grid_silence(&grid);
    for (int k = 0; k < 128; k++)
        for (int i = 0; i < n[k]; i++)
        {
            uint32_t* height = &grid.held[held[k][i].slot];
            *height = MAX(*height, held[k][i].place >> 8);
            go_push(&grid, (uint32_t)k, held[k][i]);
        }
    walk_seek(&grid, from);
    grid.notes = back_notes(grid.time.off);
}

// the start of the oldest note at the left edge
static int64_t grid_oldest(int64_t oldest)
{
    const int row = grid_row(0);
    for (int i = 0; i < 256; i++)
    {
        const uint32_t id = gcCell[(size_t)row * 128 + (i >> 1)].id[i & 1];
        if (id) oldest = MIN(oldest, cell_start(id, gcTick[row]));
    }
    return oldest;
}

// brings the grid to the view and uploads the columns that are new. from: where to start when nothing of the view is known
static void grid_update(int viewStart, int64_t originPx, int64_t from)
{
    const int W = fbWidth;
    int first = 0; // columns before this are there already
    if (gridValid && gcW == W && gridWT == WindowTicks && gridStationary == stationarynotes && gridTransparency == EnableTransparency)
    {
        if (stationarynotes)
        {
            if (gridViewStart == viewStart && stretch_same(&gridStretch, &stretch)) first = W;
        }
        else if (originPx >= gridEnd - W)
            first = (int)MAX(gridEnd - originPx, 0);
    }
    int64_t jump = -1;
    if (first == 0 && gridValid)
    {
        const int64_t t = column_tick(0, viewStart, originPx);
        if (gcTick[grid_row(gcW - 1)] < t) jump = walk_jump(&grid, t);
        if (jump >= 0)
        {
            from = jump;
            gridValid = 0; // nothing of the old view is of use
        }
    }
    if (jump < 0)
    {
        if (walkJumps == 2) first = gridValid = cursorValid = 0;
        walkJumps = 0;
    }
    if (first == W) return;
    const int64_t t0 = column_tick(first, viewStart, originPx);
    // the decoder is at the last column of the grid, it can go on when the first new one is not before that
    const int64_t work = offset_after(column_tick(W - 1, viewStart, originPx)) - offset_after(first > 0 ? gcTick[grid_row(gcW - 1)] : t0);
    const int behind = gridBack > 0;
    if (first == 0) gridBack = 0;
    if (work > (first > 0 ? FRAME_BYTES : VIEW_BYTES)) gridBack = BACK_FRAMES;
    else if (gridBack > 0) gridBack--;
    if (gridBack == 0 && (!gridValid || behind || gcTick[grid_row(gcW - 1)] > t0))
        grid_restart(t0, from);
    cols_resize(W);
    if (gridTexW != W) grid_texture(gridTex, GL_RGBA32UI, 128, W, GL_RGBA_INTEGER);
    gridTexW = W;
    gridTransparency = EnableTransparency;
    if (first == 0) gridBase = originPx;
    gridEnd = originPx + W;
    const int start = grid_row(first);
    for (int c = first, row = start; c < W; c++, row = row + 1 == W ? 0 : row + 1)
        gcTick[row] = column_tick(c, viewStart, originPx);
    if (gridBack > 0) grid_backwards(start, W - first, first > 0, first == 0 || !behind);
    else grid_decode(start, W - first);
    glBindTexture(GL_TEXTURE_2D, gridTex);
    const int n = MIN(W - first, W - start);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, start, 128, n, GL_RGBA_INTEGER, GL_UNSIGNED_INT, gcCell + (size_t)start * 128);
    if (n < W - first)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 128, W - first - n, GL_RGBA_INTEGER, GL_UNSIGNED_INT, gcCell);
    glBindTexture(GL_TEXTURE_2D, 0);
    gridWT = WindowTicks;
    gridStationary = stationarynotes;
    gridViewStart = viewStart;
    gridStretch = stretch;
    gridValid = 1;
}

// ---- glow: the notes that sound at the cursor are lit, all of what is seen of them ----
// a note right of the cursor that started before it sounds at the cursor, that is seen from the cell alone. for the ones left of it
// there is a second decoder that stays at the cursor. what sounds there goes to a texture for the shader to look notes up in: the ids
// of all keys one after the other, those of a key oldest first, and in row 0 where every key starts
static Decoder atCursor;
static int32_t cursorTick;

static uint32_t lit[LIT_W + 128 * LIT_KEY];

static void lit_send(uint32_t n)
{
    lit[128] = n;
    glBindTexture(GL_TEXTURE_2D, gridLitTex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, LIT_W, 1 + (int)((n + LIT_W - 1) / LIT_W), GL_RED_INTEGER, GL_UNSIGNED_INT, lit);
    glBindTexture(GL_TEXTURE_2D, 0);
}

static void lit_upload(void)
{
    uint32_t n = 0;
    for (uint32_t k = 0; k < 128; k++)
    {
        lit[k] = n;
        const int count = go_clean(&atCursor, k);
        for (int i = MAX(0, count - LIT_KEY); i < count; i++)
            lit[LIT_W + n++] = cell_id(atCursor.open[k][i]);
    }
    lit_send(n);
}

// the first column of the view that is not before tick
static int grid_column(int64_t tick)
{
    int lo = 0, hi = gcW;
    while (lo < hi)
    {
        const int mid = lo + (hi - lo) / 2;
        if (gcTick[grid_row(mid)] < tick) lo = mid + 1; else hi = mid;
    }
    return lo;
}

// the notes that are seen at the cursor, without the ones under them
static void lit_column(int32_t tick)
{
    int c = grid_column(tick);
    if (c > 0 && (c == gcW || gcTick[grid_row(c)] > tick)) c--;
    const int row = grid_row(c);
    uint32_t n = 0;
    for (int k = 0; k < 128; k++)
    {
        const uint32_t* id = gcCell[(size_t)row * 128 + k].id;
        const int later = id[1] && cell_start(id[1], gcTick[row]) > cell_start(id[0], gcTick[row]);
        lit[k] = n;
        if (id[!later]) lit[LIT_W + n++] = id[!later];
        if (id[later]) lit[LIT_W + n++] = id[later];
    }
    lit_send(n);
}

static void grid_light(int32_t tick)
{
    static int back; // as gridBack
    if (back > 0) back--;
    if (cursorValid && tick >= cursorTick && tick - cursorTick <= WindowTicks && offset_after(tick) - offset_after(cursorTick) > FRAME_BYTES) back = BACK_FRAMES;
    if (back > 0)
    {
        lit_column(tick);
        cursorValid = 2;
        cursorTick = tick;
        return;
    }
    if (cursorValid == 2) cursorValid = 0;
    if (!cursorValid || tick < cursorTick || tick - cursorTick > WindowTicks)
    {
        const int64_t from = walk_back(tick, walkJumps == 2);
        if (!cursorValid || tick < cursorTick || from > atCursor.time.tick)
        {
            grid_silence(&atCursor);
            walk_seek(&atCursor, from);
            cursorValid = 0;
        }
    }
    const int64_t before = atCursor.time.idx;
    walk_to(&atCursor, tick, grid_events);
    if (!cursorValid || atCursor.time.idx != before) lit_upload();
    cursorValid = 1;
    cursorTick = tick;
}

static void grid_render(int32_t tick, int pad)
{
    if (EnableGlow) grid_light(tick);
    else cursorValid = 0;
    NotesDrawnLastFrame = (int)(gcNotes[grid_row(gcW - 1)] - gcNotes[grid_row(0)]);
    glUseProgram(gridShader);
    glUniform1i(ugOff, grid_row(0));
    glUniform1i(ugCols, gcW);
    glUniform1f(ugPad, (float)pad);
    glUniform1f(ugLanes, 128.0f / (float)(fbHeight - 2 * pad));
    glUniform1i(ugGlow, EnableGlow);
    glUniform1i(ugTick, (int)(tick % GRID_TICKS));
    glUniform1i(ugCursor, grid_column(tick));
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_1D, paletteTex);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, gridLitTex);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, gridTex);
    glBindVertexArray(emptyVAO);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_1D, 0);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
}

// ---- the cursor, and the frame ------------------------------------------------------------------------------------------
static GLuint cursorShader;
static GLint uc_cursorX, uc_halfWidth, uc_yBottom, uc_yTop;

static void cursor_init(void)
{
    cursorShader = build_shader(CursorVertSrc, CursorFragSrc);
    uc_cursorX   = glGetUniformLocation(cursorShader, "uCursorX");
    uc_halfWidth = glGetUniformLocation(cursorShader, "uHalfWidthNDC");
    uc_yBottom   = glGetUniformLocation(cursorShader, "uYBottom");
    uc_yTop      = glGetUniformLocation(cursorShader, "uYTop");
}

static void draw_cursor(float cursorX, float yBottom, float yTop)
{
    glUseProgram(cursorShader);
    glUniform1f(uc_cursorX, cursorX);
    glUniform1f(uc_halfWidth, 1.0f / (float)fbWidth);
    glUniform1f(uc_yBottom, yBottom);
    glUniform1f(uc_yTop, yTop);
    glBindVertexArray(emptyVAO);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glUseProgram(0);
}

static void upload_palette(void)
{
    for (int i = 0; i < 256; i++)
    {
        uint32_t c = (uint32_t)(rand() % (0x1000000 - 0x808080) + 0x808080);
        gridPalette[i][0] = (c >> 16) & 0xFF;
        gridPalette[i][1] = (c >> 8) & 0xFF;
        gridPalette[i][2] = c & 0xFF;
    }
    glBindTexture(GL_TEXTURE_1D, paletteTex);
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGB8, 256, 0, GL_RGB, GL_UNSIGNED_BYTE, gridPalette);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_1D, 0);
    paletteUploadPending = 0;
}

void Renderer_Init(void)
{
    if (isInitialized) return;
    glGenVertexArrays(1, &emptyVAO);
    glGenTextures(1, &paletteTex);
    cursor_init();
    notes_init();
    grid_init();
    isInitialized = 1;
}

// nothing is kept of the file that was loaded. called from other threads than the one that draws, so no GL here
static void forget_file(void)
{
    isInitialized = 0;
    gridValid = notesValid = cursorValid = 0;
    grid_forget();
    decoder_free(&atCursor);
    pitch_free();
}

void Renderer_InitForMIDI(void)
{
    forget_file();
    pitch_init();
    paletteUploadPending = 1;
    isInitialized = 1;
    puts("renderer is ready");
}

void Renderer_ResetForUnload(void)
{
    forget_file();
}

void Renderer_Dispose(void)
{
    forget_file();
    notes_free();
    cols_resize(0);
    ev_reader_free(&grid.reader);
    ev_reader_free(&atCursor.reader);
    const GLuint textures[] = { paletteTex, gridTex, gridLitTex }, buffers[] = { noteVBO, frameUBO }, arrays[] = { emptyVAO, noteVAO };
    glDeleteTextures(3, textures);
    glDeleteBuffers(2, buffers);
    glDeleteVertexArrays(2, arrays);
    glDeleteProgram(noteShader);
    glDeleteProgram(gridShader);
    glDeleteProgram(cursorShader);
}

void Renderer_Render(double now, int pad) // now: the tick of the cursor, it can be between two
{
    const int32_t tick = (int32_t)now;
    if (!midiloaded || !isInitialized || !Timing_Present() || fbWidth <= 0 || fbHeight <= 2 * pad) return;

    if (paletteUploadPending)
        upload_palette();

    float viewFrac = 0.0f;
    int64_t originPx = 0;
    int viewStart;
    double start = 0.0;
    stretch.n = 0;
    if (stationarynotes)
    {
        // a page is StationaryBars whole measures, counted from measure 0, so it flips on a measure line whatever the time
        // signature is. a signature change inside a page makes that page longer or shorter, so the window follows the page
        int64_t bars = MAX(1, MIN(StationaryBars, 1 << 20));
        int64_t first = (TimeSig_MeasureAt(tick) / bars) * bars;
        int64_t pageStart = TimeSig_MeasureStart(first);
        WindowTicks = (int)MAX(1, MIN(TimeSig_MeasureStart(first + bars) - pageStart, MAX_WINDOW_TICKS));
        viewStart = (int)MIN(pageStart, maxTick);
        if (stretchmeasures)
            stretch_build(&stretch, first, bars, pageStart, pageStart + WindowTicks);
    }
    else
    {
        // zoom keys and dynamic scroll can push this to 0 (division by zero below) or overflow int math
        WindowTicks = MAX(1, MIN(WindowTicks, MAX_WINDOW_TICKS));
        start = MAX(0.0, MIN(now - (WindowTicks >> 1), (double)maxTick));
        viewStart = (int)start;
    }
    if (!stationarynotes)
    {
        // the view starts on a whole pixel (a little left of where it was asked to), so the picture of the frame before is the
        // same one shifted by whole pixels. the shader gets the part of a tick that is over as uViewFrac
        originPx = (int64_t)(start * fbWidth / WindowTicks); // not negative, so this is the floor
        const double origin = (double)originPx * WindowTicks / fbWidth;
        viewStart = (int)origin;
        viewFrac = (float)(origin - viewStart);
    }
    int viewEnd = MIN(viewStart + WindowTicks + (viewFrac > 0.0f), maxTick);

    const float cursorX = stretch.n > 0 ? stretch_x(&stretch, now) : ((float)(now - viewStart) - viewFrac) * (2.0f / WindowTicks) - 1.0f;
    const float yBottom = -1.0f + 2.0f * pad / fbHeight;
    const float yTop = 1.0f - 2.0f * pad / fbHeight;

    // a bend keeps the notes drawn one by one for a window after it, so that a vibrato doesn't change the way all the time
    static int64_t lastBent = -1;
    if (enablepitchbendvisualizations && pitch_update(tick)) lastBent = tick;
    const int bends = enablepitchbendvisualizations && lastBent >= 0 && tick >= lastBent && tick - lastBent <= WindowTicks;
    // the way that takes over starts early enough for what sounds at the left edge already, within reason
    int64_t from = viewStart;
    if (bends && gridValid) from = grid_oldest(from);
    if (!bends && notesValid) from = notes_oldest(viewStart);
    from = MAX(from, viewStart - MAX((int64_t)WindowTicks, 1 << 15));
    if (bends)
    {
        gridValid = 0;
        notes_update(viewStart, viewEnd, from);
        notes_render(tick, viewStart, viewEnd, viewFrac, yBottom, yTop);
    }
    else
    {
        if (notesValid) notes_free();
        grid_update(viewStart, originPx, from);
        grid_render(tick, pad);
    }
    draw_cursor(cursorX, yBottom, yTop);
}
