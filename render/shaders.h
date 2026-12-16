#ifndef SHADERS_H
#define SHADERS_H

#include "../third_party/glad/include/glad/glad.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#define FRAME_BLOCK \
"layout(std140, binding = 0) uniform FrameData {\n" \
"    vec3 uMetrics;\n" \
"    int uGlowEnabled;\n" \
"    int uViewStart;\n" \
"    int uViewEnd;\n" \
"    int uCurrentTick;\n" \
"    int uTransparencyEnabled;\n" \
"    float uViewFrac;\n" \
"    vec4 uPitch[64];\n" \
"    vec4 uGlide[64];\n" \
"    ivec4 uStretch;\n" \
"    ivec4 uPieceT[32];\n" \
"    vec4 uPieceF[32];\n" \
"};\n"

// the glow and the opacity are decided here, once per vertex of a note, so a single flat vec4 (rgb, final alpha) goes to the
// fragment shader, which only writes it
static const char* QuadVertSrc =
"#version 420 core\n"
"layout(location = 0) in int aStartTick;\n"
"layout(location = 1) in int aEndTick;\n"
"layout(location = 2) in uint aPackedData;\n"
FRAME_BLOCK
"uniform sampler1D uPalette;\n"
"flat out vec4 vColor;\n"
// the place of the note in the note buffers plus one (0 is no note), for the pass that lights the notes under the cursor (see
// draw_notes_cached). gl_InstanceID does not count the base instance of the draw, so the draw says it
"flat out uint vId;\n"
"uniform int uBaseInstance;\n"
// stationary pages with equal measures (see stretch.h): the place of a tick in the page, -1 .. 1. the CPU has worked the map
// out as pieces (start tick, x at the start, x per tick), so this is a pick and one multiply add
"float stretchX(int t) {\n"
"    int g = 0;\n"
"    for (int k = 1; k < uStretch.x; k++) if (t >= uPieceT[k].x) g = k;\n"
"    return uPieceF[g].x + float(t - uPieceT[g].x) * uPieceF[g].y;\n"
"}\n"
"void main() {\n"
"    int endTick = aEndTick > 0 ? aEndTick : uViewEnd;\n"
"    bool isEnd = (uint(gl_VertexID) & 1u) != 0u;\n"
"    bool isTop = ((uint(gl_VertexID) >> 1) & 1u) != 0u;\n"
"    int t = isEnd ? endTick : aStartTick;\n"
"    float x = (uStretch.x > 0) ? stretchX(t) : (float(t - uViewStart) - uViewFrac) * uMetrics.x - 1.0;\n"
"    uint chan = (aPackedData >> 16) & 0xFFu;\n"
"    float shift = uPitch[chan >> 2][chan & 3u];\n" // semitones the channel is bent at the cursor, the whole note moves with it
// portamento: delta (the top byte, signed) is how many keys the note starts from where it lands. only the note the cursor is in
// is shifted: all of delta when the cursor reaches its start, less as the cursor goes through the first uGlide ticks, none
// after. notes ahead of the cursor and the ones behind it are in their own rows, so a line of notes keeps its shape
"    float g = uGlide[chan >> 2][chan & 3u];\n"
"    float glide = 0.0;\n"
"    if (g > 0.0 && uCurrentTick >= aStartTick)\n"
"        glide = float(int(aPackedData) >> 24) * (1.0 - clamp(float(uCurrentTick - aStartTick) / g, 0.0, 1.0));\n"
"    float y = uMetrics.y + (float(((aPackedData >> 8) & 0xFFu) + uint(isTop)) + shift + glide) * uMetrics.z;\n"
"    vec3 color = texelFetch(uPalette, int(chan), 0).rgb;\n"
"    bool lit = uCurrentTick >= aStartTick && uCurrentTick <= endTick;\n"
"    color = (uGlowEnabled == 1 && lit) ? min(color * 2.0 + 0.1, vec3(1.0)) : color;\n"
"    float opacity = (uTransparencyEnabled == 1) ? float(((aPackedData & 0xFFu) + 1u)) / 128.0 : 1.0;\n"
"    vColor = vec4(color, opacity);\n"
"    vId = uint(uBaseInstance + gl_InstanceID) + 1u;\n"
"    gl_Position = vec4(x, y, 0, 1.0);\n"
"}\n";

static const char* QuadFragSrc =
"#version 420 core\n"
"flat in vec4 vColor;\n"
"out vec4 fragColor;\n"
"void main() { fragColor = vColor; }\n";

// the same, and the number of the note the pixel belongs to goes to a second target
static const char* QuadFragIdSrc =
"#version 420 core\n"
"flat in vec4 vColor;\n"
"flat in uint vId;\n"
"layout(location = 0) out vec4 fragColor;\n"
"layout(location = 1) out uint fragId;\n"
"void main() { fragColor = vColor; fragId = vId; }\n";

// puts the picture of the notes on the screen, with the notes under the cursor lit. the picture was drawn with no note lit, and
// for every pixel it has the number of the note on top there. so the lit pixels are the ones whose note is lit, and they get
// what the vertex shader gives a lit note (the same expression), everything else is the picture as it is. that is what drawing
// all the notes in order gives, and the notes are not drawn again
static const char* ResolveVertSrc =
"#version 420 core\n"
"void main() {\n"
"    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
"    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
"}\n";

static const char* ResolveFragSrc =
"#version 420 core\n"
"layout(location = 0) out vec4 fragColor;\n"
"uniform sampler2D uColorTex;\n"
"uniform usampler2D uIdTex;\n"
"uniform usamplerBuffer uNoteData;\n"   // StartTick, PackedData of every note
"uniform usamplerBuffer uNoteEnd;\n"    // EndTick of every note (0: still sounding)
"uniform sampler1D uPalette;\n"
"uniform int uTick;\n"
"uniform int uViewEnd;\n"
"void main() {\n"
"    ivec2 p = ivec2(gl_FragCoord.xy);\n"
"    vec4 base = texelFetch(uColorTex, p, 0);\n"
"    uint id = texelFetch(uIdTex, p, 0).r;\n"
"    if (id == 0u) { fragColor = base; return; }\n"
"    uvec2 d = texelFetch(uNoteData, int(id - 1u)).rg;\n"
"    int startTick = int(d.x);\n"
"    int e = int(texelFetch(uNoteEnd, int(id - 1u)).r);\n"
"    int endTick = e > 0 ? e : uViewEnd;\n"
"    if (!(uTick >= startTick && uTick <= endTick)) { fragColor = base; return; }\n"
"    uint chan = (d.y >> 16) & 0xFFu;\n"
"    vec3 color = texelFetch(uPalette, int(chan), 0).rgb;\n"
"    fragColor = vec4(min(color * 2.0 + 0.1, vec3(1.0)), 1.0);\n"
"}\n";

// stores the end tick of one note per point into the note buffer, an image over it, so what a patch costs does not depend
// on the page it is in. every point goes to the one pixel of a 1x1 target and its fragment does the store
static const char* PatchVertSrc =
"#version 420 core\n"
"layout(location = 0) in uvec2 aPatch;\n"
"flat out uvec2 vPatch;\n"
"void main() {\n"
"    vPatch = aPatch;\n"
"    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
"}\n";

static const char* PatchFragSrc =
"#version 420 core\n"
"layout(r32ui) uniform writeonly uimageBuffer uNotes;\n"
"flat in uvec2 vPatch;\n"
"void main() {\n"
"    imageStore(uNotes, int(vPatch.x), uvec4(vPatch.y));\n"
"}\n";

static const char* CursorVertSrc =
"#version 420 core\n"
"uniform float uCursorX;\n"
"uniform float uHalfWidthNDC;\n"
"uniform float uYBottom;\n"
"uniform float uYTop;\n"
"void main()\n"
"{\n"
"    bool isRight = (uint(gl_VertexID) & 1u) != 0u;\n"
"    bool isTop = ((uint(gl_VertexID) >> 1) & 1u) != 0u;\n"
"    float x = uCursorX + (isRight ? uHalfWidthNDC : -uHalfWidthNDC);\n"
"    float y = isTop ? uYTop : uYBottom;\n"
"    gl_Position = vec4(x, y, 0.0, 1.0);\n"
"}\n";

static const char* CursorFragSrc =
"#version 420 core\n"
"uniform vec3 uLineColor;\n"
"out vec4 fragColor;\n"
"void main() { fragColor = vec4(uLineColor, 1.0); }\n";

static GLuint compile_stage(GLenum type, const char* src)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[2048];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "shader compile error:\n%s\n", log);
        exit(1);
    }
    return shader;
}

// the same as build_shader for a program that is not needed to run: 0, and a message, when it does not build
static GLuint try_stage(GLenum type, const char* src)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[2048];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "shader compile error:\n%s\n", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static GLuint try_build_shader(const char* vert, const char* frag)
{
    GLuint v = try_stage(GL_VERTEX_SHADER, vert);
    GLuint f = try_stage(GL_FRAGMENT_SHADER, frag);
    if (!v || !f)
    {
        if (v) glDeleteShader(v);
        if (f) glDeleteShader(f);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, v);
    glAttachShader(prog, f);
    glLinkProgram(prog);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[2048];
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        fprintf(stderr, "shader link error:\n%s\n", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

static GLuint build_shader(const char* vert, const char* frag, int isscatter)
{
    GLuint v = compile_stage(GL_VERTEX_SHADER, vert);
    GLuint f = compile_stage(GL_FRAGMENT_SHADER, frag);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, v);
    glAttachShader(prog, f);
    
    if (isscatter)
    {
        const char* varyings[] = { "outStart", "outEnd", "outPacked" }; // the layout of a RenderNote
        glTransformFeedbackVaryings(prog, 3, varyings, GL_INTERLEAVED_ATTRIBS);
    }

    glLinkProgram(prog);
    GLint ok;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[2048];
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        fprintf(stderr, "shader link error:\n%s\n", log);
        exit(1);
    }
    glDeleteShader(v);
    glDeleteShader(f);
    return prog;
}

#endif