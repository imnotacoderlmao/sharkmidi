#include "renderer.h"
#include "shaders.h"
#include "../parse/midistorage.h"
#include "../parse/parser.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "../misc/util.h"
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
    int32_t pad[4];      // the std140 block is 48 bytes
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
} PageInfo; // phys -1: freed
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
static GLuint patchShader, patchVao, patchVbo, noteTex, patchFbo, patchRb;
static GLint maxNoteTexels;   // GL_MAX_TEXTURE_BUFFER_SIZE, the pool can not have more notes than this (a note is one texel of the end buffer)

static int paletteUploadPending = 0;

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
static int64_t kbTracks;     // tracks kbTab has room for
#define MAX_RANK 4095         // tracks above this share the last rank when notes start on the same tick
static uint32_t maxTrackSeen; // highest track (capped at MAX_RANK) a sweep has met
static KbChunk* kbChunks;
static int kbChunkCount, kbChunkCap;
static int kbUsed;           // blocks used in the last chunk

// notes that are already sounding where a full sweep starts (see restore_sounding). tick is the start of the note,
// pos orders notes of one tick back into file order, unmatched is how many note ons of the key are still open
typedef struct 
{ 
    int64_t tick; 
    int64_t pos; 
    uint32_t track; 
    uint32_t unmatched; 
    uint8_t st, key, vel; 
} Sounding;
typedef struct 
{ 
    int64_t tick; 
    uint32_t track; 
    uint8_t st, key, third; 
} RevEvent;
static Sounding* snd;
static RevEvent* rev;
static int64_t sndN, sndCap, revCap;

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
    kbTracks = n;
}

static float pixelsPerTick;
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
}

// ---- pages ----------------------------------------------------------------------------------------------------
// every page back to the free queue in order, nothing in the buffer is kept
static void ring_reset(void)
{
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
    glMemoryBarrier(GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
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
    pages[pageHi++] = (PageInfo){phys, 0, 0};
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
    free(pages);
    free(patches);
    free(snd);
    free(rev);
    pages = NULL;
    patches = NULL;
    snd = NULL;
    rev = NULL;
    sndN = sndCap = revCap = 0;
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
            if (UNLIKELY((noteHead & PAGE_MASK) == 0)) page_push(bn);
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
            do {
                b = *p++;
                const uint32_t key = b & 0x7F;
                if (key_on(&kb[key], (uint32_t)noteHead))
                {
                    if (UNLIKELY((noteHead & PAGE_MASK) == 0)) { *bnp = bn; page_push(bnp); bn = *bnp; }
                    pages[pageHi - 1].open++;
                    noteHead++;
                    batch[bn++] = (RenderNote){.StartTick = (int32_t)tick, .EndTick = 0, .PackedData = packed | (key << 8)};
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
    int64_t low = 0;
    int64_t high = (int64_t)activetickcount - 1;
    int64_t ans = activetickcount;

    while (low <= high)
    {
        int64_t mid = low + (high - low) / 2;
        if (timingArr[mid].tick >= targetTick)
        {
            ans = mid;
            high = mid - 1;
        }
        else
            low = mid + 1;
    }
    return ans;
}


// ---- sounding notes at the start of a full sweep ------------------------------------------------------------------
// a full sweep (seek, zoom, jump back) used to start one window before the view, so a note that started earlier and is
// still sounding was never loaded. restore_sounding rebuilds those notes by reading the events before idx0 backwards:
// per key, a note off is a pending off, a note on with a pending off cancels it, a note on with nothing pending is
// still sounding (with nested ons the earliest unmatched one started the note, the number of them is the key's count,
// as in process_one_event). the notes go into the pages first, in start order, then the normal sweep goes on from the view.
// only RENDER_BACK_BYTES of events (or twice the swept window, if bigger) are read back: a note that is still sounding
// from before that is missed
#ifndef RENDER_BACK_BYTES
#define RENDER_BACK_BYTES (16 << 20)
#endif
#ifndef BACK_CHUNK
#define BACK_CHUNK (256 << 10)
#endif

static inline KeyHeader* kb_block(uint32_t track, uint32_t channel)
{
    if (UNLIKELY(track >= (uint64_t)kbTracks)) kb_grow(track);
    KeyHeader** slot = &kbTab[((int64_t)track << 4) | channel];
    if (UNLIKELY(!*slot)) *slot = kb_alloc();
    return *slot;
}

static void __attribute__((noinline)) rev_grow(void)
{
    revCap = revCap ? revCap * 2 : (1 << 16);
    rev = (RevEvent*)realloc(rev, (size_t)revCap * sizeof(RevEvent));
}

static int cmp_sounding(const void* a, const void* b)
{
    const Sounding* x = (const Sounding*)a;
    const Sounding* y = (const Sounding*)b;
    if (x->tick != y->tick) return x->tick < y->tick ? -1 : 1;
    if (x->track != y->track) return x->track < y->track ? -1 : 1;
    return (x->pos < y->pos) - (x->pos > y->pos); // earlier in the file = larger pos, first
}

static void restore_sounding(int64_t idx0, int64_t idxEnd)
{
    kb_zero();
    sndN = 0;
    if (idx0 <= 0 || timingArr == NULL || !Events_Present()) return;
    int64_t budget = RENDER_BACK_BYTES;
    if (idxEnd > idx0)
    {
        int64_t window = 2 * (timingArr[idxEnd].event_offset - timingArr[idx0].event_offset);
        if (window > budget) budget = window;
    }
    const int64_t endOff = timingArr[idx0].event_offset;
    int64_t pos = 0;
    for (int64_t ce = idx0; ce > 0;)
    {
        int64_t cs = ce - 1;
        while (cs > 0 && timingArr[ce].event_offset - timingArr[cs - 1].event_offset <= BACK_CHUNK) cs--;
        if (endOff - timingArr[cs].event_offset > budget) break;

        // the chunk, decoded forward
        int64_t n = 0;
        int64_t cur = timingArr[cs].event_offset;
        int64_t gs = 0, gi = 0;
        const int indexed = trackGroups.runs && trackGroups.count > 0;
        if (indexed)
        {
            gi = tg_find(&trackGroups, cur, &gs);
            while ((gi < trackGroups.count) && (gs + trackGroups.runs[gi] <= cur))
                gs += trackGroups.runs[gi++];
        }
        for (int64_t idx = cs; idx < ce; idx++)
        {
            const int64_t tick = timingArr[idx].tick;
            const int64_t nextOffset = timingArr[idx + 1].event_offset;
            while (cur < nextOffset)
            {
                uint32_t track = 0;
                int64_t groupEnd = nextOffset;
                if (indexed && gi < trackGroups.count)
                {
                    track = trackGroups.tracks[gi];
                    groupEnd = gs + trackGroups.runs[gi];
                }
                int64_t runEnd = groupEnd < nextOffset ? groupEnd : nextOffset;
                // the body is one parenthesised expression: a macro argument splits at every comma outside ()
                const uint8_t* messages = ev_base(&evReader, cur, runEnd);
                EV_RUNS(messages + cur, messages + runEnd, st, third, key, ,
                {
                    if (UNLIKELY(n == revCap)) rev_grow();
                    rev[n++] = ((RevEvent){tick, track, (uint8_t)st, (uint8_t)key, (uint8_t)third});
                });
                cur = runEnd;
                if (indexed && gi < trackGroups.count && cur >= groupEnd)
                {
                    gs = groupEnd;
                    gi++;
                }
            }
        }

        // the same events, last first
        for (int64_t i = n - 1; i >= 0; i--, pos++)
        {
            const RevEvent* e = &rev[i];
            const uint32_t statusHigh = e->st & 0xF0u;
            if (statusHigh != 0x90 && statusHigh != 0x80) continue;
            // count: note offs still to be matched. slot: 1 + the index of its sounding note
            KeyHeader* k = &kb_block(e->track, e->st & 0x0Fu)[e->key];
            if (statusHigh == 0x80)
                k->count++;
            else if (k->count > 0)
                k->count--;
#ifdef DONT_OVERLAP_REMOVE
            else // every note on that is not matched is a sounding note of its own (the note offs end the newest note first, as key_off does)
            {
                if (UNLIKELY(sndN == sndCap))
                {
                    sndCap = sndCap ? sndCap * 2 : 1024;
                    snd = (Sounding*)realloc(snd, (size_t)sndCap * sizeof(Sounding));
                }
                snd[sndN++] = (Sounding){.tick = e->tick, .pos = pos, .track = e->track, .unmatched = 1, .st = e->st, .key = e->key, .vel = e->third};
            }
#else
            else
            {
                if (k->slot == 0)
                {
                    if (UNLIKELY(sndN == sndCap))
                    {
                        sndCap = sndCap ? sndCap * 2 : 1024;
                        snd = (Sounding*)realloc(snd, (size_t)sndCap * sizeof(Sounding));
                    }
                    snd[sndN] = (Sounding){0};
                    k->slot = (uint32_t)++sndN;
                }
                Sounding* sn = &snd[k->slot - 1];
                sn->unmatched++;
                sn->tick = e->tick; // an earlier one than the last, it is the one that started the note
                sn->pos = pos;
                sn->track = e->track;
                sn->st = e->st;
                sn->key = e->key;
                sn->vel = e->third;
            }
#endif
        }
        ce = cs;
    }

    kb_zero();
    if (sndN == 0) return;
    qsort(snd, (size_t)sndN, sizeof(Sounding), cmp_sounding);
    int bn = batchN;
    for (int64_t i = 0; i < sndN; i++)
    {
        const Sounding* sn = &snd[i];
        KeyHeader* k = &kb_block(sn->track, sn->st & 0x0Fu)[sn->key];
        const uint32_t color = ((sn->track & 15) << 4) | (sn->st & 0x0F);
        process_one_event(k, 0x90, sn->key, sn->vel, color, sn->tick, &bn);
#ifndef DONT_OVERLAP_REMOVE
        k->count = (int32_t)sn->unmatched;
#endif
    }
    batchN = bn;
    flush_batch();
}

static void sweep_range(int64_t fromTick, int64_t toTick)
{
    if (activetickcount == 0 || timingArr == NULL) return;

    int64_t limit = toTick < maxTick ? toTick : maxTick;
    int bn = batchN;

    int64_t idx = find_active_tick_idx(fromTick);
    if (idx >= activetickcount) return;

    int64_t currentOffset = timingArr[idx].event_offset;
    int64_t groupStart = 0; // event offset where run groupIdx starts
    int64_t groupIdx = (trackGroups.runs && trackGroups.count > 0) ? tg_find(&trackGroups, currentOffset, &groupStart) : 0;

    while ((groupIdx < trackGroups.count) && (groupStart + trackGroups.runs[groupIdx] <= currentOffset))
        groupStart += trackGroups.runs[groupIdx++];
    while (idx < activetickcount && timingArr[idx].tick <= limit)
    {
        int64_t tick = timingArr[idx].tick;
        int64_t nextOffset = timingArr[idx + 1].event_offset;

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

// the live pages in order, a run of pages that are also next to each other in the buffer is one draw
static void draw_pages(void)
{
    glBindVertexArray(vao);
    int64_t i = pageLo;
    while (i < pageHi)
    {
        if (pages[i].phys < 0) { i++; continue; }
        int64_t j = i;
        int64_t notes = PAGE_NOTES;
        while (j + 1 < pageHi && pages[j + 1].phys == pages[j].phys + 1)
            j++, notes += PAGE_NOTES;
        if (j == pageHi - 1) // the newest page is not full
            notes -= PAGE_NOTES - (noteHead - (((pageOrigin + j) << PAGE_SHIFT)));
        else if (i == pageHi - 1)
            notes = noteHead - ((pageOrigin + i) << PAGE_SHIFT);
        glDrawArraysInstancedBaseInstance(GL_TRIANGLE_STRIP, 0, 4, (GLsizei)notes, (GLuint)((int64_t)pages[i].phys * PAGE_NOTES));
        i = j + 1;
    }
}

static void draw_notes(int viewStart, int viewEnd, int32_t tick, float yBottom, float yTop, float pixelsPerTick)
{
    float yStep = (yTop - yBottom) / 128.0f;
    FrameUniforms uniforms = {
        .uMetrics = { pixelsPerTick, yBottom, yStep },
        .uGlowEnabled = EnableGlow,
        .uViewStart = viewStart,
        .uViewEnd = viewEnd,
        .uCurrentTick = tick,
        .uTransparencyEnabled = EnableTransparency,
    };

    glBindBuffer(GL_UNIFORM_BUFFER, frameUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(FrameUniforms), &uniforms);

    glUseProgram(quadShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_1D, paletteTex);
    draw_pages();
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_1D, 0);
    glUseProgram(0);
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

int fbWidth = 0, fbHeight = 0;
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

    int viewStart;
    if (stationarynotes)
    {
        // a page is StationaryBars whole measures, counted from measure 0, so it flips on a measure line whatever the time
        // signature is. a signature change inside a page makes that page longer or shorter, so the window follows the page
        int64_t bars = MAX(1, MIN(StationaryBars, 1 << 20));
        int64_t first = (TimeSig_MeasureAt(tick) / bars) * bars;
        int64_t pageStart = TimeSig_MeasureStart(first);
        WindowTicks = (int)MAX(1, MIN(TimeSig_MeasureStart(first + bars) - pageStart, MAX_WINDOW_TICKS));
        viewStart = (int)MIN(pageStart, maxTick);
    }
    else
    {
        // zoom keys and dynamic scroll can push this to 0 (division by zero below) or overflow int math
        WindowTicks = MAX(1, MIN(WindowTicks, MAX_WINDOW_TICKS));
        viewStart = (tick - (WindowTicks >> 1));
    }
    viewStart = MAX(0, MIN(viewStart, maxTick));
    int viewEnd = MIN(viewStart + WindowTicks, maxTick);

    if (WindowTicks != lastWindowTicks)
    {
        pixelsPerTick = 2.0f / WindowTicks;
        lastWindowTicks = WindowTicks;
    }

    // the pages that ended left of the previous view are gone, so a view that moved back needs a new sweep,
    // even when its right end did not move (it stops at the end of the song)
    int incremental = lastSweepEnd >= 0 && viewEnd >= lastSweepEnd && viewStart >= lastViewStart;
    if (incremental && (viewEnd - lastSweepEnd) >= WindowTicks)
    {
        // the view moved by more than its width (a high tick rate, or a long frame). what was skipped is still swept, so
        // the notes sounding at the new view are there without reading anything back: a fresh sweep with restore_sounding
        // has to read back as much, and the whole budget of it every frame. beyond that many bytes of events a fresh
        // sweep is the cheaper one (a seek)
        int64_t skipped = timingArr[find_active_tick_idx((int64_t)viewEnd + 1)].event_offset - timingArr[find_active_tick_idx((int64_t)lastSweepEnd + 1)].event_offset;
        incremental = skipped <= RENDER_BACK_BYTES;
    }

    if (!incremental)
    {
        ring_reset();
        restore_sounding(find_active_tick_idx(viewStart), find_active_tick_idx((int64_t)viewEnd + 1)); // notes already sounding at the view
        sweep_range(viewStart, viewEnd);
    }
    else
    {
        sweep_range(lastSweepEnd + 1, viewEnd);
    }

    lastSweepEnd = viewEnd;
    lastViewStart = viewStart;
    flush_patches();
    release_pages(viewStart);

    NotesDrawnLastFrame = (int)live_notes();

    float yBottom = -1.0f + 2.0f * pad / fbHeight;
    float yTop = 1.0f - 2.0f * pad / fbHeight;

    if (NotesDrawnLastFrame > 0)
        draw_notes(viewStart, viewEnd, tick, yBottom, yTop, pixelsPerTick);
    draw_cursor((float)(tick - viewStart) * pixelsPerTick - 1.0f, fbWidth, yBottom, yTop);
}