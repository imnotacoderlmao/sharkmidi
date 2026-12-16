#include "renderer.h"
#include <math.h>
#include "shaders.h"
#include "stretch.h"
#include "../parse/midistorage.h"
#include "../parse/parser.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "../misc/util.h"
#include "../playback/playback_thread.h"
#include "../third_party/conmidi_digit_formatter.h"

typedef struct
{
    int32_t StartTick;
    int32_t EndTick;
    uint32_t PackedData; // colorIdx:8 << 16 | key:8 << 8 | velocity:8
} RenderNote;

typedef struct 
{
    float uMetrics[3];
    int32_t uGlowEnabled;
    int32_t uViewStart;
    int32_t uViewEnd;
    int32_t uCurrentTick;
    int32_t uTransparencyEnabled;
    float uViewFrac;     // ticks the view starts after uViewStart (dirty rects: the view starts on a whole pixel)
    float uPad_[3];
    float uPitch[256];   // semitones, by colour index (track & 15) << 4 | channel; the shader reads it as vec4[64]
    float uGlide[256];   // portamento glide in ticks, 0 is none, the same index
    int32_t uStretch[4]; // x: pieces of the page's tick to x map (0: linear), y: measures of the page
    int32_t uPieceT[STRETCH_PIECES][4];
    float uPieceF[STRETCH_PIECES][4];
} FrameUniforms;

// DONT_OVERLAP_REMOVE (make dont_overlap_remove=true): every note on is its own note, nothing is merged or cut. the notes of
// a key that are open at once are a stack: slot is the newest one (the one the next note off ends), below leads to the
// older ones, in the node pool at (see st_grow). a key's header is 16 bytes then
#ifdef DONT_OVERLAP_REMOVE
typedef struct 
{ 
    uint32_t slot;   // while count > 0: the number of the newest open note in the pages (low 32 bits, see close_note)
    int32_t count;   // open notes of the key
    uint32_t below;  // node of the next older open note, 0 for none
    uint32_t pad;
} KeyHeader;
#else
typedef struct 
{ 
    uint32_t slot;   // while count > 0: the number of this note in the pages (low 32 bits, see close_note)
    int32_t count; 
} KeyHeader;
#endif

#define MAX_WINDOW_TICKS (1 << 27) // keeps viewStart + WindowTicks inside int range

static GLuint quadShader, cursorShader, frameUBO;
static GLuint quadShaderId, resolveShader; // the dirty rects with glow (see draw_notes_cached), built when first needed
static int idFailed;
static GLint uc_cursorX, uc_halfWidth, uc_yBottom, uc_yTop, uc_lineColor;
static GLuint vao, cursorVAO, vboBuffer, endBuffer, paletteTex;

// the notes are in video memory in pages of PAGE_NOTES, which the CPU only writes to (glBufferSubData). a note goes into the
// next slot of the newest page when its note on is met, with EndTick 0 (still sounding, the shader draws it to the right
// edge), so the pages are in start order, and for notes of the same tick in the order of the tracks, which is the order
// the events are in: drawing them in page order puts the later start on top, no depth needed. the end is filled in when
// the note off comes: a note still in the batch gets it there, one that is in video memory goes in a patch list that
// is written a page at a time with transform feedback (flush_patches), so nothing is read back or mapped. a page is freed
// when none of its notes is sounding and all have ended left of the view, so a stuck note only keeps its own page. free
// pages are reused oldest first, which keeps the live pages mostly in one piece for the draw
#ifndef RENDER_RING_MIN
#define RENDER_RING_MIN (1 << 20)
#endif
#define BATCH_NOTES (1 << 16)
#define PAGE_SHIFT 12
#define PAGE_NOTES (1 << PAGE_SHIFT)
#define PAGE_MASK (PAGE_NOTES - 1)
#define MAX_POOL_PAGES (1 << 17)      // 2^29 notes
static RenderNote* batch;             // BATCH_NOTES of them, allocated at run time (a static array of this size is stored in the exe on mingw)
// new notes on their way to video memory, the last batchN notes before noteHead
static int batchN;
typedef struct
{ 
    int32_t phys, open, maxEnd;
    int32_t first;      // the start tick of its first note (all its notes start at or after it)
} PageInfo; // phys -1: freed
static int closedThisFrame;
static PageInfo* pages;               // pages[i] is the page numbered pageOrigin + i, entries before pageLo are freed
static int64_t pageOrigin, pageLo, pageHi, pageCap, livePages;
static int64_t noteHead;              // number of the next note, a note's page is its number >> PAGE_SHIFT
static int poolPages;                 // pages the video memory buffer has room for
static int growFailed;
static int deferredRingCap = -1;
static int* freeQ;                    // MAX_POOL_PAGES entries, allocated at run time
static int freeHead, freeCount;       // free physical pages, oldest first
static inline void freeq_push(int phys) { freeQ[(freeHead + freeCount++) & (MAX_POOL_PAGES - 1)] = phys; }
typedef struct
{ 
    uint32_t note, end; 
} Patch; // note: the place of the note in the buffer (physical page * PAGE_NOTES + its slot)
static Patch* patches;
static int64_t patchN, patchCap;
// a note lives in two buffers: vboBuffer has StartTick and PackedData (8 bytes), endBuffer has EndTick (4 bytes), so the
// image the patches go to has one texel per note and GL_MAX_TEXTURE_BUFFER_SIZE allows 3 times the notes it did with
// the 12 byte layout (the vertex buffer itself has no such limit)
// the ends of notes that are already in video memory are written one by one: a point per patch, and its fragment stores the
// end tick into the note buffer, seen as an image (a buffer texture). the work is the number of patches, not the notes
// of the pages they are in. the points all go to the one pixel of a 1x1 target, only the store matters. the fragment
// stage is used since every OpenGL 4.2 has image units there (the vertex stage may have none, Ivy Bridge)
#define PATCH_CHUNK (1 << 16)
// the renderer's reader of the event stream (the render thread is the only one that uses it)
static EvReader evReader;
static GLuint patchShader, patchVao, patchVbo, noteTex, startTex, patchFbo, patchRb;
static GLint maxNoteTexels;   // GL_MAX_TEXTURE_BUFFER_SIZE, the pool can not have more notes than this (a note is one texel of the end buffer)

static int paletteUploadPending = 0;
static void cache_free(void);
static int cacheValid;       // the picture the dirty rects keep is of the frame before (see draw_notes_cached)

// overlap tracking: every (track, channel) that plays gets a block of 128 key headers, so notes of different tracks
// or channels never share a header. a block is made when its (track, channel) first plays, from chunks of KB_CHUNK
// blocks, and kbTab, indexed by track << 4 | channel, finds it. only the track table and the used blocks cost memory
#define KB_CHUNK 1024
typedef struct
{ 
    void* base; 
    KeyHeader* blocks; 
} KbChunk;
static KeyHeader** kbTab;
// the key of the last note on of every (track, channel), indexed like kbTab (0xFF: none), and the key CC 84 named for the next
// note (0xFF: none): a note keeps the distance from there to its own key in the top byte of PackedData, for the portamento
static uint8_t* lastKey;
static uint8_t* srcKey;
static int64_t portaNext; // the first event of bendArr the sweep has not looked at
static int64_t kbTracks;     // tracks kbTab has room for
#define MAX_RANK 4095         // tracks above this share the last rank when notes start on the same tick
static uint32_t maxTrackSeen; // highest track (capped at MAX_RANK) a sweep has met
static KbChunk* kbChunks;
static int kbChunkCount, kbChunkCap;
static int kbUsed;           // blocks used in the last chunk

#ifdef DONT_OVERLAP_REMOVE
// nodes 1.. of the older open notes of the keys: stSlot[n] is the note, stNext[n] the node of the one older than it (0:
// none). nodes of ended notes go to the free list. a key with no overlapping notes never uses one
static uint32_t* stSlot;
static uint32_t* stNext;
static uint32_t stCap, stTop, stFree;

static void __attribute__((noinline)) st_grow(void)
{
    stCap = stCap ? stCap * 2 : (1 << 12);
    stSlot = (uint32_t*)realloc(stSlot, (size_t)stCap * sizeof(uint32_t));
    stNext = (uint32_t*)realloc(stNext, (size_t)stCap * sizeof(uint32_t));
}

// always starts a note: returns 1
static inline int key_on(KeyHeader* k, uint32_t slot)
{
    if (k->count > 0)
    {
        uint32_t n;
        if (stFree) { n = stFree; stFree = stNext[n]; }
        else { n = ++stTop; if (UNLIKELY(n >= stCap)) st_grow(); }
        stSlot[n] = k->slot;
        stNext[n] = k->below;
        k->below = n;
    }
    k->slot = slot;
    k->count++;
    return 1;
}

// the note off ends the newest open note of the key (if there is one), its number goes to *slot
static inline int key_off(KeyHeader* k, uint32_t* slot)
{
    if (k->count <= 0) return 0;
    *slot = k->slot;
    if (--k->count > 0)
    {
        const uint32_t n = k->below;
        k->slot = stSlot[n];
        k->below = stNext[n];
        stNext[n] = stFree;
        stFree = n;
    }
    return 1;
}
#else
// a note on of a key that is already sounding is not a note, it only counts: the note ends with its last note off.
// key_on returns 1 when the note on starts a note (slot is its number), key_off when the note off ends one (*slot)
static inline int key_on(KeyHeader* k, uint32_t slot)
{
    if (k->count++ != 0) return 0;
    k->slot = slot;
    return 1;
}

static inline int key_off(KeyHeader* k, uint32_t* slot)
{
    if (k->count > 0 && --k->count == 0)
    {
        *slot = k->slot;
        return 1;
    }
    return 0;
}
#endif

static void kb_release(void)
{
    for (int i = 0; i < kbChunkCount; i++)
        free(kbChunks[i].base);
    free(kbChunks);
    free(kbTab);
    free(lastKey);
    free(srcKey);
    lastKey = srcKey = NULL;
    kbChunks = NULL;
    kbTab = NULL;
    kbChunkCount = kbChunkCap = kbUsed = 0;
    kbTracks = 0;
    maxTrackSeen = 0;
#ifdef DONT_OVERLAP_REMOVE
    free(stSlot);
    free(stNext);
    stSlot = stNext = NULL;
    stCap = stTop = stFree = 0;
#endif
}

// forgets every note, keeps the blocks
static void kb_zero(void)
{
    for (int i = 0; i < kbChunkCount; i++)
        memset(kbChunks[i].blocks, 0, (i + 1 < kbChunkCount ? KB_CHUNK : kbUsed) * 128 * sizeof(KeyHeader));
#ifdef DONT_OVERLAP_REMOVE
    stTop = stFree = 0; // every stack is empty now
#endif
}

static KeyHeader* kb_alloc(void)
{
    if (kbChunkCount == 0 || kbUsed == KB_CHUNK)
    {
        if (kbChunkCount == kbChunkCap)
        {
            kbChunkCap = kbChunkCap ? kbChunkCap * 2 : 16;
            kbChunks = realloc(kbChunks, kbChunkCap * sizeof(KbChunk));
        }
        void* base = calloc((size_t)KB_CHUNK * 128 * sizeof(KeyHeader) + 64, 1);
        kbChunks[kbChunkCount].base = base;
        kbChunks[kbChunkCount].blocks = (KeyHeader*)(((uintptr_t)base + 63) & ~(uintptr_t)63); // 64 byte aligned: a block is 16 cache lines
        kbChunkCount++;
        kbUsed = 0;
    }
    return &kbChunks[kbChunkCount - 1].blocks[(size_t)(kbUsed++) * 128];
}

static void kb_grow(uint32_t track)
{
    int64_t n = kbTracks ? kbTracks : 16;
    while (n <= (int64_t)track) n *= 2;
    kbTab = realloc(kbTab, (size_t)n * 16 * sizeof(KeyHeader*));
    memset(kbTab + kbTracks * 16, 0, (size_t)(n - kbTracks) * 16 * sizeof(KeyHeader*));
    lastKey = realloc(lastKey, (size_t)n * 16);
    srcKey = realloc(srcKey, (size_t)n * 16);
    memset(lastKey + kbTracks * 16, 0xFF, (size_t)(n - kbTracks) * 16);
    memset(srcKey + kbTracks * 16, 0xFF, (size_t)(n - kbTracks) * 16);
    kbTracks = n;
}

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
    const uint32_t track = trackGroups.runs ? e->key >> 4 : 0; // without the track index every note is of track 0
    const uint32_t id = ((track & 15) << 4) | (e->key & 15);
    pitchOut[id] = ((float)((int)s->bend - 8192) / 8192.0f) * s->range + (float)s->coarse + (float)((int)s->fine - 8192) / 8192.0f;
    glideSec[id] = s->portaOn ? (float)(s->portaTime * s->portaTime) / (127.0f * 127.0f) * PortamentoSeconds : 0.0f;
}

// the shift of every channel at tick
static void pitch_update(int64_t tick)
{
    if (!pitchSt) return;
    if (tick < pitchTick) pitch_reset(); // the cursor went back
    pitchTick = tick;
    while (pitchNext < bendCount && bendArr[pitchNext].tick <= tick)
        pitch_apply(&bendArr[pitchNext++]);
}

static float pixelsPerTick;
static Stretch stretch;      // the page being drawn, n is 0 when it is not stretched
static int lastWindowTicks = -1;
static int lastSweepEnd = -1;
static int lastViewStart;
static int isInitialized = 0;

int WindowTicks = 2000;
int NotesDrawnLastFrame = 0;
int EnableGlow = 1;
int EnableTransparency = 0;
int stationarynotes = 0;
int StationaryBars = 1;
float PortamentoSeconds = 1.0f;
float BendRange = 2.0f; // semitones of a full pitch bend until the file sets the bend range (RPN 0)

const char* glErrorString(GLenum err) 
{
    switch (err) 
    {
        case GL_NO_ERROR:                      return "GL_NO_ERROR";
        case GL_INVALID_ENUM:                  return "GL_INVALID_ENUM";
        case GL_INVALID_VALUE:                 return "GL_INVALID_VALUE";
        case GL_INVALID_OPERATION:             return "GL_INVALID_OPERATION";
        //case GL_STACK_OVERFLOW:                return "GL_STACK_OVERFLOW";
        //case GL_STACK_UNDERFLOW:               return "GL_STACK_UNDERFLOW";
        case GL_OUT_OF_MEMORY:                 return "GL_OUT_OF_MEMORY";
        case GL_INVALID_FRAMEBUFFER_OPERATION: return "GL_INVALID_FRAMEBUFFER_OPERATION";
        default:                               return "Unknown OpenGL Error";
    }
}

static void bind_vertex_attribs(GLuint array, GLuint buffer, GLuint endBuf)
{
    glBindVertexArray(array);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);

    glEnableVertexAttribArray(0);
    glVertexAttribIPointer(0, 1, GL_INT, 8, (void*)0);
    glVertexAttribDivisor(0, 1);

    glEnableVertexAttribArray(2);
    glVertexAttribIPointer(2, 1, GL_UNSIGNED_INT, 8, (void*)4);
    glVertexAttribDivisor(2, 1);

    glBindBuffer(GL_ARRAY_BUFFER, endBuf);
    glEnableVertexAttribArray(1);
    glVertexAttribIPointer(1, 1, GL_INT, 4, (void*)0);
    glVertexAttribDivisor(1, 1);

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// ---- patch scatter ---------------------------------------------------------------------------------------------
static void scatter_init(void)
{
    GLint maxFragImages = 0;
    glGetIntegerv(GL_MAX_FRAGMENT_IMAGE_UNIFORMS, &maxFragImages);
    if (maxFragImages < 1)
    {
        fprintf(stderr, "no image units in the fragment stage, an OpenGL 4.2 driver always has them\n");
        exit(1);
    }
    glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &maxNoteTexels);
    printf("your gpu can support up to %d texels\n", maxNoteTexels);
    patchShader = build_shader(PatchVertSrc, PatchFragSrc, 0);
    glUseProgram(patchShader);
    glUniform1i(glGetUniformLocation(patchShader, "uNotes"), 0); // image unit 0
    glUseProgram(0);

    glGenVertexArrays(1, &patchVao);
    glGenBuffers(1, &patchVbo);
    glBindVertexArray(patchVao);
    glBindBuffer(GL_ARRAY_BUFFER, patchVbo);
    glEnableVertexAttribArray(0);
    glVertexAttribIPointer(0, 2, GL_UNSIGNED_INT, sizeof(Patch), (void*)0);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    glGenTextures(1, &noteTex);
    glGenRenderbuffers(1, &patchRb);
    glBindRenderbuffer(GL_RENDERBUFFER, patchRb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 1, 1);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    glGenFramebuffers(1, &patchFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, patchFbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, patchRb);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// the end buffer as the image the patches are stored into, called when the buffer is a new one
static void bind_note_image(void)
{
    glBindTexture(GL_TEXTURE_BUFFER, noteTex);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, endBuffer);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    glBindImageTexture(0, noteTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32UI);
    if (!startTex) glGenTextures(1, &startTex); // StartTick and PackedData as texels, the pass that lights the notes under the cursor reads them
    glBindTexture(GL_TEXTURE_BUFFER, startTex);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RG32UI, vboBuffer);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
}

// ---- pages ----------------------------------------------------------------------------------------------------
// every page back to the free queue in order, nothing in the buffer is kept
static void ring_reset(void)
{
    kb_zero();
    freeHead = freeCount = 0;
    for (int p = 0; p < poolPages; p++)
        freeq_push(p);
    pageOrigin = pageLo = pageHi = livePages = 0;
    noteHead = 0;
    batchN = 0;
    patchN = 0;
    growFailed = 0;
}

// a buffer of newPages pages. keep: the pages in use are copied over on the GPU and the new pages are free, otherwise the
// buffer starts empty. returns 0, and changes nothing, when there is no memory for it
static int pool_resize(int newPages, int keep)
{
    int maxpages = maxNoteTexels / PAGE_NOTES;
    if ((int64_t)(poolPages * PAGE_NOTES) >= maxNoteTexels) // a note is a texel of the end buffer's image, more would not be reachable
    {
        printf("resize attempt exceeded more than MaxNoteTexels! (%d) attempted resize to %ld", maxNoteTexels, (int64_t)(newPages * PAGE_NOTES));
        return 0;
    }
    newPages = MIN(newPages, maxpages);
    GLuint nb[2];
    const GLsizeiptr size[2] = { (GLsizeiptr)newPages * PAGE_NOTES * 8, (GLsizeiptr)newPages * PAGE_NOTES * 4 };
    glGenBuffers(2, nb);
    while (glGetError() != GL_NO_ERROR) {}
    GLenum err;
    for (int k = 0; k < 2; k++)
    {
        glBindBuffer(GL_ARRAY_BUFFER, nb[k]);
        glBufferStorage(GL_ARRAY_BUFFER, size[k], NULL, GL_DYNAMIC_STORAGE_BIT); // not mapped: lives in video memory
        if ((err = glGetError()) != GL_NO_ERROR)
        {
            printf("pool resize error! message: %s\n", glErrorString(err));
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glDeleteBuffers(2, nb);
            return 0;
        }
    }
    int old = poolPages;
    if (keep && vboBuffer != 0)
    {
        int copyPages = old < newPages ? old : newPages;
        const GLuint oldBuf[2] = { vboBuffer, endBuffer };
        const int bytes[2] = { 8, 4 };
        for (int k = 0; k < 2; k++)
        {
            glBindBuffer(GL_COPY_READ_BUFFER, oldBuf[k]);
            glBindBuffer(GL_COPY_WRITE_BUFFER, nb[k]);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, (GLsizeiptr)copyPages * PAGE_NOTES * bytes[k]);
        }
        glBindBuffer(GL_COPY_READ_BUFFER, 0);
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (vboBuffer != 0)
    {
        const GLuint oldBuf[2] = { vboBuffer, endBuffer };
        glDeleteBuffers(2, oldBuf);
    }
    vboBuffer = nb[0];
    endBuffer = nb[1];
    poolPages = newPages;
    bind_vertex_attribs(vao, vboBuffer, endBuffer);
    bind_note_image();
    if (keep)
    {
        for (int p = old; p < newPages; p++)
            freeq_push(p);
    }
    else
        ring_reset();
    return 1;
}

static void flush_batch(void)
{
    int64_t n = batchN;
    if (n == 0) return;
    int64_t s = noteHead - n;
    const RenderNote* src = batch;
    uint32_t sp[PAGE_NOTES * 2], en[PAGE_NOTES];
    while (n > 0)
    {
        int64_t i = (s >> PAGE_SHIFT) - pageOrigin;
        int64_t seg = PAGE_NOTES - (s & PAGE_MASK);
        if (seg > n) seg = n;
        if (i >= pageLo && i < pageHi && pages[i].phys >= 0) // a page dropped for lack of memory has nowhere to go
        {
            for (int64_t k = 0; k < seg; k++)
            {
                sp[2 * k] = (uint32_t)src[k].StartTick;
                sp[2 * k + 1] = src[k].PackedData;
                en[k] = (uint32_t)src[k].EndTick;
            }
            GLintptr at = (GLintptr)pages[i].phys * PAGE_NOTES + (s & PAGE_MASK);
            glBindBuffer(GL_ARRAY_BUFFER, vboBuffer);
            glBufferSubData(GL_ARRAY_BUFFER, at * 8, (GLsizeiptr)seg * 8, sp);
            glBindBuffer(GL_ARRAY_BUFFER, endBuffer);
            glBufferSubData(GL_ARRAY_BUFFER, at * 4, (GLsizeiptr)seg * 4, en);
        }
        s += seg;
        src += seg;
        n -= seg;
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    batchN = 0;
}

static void __attribute__((noinline)) patch_grow(void)
{
    patchCap = patchCap ? patchCap * 2 : 4096;
    patches = (Patch*)realloc(patches, (size_t)patchCap * sizeof(Patch));
}

static inline void patch_add(uint32_t note, int32_t end)
{
    if (UNLIKELY(patchN == patchCap)) patch_grow();
    patches[patchN++] = (Patch){note, (uint32_t)end};
}

// one point per patch, the vertex shader stores the end tick into the buffer. the work is the number of patches, and
// not, as with the pages, the number of notes in the pages that have one
static void patch_scatter(void)
{
    GLint viewport[4];
    glUseProgram(patchShader);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glBindFramebuffer(GL_FRAMEBUFFER, patchFbo);
    glViewport(0, 0, 1, 1);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glBindVertexArray(patchVao);
    glBindBuffer(GL_ARRAY_BUFFER, patchVbo);
    for (int64_t i = 0; i < patchN; i += PATCH_CHUNK)
    {
        int64_t n = patchN - i < PATCH_CHUNK ? patchN - i : PATCH_CHUNK;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n * sizeof(Patch)), patches + i, GL_STREAM_DRAW);
        glDrawArrays(GL_POINTS, 0, (GLsizei)n);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glUseProgram(0);
    // the notes are read as vertex attributes next, and written by glBufferSubData (new notes), glCopyBufferSubData (resize)
    glMemoryBarrier(GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
}

// writes the ends in patches into the buffer
static void flush_patches(void)
{
    if (patchN == 0) return;
    patch_scatter();
    patchN = 0;
}

static void page_free(int64_t i)
{
    freeq_push(pages[i].phys);
    pages[i].phys = -1;
    livePages--;
}

// moves pageLo over the freed pages at the front, the newest page always stays
static void pages_trim(void)
{
    while (pageLo < pageHi - 1 && pages[pageLo].phys < 0)
        pageLo++;
    if (pageLo >= 1024 && pageLo * 2 >= pageHi)
    {
        memmove(pages, pages + pageLo, (size_t)(pageHi - pageLo) * sizeof(PageInfo));
        pageOrigin += pageLo;
        pageHi -= pageLo;
        pageLo = 0;
    }
}

// a free physical page. when there is none the buffer doubles, and when there is no video memory for that the oldest
// page makes room, its notes are gone
static int phys_alloc(int* bn)
{
    if (freeCount == 0 && !growFailed && poolPages < MAX_POOL_PAGES)
    {
        int np = poolPages * 2 < MAX_POOL_PAGES ? poolPages * 2 : MAX_POOL_PAGES;
        printf("\nexpected vbo size limit to be reached! pre-doubling size to %s elements (%s MB of video memory used)\n", 
            AddCommas((int64_t)np * PAGE_NOTES), 
            AddCommas((int64_t)np * PAGE_NOTES * sizeof(RenderNote) >> 20));
        if (!pool_resize(np, 1))
        {
            growFailed = 1;
            puts("\ncannot allocate more elements! dropping oldest notes");
        }
    }
    if (freeCount == 0)
    {
        batchN = *bn; // the patches and the batch still point at the pages, write them before one is reused
        flush_batch();
        *bn = 0;
        flush_patches();
        int64_t i = pageLo;
        while (pages[i].phys < 0) i++;
        page_free(i);
        cacheValid = 0; // its notes are gone, and the slots are used again
        pages_trim();
    }
    freeCount--;
    return freeQ[freeHead++ & (MAX_POOL_PAGES - 1)];
}

static void page_push(int* bn)
{
    int phys = phys_alloc(bn);
    if (pageHi == pageCap)
    {
        pageCap = pageCap ? pageCap * 2 : 1024;
        pages = (PageInfo*)realloc(pages, (size_t)pageCap * sizeof(PageInfo));
    }
    pages[pageHi++] = (PageInfo){phys, 0, 0, INT32_MAX};
    livePages++;
}

void Renderer_Init(void)
{
    if (isInitialized) return;

    quadShader = build_shader(QuadVertSrc, QuadFragSrc, 0);
    cursorShader = build_shader(CursorVertSrc, CursorFragSrc, 0);
    glGenVertexArrays(1, &cursorVAO); 

    glGenBuffers(1, &frameUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, frameUBO);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(FrameUniforms), NULL, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, frameUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    uc_cursorX   = glGetUniformLocation(cursorShader, "uCursorX");
    uc_halfWidth = glGetUniformLocation(cursorShader, "uHalfWidthNDC");
    uc_yBottom   = glGetUniformLocation(cursorShader, "uYBottom");
    uc_yTop      = glGetUniformLocation(cursorShader, "uYTop");
    uc_lineColor = glGetUniformLocation(cursorShader, "uLineColor");

    glUseProgram(quadShader);
    glUniform1i(glGetUniformLocation(quadShader, "uPalette"), 0);
    glUseProgram(0);

    glGenVertexArrays(1, &vao);
    glGenTextures(1, &paletteTex);

    freeQ = malloc(MAX_POOL_PAGES * sizeof(int));
    batch = malloc(BATCH_NOTES * sizeof(RenderNote));

    scatter_init();
    pool_resize(RENDER_RING_MIN >> PAGE_SHIFT, 0);
    isInitialized = 1;
}

void Renderer_InitForMIDI(void)
{
    isInitialized = 0;
    kb_release(); // the new file has other tracks
    pitch_init();
    ring_reset();
    lastSweepEnd = -1;
    lastWindowTicks = -1;
    paletteUploadPending = 1;
    isInitialized = 1;
    puts("renderer is ready");
}

void Renderer_ResetForUnload(void)
{
    isInitialized = 0;
    pitch_free();
    ring_reset();
    lastSweepEnd = -1;
    lastWindowTicks = -1;
    if ((int64_t)poolPages * PAGE_NOTES > RENDER_RING_MIN)
        deferredRingCap = RENDER_RING_MIN;
}

void Renderer_Dispose(void)
{
    isInitialized = 0;
    kb_release();
    pitch_free();
    free(pages);
    free(patches);
    pages = NULL;
    patches = NULL;
    pageCap = patchCap = pageLo = pageHi = pageOrigin = livePages = 0;
    ev_reader_free(&evReader);
    glDeleteBuffers(1, &vboBuffer);
    glDeleteBuffers(1, &endBuffer);
    glDeleteBuffers(1, &patchVbo);
    glDeleteFramebuffers(1, &patchFbo);
    glDeleteRenderbuffers(1, &patchRb);
    glDeleteBuffers(1, &frameUBO);
    glDeleteTextures(1, &noteTex);
    glDeleteTextures(1, &paletteTex);
    glDeleteVertexArrays(1, &vao);
    glDeleteVertexArrays(1, &patchVao);
    glDeleteVertexArrays(1, &cursorVAO);
    glDeleteProgram(patchShader);
    glDeleteProgram(quadShader);
    glDeleteProgram(cursorShader);
    if (quadShaderId) glDeleteProgram(quadShaderId);
    if (resolveShader) glDeleteProgram(resolveShader);
    quadShaderId = resolveShader = 0;
    idFailed = 0;
    glDeleteTextures(1, &startTex);
    startTex = 0;
    cache_free();
    free(batch);
    free(freeQ);
    batch = NULL;
    freeQ = NULL;
}

static void __attribute__((noinline)) batch_full(int* bn)
{
    batchN = *bn;
    flush_batch();
    *bn = 0;
}

// the note off of the note at slot32: its end goes in the batch if the note is still there, else in a patch
static void __attribute__((noinline)) close_note(uint32_t slot32, int64_t tick, int bn)
{
    int64_t slot = noteHead - (int64_t)((uint32_t)noteHead - slot32); // the notes sounding are fewer than 2^32
    int32_t end = tick ? (int32_t)tick : 1; // 0 means "still sounding"
    int64_t i = (slot >> PAGE_SHIFT) - pageOrigin;
    if (UNLIKELY(i < pageLo || i >= pageHi || pages[i].phys < 0)) return; // dropped when the video memory ran out
    PageInfo* p = &pages[i];
    p->open--;
    closedThisFrame = 1;
    if (end > p->maxEnd) p->maxEnd = end;
    int64_t inBatch = slot - (noteHead - bn);
    if (inBatch >= 0)
        batch[inBatch].EndTick = end;
    else
        patch_add((uint32_t)((int64_t)p->phys * PAGE_NOTES + (slot & PAGE_MASK)), end);
}

static inline __attribute__((always_inline))
void process_one_event(KeyHeader* k, uint32_t statusHigh, uint32_t key, uint32_t velocity, uint32_t color, int64_t tick, int* bn)
{
    if (statusHigh == 0x90)
    {
        if (key_on(k, (uint32_t)noteHead))
        {
            if (UNLIKELY((noteHead & PAGE_MASK) == 0)) { page_push(bn); pages[pageHi - 1].first = (int32_t)tick; }
            pages[pageHi - 1].open++;
            noteHead++;
            batch[(*bn)++] = (RenderNote){.StartTick = (int32_t)tick, .EndTick = 0, .PackedData = (color << 16) | (key << 8) | velocity};
            if (UNLIKELY(*bn == BATCH_NOTES)) batch_full(bn);
        }
    }
    else if (statusHigh == 0x80)
    {
        uint32_t slot;
        if (key_off(k, &slot))
            close_note(slot, tick, *bn);
    }
}

// [currentOffset, runEnd) are whole runs of eventArr (see midistorage.h), offsets are in bytes, all of one track.
// a run has one status, so its channel, and with it the key block, is looked up once per run, and the loop is chosen by
// the status: note ons, note offs, and everything else is skipped. it does what process_one_event does (that one is
// still used where the events do not come from a run), but bn and the note counter stay in registers inside the loop,
// and the note off of a note that is still in the batch is finished here instead of in close_note. the colour only has
// room for 16 tracks (the palette), so tracks past that repeat colours, but never share key headers
static int64_t process_run_events(uint8_t* messages, uint32_t track, int64_t currentOffset, int64_t runEnd, int64_t tick, int* bnp)
{
    if (UNLIKELY(track >= (uint64_t)kbTracks)) kb_grow(track);
    const uint8_t* p = messages + currentOffset;
    const uint8_t* end = messages + runEnd;
    int bn = *bnp;
    const int32_t endTick = tick ? (int32_t)tick : 1; // 0 means "still sounding"
    while (p < end)
    {
        const uint32_t st = p[0], third = p[1];
        p += 2;
        KeyHeader** slot = &kbTab[((int64_t)track << 4) | (st & 0x0F)];
        KeyHeader* kb = *slot;
        if (UNLIKELY(!kb)) kb = *slot = kb_alloc();
        const uint32_t statusHigh = st & 0xF0;
        uint8_t b;
        if (statusHigh == 0x90)
        {
            const uint32_t packed = ((((track & 15) << 4) | (st & 0x0F)) << 16) | third;
            const int64_t ci = ((int64_t)track << 4) | (st & 0x0F);
            do {
                b = *p++;
                const uint32_t key = b & 0x7F;
                if (key_on(&kb[key], (uint32_t)noteHead))
                {
                    if (UNLIKELY((noteHead & PAGE_MASK) == 0)) { *bnp = bn; page_push(bnp); bn = *bnp; pages[pageHi - 1].first = (int32_t)tick; }
                    pages[pageHi - 1].open++;
                    noteHead++;
                    const uint32_t from = srcKey[ci] != 0xFF ? srcKey[ci] : lastKey[ci]; // CC 84 first
                    const uint32_t glide = from == 0xFF ? 0 : (uint32_t)(uint8_t)(int8_t)((int)from - (int)key);
                    srcKey[ci] = 0xFF;
                    lastKey[ci] = (uint8_t)key;
                    batch[bn++] = (RenderNote){.StartTick = (int32_t)tick, .EndTick = 0, .PackedData = packed | (key << 8) | (glide << 24)};
                    if (UNLIKELY(bn == BATCH_NOTES)) { *bnp = bn; batch_full(bnp); bn = *bnp; }
                }
            } while (!(b & 0x80));
        }
        else if (statusHigh == 0x80)
        {
            do {
                b = *p++;
                uint32_t slot32;
                if (key_off(&kb[b & 0x7F], &slot32))
                {
                    const int64_t n = noteHead - (int64_t)((uint32_t)noteHead - slot32); // the notes sounding are fewer than 2^32
                    const int64_t inBatch = n - (noteHead - bn);
                    const int64_t i = (n >> PAGE_SHIFT) - pageOrigin;
                    if (UNLIKELY(inBatch < 0 || i < pageLo || i >= pageHi || pages[i].phys < 0))
                        close_note(slot32, tick, bn); // in video memory already (or its page was dropped): a patch
                    else
                    {
                        PageInfo* pg = &pages[i];
                        pg->open--;
                        if (endTick > pg->maxEnd) pg->maxEnd = endTick;
                        batch[inBatch].EndTick = endTick;
                    }
                }
            } while (!(b & 0x80));
        }
        else
            do { b = *p++; } while (!(b & 0x80));
    }
    *bnp = bn;
    return runEnd;
}

static int64_t find_active_tick_idx(int64_t targetTick)
{
    return Timing_FindTick(targetTick);
}

static inline KeyHeader* kb_block(uint32_t track, uint32_t channel)
{
    if (UNLIKELY(track >= (uint64_t)kbTracks)) kb_grow(track);
    KeyHeader** slot = &kbTab[((int64_t)track << 4) | channel];
    if (UNLIKELY(!*slot)) *slot = kb_alloc();
    return *slot;
}

// CC 84 (portamento control) up to tick, in tick order, for the notes of that tick
static void __attribute__((noinline)) apply_porta(int64_t tick)
{
    while (portaNext < bendCount && bendArr[portaNext].tick <= tick)
    {
        const BendEvent* e = &bendArr[portaNext++];
        if (e->type != 84) continue;
        const uint32_t track = trackGroups.runs ? e->key >> 4 : 0;
        if (UNLIKELY(track >= (uint64_t)kbTracks)) kb_grow(track);
        srcKey[((int64_t)track << 4) | (e->key & 15)] = (uint8_t)e->value;
    }
}

// fresh: the sweep does not go on from the last one, so no note has a key before it
static void sweep_range(int64_t fromTick, int64_t toTick, int fresh)
{
    if (activetickcount == 0 || !Timing_Present()) return;

    int64_t limit = toTick < maxTick ? toTick : maxTick;
    int bn = batchN;
    if (fresh)
    {
        if (lastKey) memset(lastKey, 0xFF, (size_t)kbTracks * 16);
        if (srcKey) memset(srcKey, 0xFF, (size_t)kbTracks * 16);
        portaNext = 0;
    }

    int64_t idx = find_active_tick_idx(fromTick);
    if (idx >= activetickcount) return;

    TimingCursor tc; // the group idx, stepped along with it
    Timing_Seek(&tc, idx);
    int64_t currentOffset = tc.off;
    int64_t groupStart = 0; // event offset where run groupIdx starts
    int64_t groupIdx = (trackGroups.runs && trackGroups.count > 0) ? tg_find(&trackGroups, currentOffset, &groupStart) : 0;

    while ((groupIdx < trackGroups.count) && (groupStart + trackGroups.runs[groupIdx] <= currentOffset))
        groupStart += trackGroups.runs[groupIdx++];
    while (idx < activetickcount && tc.tick <= limit)
    {
        int64_t tick = tc.tick;
        if (UNLIKELY(portaNext < bendCount && bendArr[portaNext].tick <= tick)) apply_porta(tick);
        Timing_Next(&tc); // group idx + 1, the end entry for the last
        int64_t nextOffset = tc.off;

        if (trackGroups.runs == NULL || trackGroups.count == 0)
        {
            currentOffset = process_run_events((uint8_t*)ev_base(&evReader, currentOffset, nextOffset), 0, currentOffset, nextOffset, tick, &bn);
        }
        else
        {
            while (currentOffset < nextOffset)
            {
                if (groupIdx >= trackGroups.count)
                {
                    currentOffset = process_run_events((uint8_t*)ev_base(&evReader, currentOffset, nextOffset), 0, currentOffset, nextOffset, tick, &bn);
                    break;
                }

                int64_t groupEnd = groupStart + trackGroups.runs[groupIdx];
                int64_t runEnd = groupEnd;
                if (runEnd > nextOffset) runEnd = nextOffset;

                currentOffset = process_run_events((uint8_t*)ev_base(&evReader, currentOffset, runEnd), trackGroups.tracks[groupIdx], currentOffset, runEnd, tick, &bn);

                if (currentOffset >= groupEnd)
                {
                    groupStart = groupEnd;
                    groupIdx++;
                }
            }
        }
        idx++;
    }
    batchN = bn;
    flush_batch();
}

static void upload_palette(void)
{
    uint8_t paletteData[256 * 3];
    for (int i = 0; i < 256; i++)
    {
        uint32_t c = (uint32_t)(rand() % (0x1000000 - 0x808080) + 0x808080);
        paletteData[i * 3 + 0] = (c >> 16) & 0xFF;
        paletteData[i * 3 + 1] = (c >> 8) & 0xFF;
        paletteData[i * 3 + 2] = c & 0xFF;
    }
    glBindTexture(GL_TEXTURE_1D, paletteTex);
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGB8, 256, 0, GL_RGB, GL_UNSIGNED_BYTE, paletteData);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_1D, 0);
    paletteUploadPending = 0;
    cacheValid = 0; // the colours of the picture that is kept are the old ones
}

// frees the pages that have nothing left to show: no note of them is sounding and all ended left of the view
static void release_pages(int viewStart)
{
    for (int64_t i = pageLo; i < pageHi - 1; i++)
    {
        PageInfo* p = &pages[i];
        if (p->phys >= 0 && p->open == 0 && p->maxEnd < viewStart)
            page_free(i);
    }
    pages_trim();
}

static int64_t live_notes(void)
{
    if (livePages == 0) return 0;
    int64_t newestStart = (pageOrigin + pageHi - 1) << PAGE_SHIFT;
    return (livePages - 1) * PAGE_NOTES + (noteHead - newestStart);
}

// which pages a draw takes: all the live ones, or the ones a dirty rect strip can have a note in (a note of it is still sounding,
// or ends at or after the tick the strip starts at: the sweep goes a little past the right edge, so a note that was swept can
// be partly or wholly in the strip), or the ones that can have a note in the columns of the lit region (see region_lit)
enum { DP_ALL, DP_STRIP, DP_REGION };
static int64_t dpBoundary;  // DP_STRIP: the tick the strip starts at
static int64_t dpRegionLo, dpRegionHi; // DP_REGION: the ticks of the columns that are drawn again
static GLint drawBaseLoc = -1; // the base instance uniform of the program in use (-1: it has none)
static inline int page_wanted(int64_t i, int mode)
{
    const PageInfo* p = &pages[i];
    if (p->phys < 0) return 0;
    if (mode == DP_STRIP) return p->open > 0 || p->maxEnd >= dpBoundary;
    if (mode == DP_REGION) return p->first <= dpRegionHi && (p->open > 0 || p->maxEnd >= dpRegionLo);
    return 1;
}

// the wanted pages in order, a run of pages that are also next to each other in the buffer is one draw
static void draw_pages(int mode)
{
    glBindVertexArray(vao);
    int64_t i = pageLo;
    while (i < pageHi)
    {
        if (!page_wanted(i, mode)) { i++; continue; }
        int64_t j = i;
        int64_t notes = PAGE_NOTES;
        while (j + 1 < pageHi && page_wanted(j + 1, mode) && pages[j + 1].phys == pages[j].phys + 1)
            j++, notes += PAGE_NOTES;
        if (j == pageHi - 1) // the newest page is not full
            notes -= PAGE_NOTES - (noteHead - (((pageOrigin + j) << PAGE_SHIFT)));
        else if (i == pageHi - 1)
            notes = noteHead - ((pageOrigin + i) << PAGE_SHIFT);
        if (drawBaseLoc >= 0) glUniform1i(drawBaseLoc, (GLint)((int64_t)pages[i].phys * PAGE_NOTES)); // the shader numbers notes by it
        glDrawArraysInstancedBaseInstance(GL_TRIANGLE_STRIP, 0, 4, (GLsizei)notes, (GLuint)((int64_t)pages[i].phys * PAGE_NOTES));
        i = j + 1;
    }
}

// glow: 0 notes as they are, 1 the notes under the cursor lit. prog: the program (quadShader, or the one that numbers the notes), baseLoc its base instance uniform or -1
static void draw_notes(int viewStart, int viewEnd, int32_t tick, float yBottom, float yTop, float pixelsPerTick, float viewFrac, int glow, int mode, GLuint prog, GLint baseLoc)
{
    float yStep = (yTop - yBottom) / 128.0f;
    FrameUniforms uniforms = {
        .uMetrics = { pixelsPerTick, yBottom, yStep },
        .uGlowEnabled = glow,
        .uViewFrac = viewFrac,
        .uViewStart = viewStart,
        .uViewEnd = viewEnd,
        .uCurrentTick = tick,
        .uTransparencyEnabled = EnableTransparency,
    };

    uniforms.uStretch[0] = stretch.n;
    uniforms.uStretch[1] = stretch.bars;
    memcpy(uniforms.uPieceT, stretch.pieceT, sizeof(stretch.pieceT));
    memcpy(uniforms.uPieceF, stretch.pieceF, sizeof(stretch.pieceF));

    glBindBuffer(GL_UNIFORM_BUFFER, frameUBO);
    memcpy(uniforms.uPitch, pitchOut, sizeof(pitchOut));
    const float ticksPerSec = (float)((double)ppq * bpm / 60.0);
    for (int i = 0; i < 256; i++)
        uniforms.uGlide[i] = glideSec[i] * ticksPerSec;
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(FrameUniforms), &uniforms);

    glUseProgram(prog);
    drawBaseLoc = baseLoc;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_1D, paletteTex);
    draw_pages(mode);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_1D, 0);
    glUseProgram(0);
}

// ---- dirty rects --------------------------------------------------------------------------------------------------
// drawing every note of the window every frame costs the same however little changed. a note that is on the screen only
// moves left as the song plays, so (when nothing else changes it, see dirty_ok) the picture of the notes is kept in a texture,
// shifted left by the pixels the view has moved, and only the strip that came in at the right is drawn, from the pages that
// can have a note in it (see page_wanted). the view starts on a whole pixel for that, so a shift is whole pixels and a note
// keeps the pixels it was drawn in.
// the notes under the cursor are lit, which changes a note as a whole, so the picture has no note lit. it is drawn with a second
// target that holds, for every pixel, the number of the note on top there (the place of the note in the note buffers), and
// what goes to the screen is made from the two: a pixel whose note is lit gets the colour of a lit note, any other the
// picture's. that is what drawing all the notes in order with the glow gives. without the glow there is no second target and
// the picture goes to the screen as it is
int DirtyRects = 1;
#ifndef DIRTY_MIN_NOTES
#define DIRTY_MIN_NOTES 16384 // with fewer notes than this every note is drawn: that is cheaper than a pass over the window
#endif
static GLuint cacheFbo[2], cacheTex[2], idTex[2];
static GLint idBaseLoc = -1, resTickLoc, resViewEndLoc;
static int cacheCur, cacheW, cacheH;
static int64_t cacheOriginPx, cacheNoteHead;
typedef struct
{
    int windowTicks, stationary, viewStart, glow, transp;
    float yBottom, yTop;
    Stretch stretch;
} CacheKey;
static CacheKey cacheKey;

static void cache_free(void)
{
    if (cacheFbo[0]) glDeleteFramebuffers(2, cacheFbo);
    if (cacheTex[0]) glDeleteTextures(2, cacheTex);
    if (idTex[0]) glDeleteTextures(2, idTex);
    cacheFbo[0] = cacheFbo[1] = cacheTex[0] = cacheTex[1] = idTex[0] = idTex[1] = 0;
    cacheW = cacheH = cacheValid = 0;
}

// the two pictures (the one that is kept and the one it is shifted into), each a colour and a note number target, for the size
// of the window. 0: no, the notes are drawn as they always were then
static int cache_ensure(void)
{
    if (cacheFbo[0] && cacheW == fbWidth && cacheH == fbHeight) return 1;
    cache_free();
    glGenTextures(2, cacheTex);
    glGenTextures(2, idTex);
    glGenFramebuffers(2, cacheFbo);
    while (glGetError() != GL_NO_ERROR) {}
    int ok = 1;
    static const GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    for (int i = 0; i < 2; i++)
    {
        glBindTexture(GL_TEXTURE_2D, cacheTex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fbWidth, fbHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, idTex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, fbWidth, fbHeight, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, cacheFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, cacheTex[i], 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, idTex[i], 0);
        glDrawBuffers(2, bufs);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) ok = 0;
        glDrawBuffers(1, bufs);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) ok = 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    if (!ok || glGetError() != GL_NO_ERROR)
    {
        puts("no framebuffer for the dirty rects, drawing every frame");
        cache_free();
        DirtyRects = 0;
        return 0;
    }
    cacheW = fbWidth;
    cacheH = fbHeight;
    cacheValid = 0;
    return 1;
}

// the programs that number the notes and light the ones under the cursor, built when they are first needed. 0: they did not
// build (the dirty rects are then not used with the glow)
static int ids_ready(void)
{
    if (quadShaderId && resolveShader) return 1;
    if (idFailed) return 0;
    quadShaderId = try_build_shader(QuadVertSrc, QuadFragIdSrc);
    resolveShader = try_build_shader(ResolveVertSrc, ResolveFragSrc);
    if (!quadShaderId || !resolveShader)
    {
        puts("the programs for the dirty rects with glow did not build, drawing every frame with it");
        if (quadShaderId) glDeleteProgram(quadShaderId);
        if (resolveShader) glDeleteProgram(resolveShader);
        quadShaderId = resolveShader = 0;
        idFailed = 1;
        return 0;
    }
    glUseProgram(quadShaderId);
    glUniform1i(glGetUniformLocation(quadShaderId, "uPalette"), 0);
    idBaseLoc = glGetUniformLocation(quadShaderId, "uBaseInstance");
    glUseProgram(resolveShader);
    glUniform1i(glGetUniformLocation(resolveShader, "uColorTex"), 0);
    glUniform1i(glGetUniformLocation(resolveShader, "uIdTex"), 1);
    glUniform1i(glGetUniformLocation(resolveShader, "uNoteData"), 2);
    glUniform1i(glGetUniformLocation(resolveShader, "uNoteEnd"), 3);
    glUniform1i(glGetUniformLocation(resolveShader, "uPalette"), 4);
    resTickLoc = glGetUniformLocation(resolveShader, "uTick");
    resViewEndLoc = glGetUniformLocation(resolveShader, "uViewEnd");
    glUseProgram(0);
    return 1;
}

static int64_t lastOriginPx;
static int stableFrames;     // frames the zoom and the pitch have been as they are
static int cacheScaled;      // times the picture was resampled for a zoom in since it was drawn: it is not exact then
static float cachePitch[256], cacheGlide[256];

// notes in the pages a draw of this mode takes
static int64_t count_pages(int mode)
{
    int64_t n = 0;
    for (int64_t i = pageLo; i < pageHi; i++)
        if (page_wanted(i, mode))
            n += i == pageHi - 1 ? noteHead - ((pageOrigin + i) << PAGE_SHIFT) : PAGE_NOTES;
    return n;
}

// the ticks that can have a lit note (a note under the cursor): from the first start of the pages that can have one to the
// end of the last of them (the view's end when a note of them is still sounding). 0 when there is none
static int lit_ticks(int viewEnd, int32_t tick, int64_t* lo, int64_t* hi)
{
    *lo = INT64_MAX;
    *hi = -1;
    for (int64_t i = pageLo; i < pageHi; i++)
    {
        const PageInfo* p = &pages[i];
        if (p->phys < 0 || p->first > tick || !(p->open > 0 || p->maxEnd >= tick)) continue;
        if (p->first < *lo) *lo = p->first;
        const int64_t e = p->open > 0 ? viewEnd : p->maxEnd;
        if (e > *hi) *hi = e;
    }
    return *hi >= 0;
}

// the ticks of the columns that are drawn again: the lit ones and a little beyond them (a column is more than a tick)
static void lit_region_ticks(int64_t lo, int64_t hi)
{
    const int64_t slack = 4 * (int64_t)WindowTicks / fbWidth + 4;
    dpRegionLo = lo - slack;
    dpRegionHi = hi + slack;
}

// the columns of the screen the lit ticks are in
static int lit_columns(int64_t lo, int64_t hi, int viewStart, float viewFrac, float ppt, int* x0, int* x1)
{
    const float xl = ((float)(lo - viewStart) - viewFrac) * ppt - 1.0f;
    const float xr = ((float)(hi - viewStart) - viewFrac) * ppt - 1.0f;
    float a = floorf((xl + 1.0f) * 0.5f * (float)fbWidth) - 2.0f, b = ceilf((xr + 1.0f) * 0.5f * (float)fbWidth) + 2.0f;
    if (a < 0.0f) a = 0.0f;
    if (b > (float)fbWidth) b = (float)fbWidth;
    *x0 = (int)a;
    *x1 = (int)b;
    return *x1 > *x0;
}

// whether keeping the picture draws fewer notes than all of them: the strip, as wide as the last frame moved the view, and with
// transparency and glow the pages of the lit region. with held notes that run through the whole window (and pages that are
// always open: a stuck note) it is nearly all of them
static int cache_pays(int64_t originPx, int64_t total, int viewEnd, int32_t tick)
{
    if (total < DIRTY_MIN_NOTES) return 0;
    if (!cacheValid && stableFrames < 3) return 0; // the zoom or the pitch is changing: a picture would not last
    int64_t cost = 0;
    if (!stationarynotes)
    {
        int64_t d = cacheKey.windowTicks == WindowTicks ? originPx - lastOriginPx : 1;
        if (d < 1) d = 1;
        if (d * 2 > fbWidth) d = fbWidth / 2;
        dpBoundary = (int64_t)((double)(originPx + fbWidth - d - 1) * WindowTicks / fbWidth);
        cost = count_pages(DP_STRIP);
    }
    if (EnableGlow && EnableTransparency)
    {
        int64_t lo, hi;
        if (lit_ticks(viewEnd, tick, &lo, &hi))
        {
            lit_region_ticks(lo, hi);
            cost += count_pages(DP_REGION);
        }
    }
    return cacheValid ? cost * 5 < total * 4 : cost * 2 < total; // once it is kept, stay with it unless it stops paying
}

static int stretch_same(const Stretch* a, const Stretch* b)
{
    if (a->n != b->n) return 0;
    if (a->n == 0) return 1;
    return a->bars == b->bars && memcmp(a->pieceT, b->pieceT, (size_t)a->n * sizeof(a->pieceT[0])) == 0 && memcmp(a->pieceF, b->pieceF, (size_t)a->n * sizeof(a->pieceF[0])) == 0;
}

// the picture and the note numbers to the screen, the notes under the cursor lit
static void resolve_to_screen(int32_t tick, int viewEnd)
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glUseProgram(resolveShader);
    glUniform1i(resTickLoc, tick);
    glUniform1i(resViewEndLoc, viewEnd);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, cacheTex[cacheCur]);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, idTex[cacheCur]);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_BUFFER, startTex);
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_BUFFER, noteTex);
    glActiveTexture(GL_TEXTURE4); glBindTexture(GL_TEXTURE_1D, paletteTex);
    glBindVertexArray(cursorVAO); // no attributes, the vertex shader makes the triangle from the vertex number
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_1D, 0);
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_BUFFER, 0);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_BUFFER, 0);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
}

// the notes under the cursor with transparency: a lit note is a layer under the notes drawn after it, and its colour changes
// what they let through, which only drawing them again gives. so the columns that can have a lit note are cleared on the
// screen and everything that can be in them is drawn, in order, from the pages that reach into them
static void region_lit(int viewStart, int viewEnd, int32_t tick, float yBottom, float yTop, float ppt, float viewFrac)
{
    int64_t lo, hi;
    int x0, x1;
    if (!lit_ticks(viewEnd, tick, &lo, &hi) || !lit_columns(lo, hi, viewStart, viewFrac, ppt, &x0, &x1)) return;
    lit_region_ticks(lo, hi);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, 0, x1 - x0, fbHeight);
    glClear(GL_COLOR_BUFFER_BIT);
    draw_notes(viewStart, viewEnd, tick, yBottom, yTop, ppt, viewFrac, 1, DP_REGION, quadShader, -1);
    glDisable(GL_SCISSOR_TEST);
}

// draws the notes through the picture that is kept (see above), 0 when it does not (and nothing is drawn). originPx: where
// the view starts, in pixels from tick 0 (scrolling), swept: the sweep of this frame emitted a note or gave one an end,
// incremental: it went on from the last one
static int draw_notes_cached(int viewStart, int viewEnd, int32_t tick, float yBottom, float yTop, float ppt, float viewFrac,
                             int64_t originPx, int incremental, int swept)
{
    const int W = fbWidth, H = fbHeight;
    const int glow = EnableGlow, transp = EnableTransparency;
    const int useId = glow && !transp; // opaque notes: the lit ones are found from the note numbers
    const GLuint prog = useId ? quadShaderId : quadShader;
    const GLint baseLoc = useId ? idBaseLoc : -1;
    static const GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    static const GLfloat clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    static const GLuint clearId[4] = { 0, 0, 0, 0 };
    const int targets = useId ? 2 : 1;
    const int hadPicture = cacheValid;
    // the notes of the picture were drawn with the pitch they had then
    if (cacheValid && (memcmp(cachePitch, pitchOut, sizeof(pitchOut)) || memcmp(cacheGlide, glideSec, sizeof(glideSec))))
        cacheValid = 0;
    // 0: draw all, 1: shift by whole pixels and draw the strip, 2: the picture is as it is, 3: the picture resampled for a small
    // zoom in (a window of fewer ticks), then the strip. [sx0, sx1) of the picture goes to [0, dstEnd), the strip is the rest
    int mode = 0, sx0 = 0, sx1 = 0, dstEnd = 0;
    if (cacheValid && incremental && cacheKey.stationary == stationarynotes && cacheKey.glow == glow && cacheKey.transp == transp &&
        cacheKey.yBottom == yBottom && cacheKey.yTop == yTop)
    {
        if (cacheKey.windowTicks == WindowTicks)
        {
            if (stationarynotes)
            {
                if (cacheKey.viewStart == viewStart && stretch_same(&cacheKey.stretch, &stretch) && cacheNoteHead == noteHead && !swept)
                    mode = 2;
            }
            else
            {
                const int64_t d = originPx - cacheOriginPx;
                if (d == 0) mode = 2;
                else if (d > 0 && d * 2 <= W) { mode = 1; sx0 = (int)d; sx1 = W; dstEnd = W - (int)d; }
            }
        }
        else if (!stationarynotes && WindowTicks < cacheKey.windowTicks && (double)cacheKey.windowTicks <= 1.25 * WindowTicks && cacheScaled < 12)
        {
            // p' = k p + (k O - O'), p a pixel of the picture, O where its view starts (in pixels), k how much the zoom went in
            const double k = (double)cacheKey.windowTicks / WindowTicks;
            const double d0 = k * (double)cacheOriginPx - (double)originPx;
            int end = (int)floor(d0 + k * W);
            if (end > W) end = W;
            const int s0 = (int)floor((0.0 - d0) / k + 0.5), s1 = (int)floor(((double)end - d0) / k + 0.5);
            if (s0 >= 0 && s1 <= W && s1 - s0 >= 2 && end >= W / 2) { mode = 3; sx0 = s0; sx1 = s1; dstEnd = end; }
        }
    }
    // a picture that was resampled is a little off at the edges of the notes: once the zoom is steady it is drawn again
    if (mode != 0 && cacheScaled > 0 && stableFrames >= 20) mode = 0;
    if (mode == 0 && hadPicture && stableFrames < 3) // it would be made again: not while the zoom or the pitch is changing
    {
        cacheValid = 0;
        return 0;
    }
    if (mode == 0)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, cacheFbo[cacheCur]);
        glDrawBuffers(targets, bufs);
        glClearBufferfv(GL_COLOR, 0, clearColor);
        if (useId) glClearBufferuiv(GL_COLOR, 1, clearId);
        draw_notes(viewStart, viewEnd, tick, yBottom, yTop, ppt, viewFrac, 0, DP_ALL, prog, baseLoc);
        cacheScaled = 0;
    }
    else if (mode == 1 || mode == 3)
    {
        const int next = 1 - cacheCur;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, cacheFbo[cacheCur]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, cacheFbo[next]);
        for (int a = 0; a < targets; a++) // the colour and, with the notes numbered, the note numbers
        {
            glReadBuffer(GL_COLOR_ATTACHMENT0 + a);
            glDrawBuffer(GL_COLOR_ATTACHMENT0 + a);
            glBlitFramebuffer(sx0, 0, sx1, H, 0, 0, dstEnd, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        cacheCur = next;
        glBindFramebuffer(GL_FRAMEBUFFER, cacheFbo[cacheCur]);
        glDrawBuffers(targets, bufs);
        if (dstEnd < W)
        {
            glEnable(GL_SCISSOR_TEST);
            glScissor(dstEnd, 0, W - dstEnd, H);
            glClearBufferfv(GL_COLOR, 0, clearColor);
            if (useId) glClearBufferuiv(GL_COLOR, 1, clearId);
            // the first tick of the strip, a pixel early to be safe: a note that ends before it has no pixel in the strip
            dpBoundary = (int64_t)((double)(originPx + dstEnd - 1) * WindowTicks / W);
            draw_notes(viewStart, viewEnd, tick, yBottom, yTop, ppt, viewFrac, 0, DP_STRIP, prog, baseLoc);
            glDisable(GL_SCISSOR_TEST);
        }
        if (mode == 3) cacheScaled++;
    }
    if (useId)
        resolve_to_screen(tick, viewEnd);
    else
    {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, cacheFbo[cacheCur]);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        if (glow && transp)
            region_lit(viewStart, viewEnd, tick, yBottom, yTop, ppt, viewFrac);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    cacheKey.windowTicks = WindowTicks;
    cacheKey.stationary = stationarynotes;
    cacheKey.viewStart = viewStart;
    cacheKey.glow = glow;
    cacheKey.transp = transp;
    cacheKey.yBottom = yBottom;
    cacheKey.yTop = yTop;
    cacheKey.stretch = stretch;
    cacheOriginPx = originPx;
    cacheNoteHead = noteHead;
    memcpy(cachePitch, pitchOut, sizeof(pitchOut));
    memcpy(cacheGlide, glideSec, sizeof(glideSec));
    cacheValid = 1;
    return 1;
}

static void draw_cursor(float cursorX, int screenWidth, float yBottom, float yTop)
{
    glUseProgram(cursorShader);
    glUniform1f(uc_cursorX, cursorX);
    glUniform1f(uc_halfWidth, 1.0f / (float)screenWidth);
    glUniform1f(uc_yBottom, yBottom);
    glUniform1f(uc_yTop, yTop);
    glUniform3f(uc_lineColor, 1.0f, 0.0f, 0.0f);

    glBindVertexArray(cursorVAO);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glUseProgram(0);
}

int fbWidth = 0, fbHeight = 0, enablepitchbendvisualizations = 0, stretchmeasures = 1;
static int pitchWasOn;
void Renderer_Render(int32_t tick, int pad)
{
    if (deferredRingCap > 0)
    {
        pool_resize(deferredRingCap >> PAGE_SHIFT, 0);
        deferredRingCap = -1;
    }

    if (!midiloaded || !isInitialized) return;

    if (paletteUploadPending)
        upload_palette();

    closedThisFrame = 0;
    const int dirtyOK = DirtyRects && fbWidth > 0 && fbHeight > 0;
    float viewFrac = 0.0f;
    int64_t originPx = 0;
    int viewStart;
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
        viewStart = (tick - (WindowTicks >> 1));
    }
    viewStart = MAX(0, MIN(viewStart, maxTick));
    if (dirtyOK && !stationarynotes)
    {
        // the view starts on a whole pixel (a little left of where it was asked to), so the picture of the frame before is the
        // same one shifted by whole pixels. the shader gets the part of a tick that is over as uViewFrac
        originPx = (int64_t)((double)viewStart * fbWidth / WindowTicks); // not negative, so this is the floor
        const double origin = (double)originPx * WindowTicks / fbWidth;
        viewStart = (int)origin;
        viewFrac = (float)(origin - viewStart);
    }
    int viewEnd = MIN(viewStart + WindowTicks + (viewFrac > 0.0f), maxTick);

    if (WindowTicks != lastWindowTicks)
    {
        pixelsPerTick = 2.0f / WindowTicks;
        lastWindowTicks = WindowTicks;
    }

    // a view whose right end moved back (a zoom in) goes on from the last sweep: its notes are all there, beyond the edge
    int incremental = lastSweepEnd >= 0 && viewStart >= lastViewStart;
    const int64_t noteHeadBefore = noteHead;
    if (!incremental)
    {
        // the pages that ended left of the previous view are gone, so a view that moved back needs a new sweep,
        // even when its right end did not move (it stops at the end of the song)
        ring_reset();
        sweep_range(viewStart, viewEnd, 1);
    }
    else if (viewEnd > lastSweepEnd)
        sweep_range(lastSweepEnd + 1, viewEnd, 0);

    lastSweepEnd = incremental ? MAX(lastSweepEnd, viewEnd) : viewEnd;
    lastViewStart = viewStart;
    flush_patches();
    release_pages(viewStart);

    NotesDrawnLastFrame = (int)live_notes();

    float yBottom = -1.0f + 2.0f * pad / fbHeight;
    float yTop = 1.0f - 2.0f * pad / fbHeight;

    if (!enablepitchbendvisualizations)
    {
        if (pitchWasOn) pitch_reset();
        pitchWasOn = 0;
    }
    else
    {
        pitchWasOn = 1;
        pitch_update(tick);
    }
    // the picture that is kept is not worth it while the zoom or the pitch is changing from frame to frame, and notes that
    // glide change by themselves
    int gliding = 0;
    if (enablepitchbendvisualizations)
        for (int i = 0; i < 256; i++)
            if (glideSec[i] > 0.0f) { gliding = 1; break; }
    {
        static int prevWT;
        static float prevPitch[256], prevGlide[256];
        const int moving = WindowTicks != prevWT || memcmp(prevPitch, pitchOut, sizeof(pitchOut)) || memcmp(prevGlide, glideSec, sizeof(glideSec));
        stableFrames = moving ? 0 : (stableFrames < 1000 ? stableFrames + 1 : stableFrames);
        prevWT = WindowTicks;
        memcpy(prevPitch, pitchOut, sizeof(pitchOut));
        memcpy(prevGlide, glideSec, sizeof(glideSec));
    }
    if (NotesDrawnLastFrame > 0)
    {
        int drawn = 0;
        const int needIds = EnableGlow && !EnableTransparency;
        if (dirtyOK && !gliding && !(EnableGlow && EnableTransparency && stretch.n > 0) && cache_ensure() && (!needIds || ids_ready()) &&
            cache_pays(originPx, NotesDrawnLastFrame, viewEnd, tick))
            drawn = draw_notes_cached(viewStart, viewEnd, tick, yBottom, yTop, pixelsPerTick, viewFrac, originPx, incremental,
                                      noteHead != noteHeadBefore || closedThisFrame);
        if (!drawn)
        {
            cacheValid = 0;
            draw_notes(viewStart, viewEnd, tick, yBottom, yTop, pixelsPerTick, viewFrac, EnableGlow, DP_ALL, quadShader, -1);
        }
    }
    else
        cacheValid = 0;
    lastOriginPx = originPx;
    draw_cursor(stretch.n > 0 ? stretch_x(&stretch, tick) : ((float)(tick - viewStart) - viewFrac) * pixelsPerTick - 1.0f, fbWidth, yBottom, yTop);
}