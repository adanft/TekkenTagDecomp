/*
 * The OpenGL 3.3 device (gpu.h): what gs_hw.c asks of a GPU, in GL calls. GL is loaded through the window's loader
 * (SDL_GL_GetProcAddress) into the table below; nothing links against libGL.
 *
 * It issues only what changes: the fixed-function state is diffed against what GL holds, a program's uniforms are
 * set from its parameter block member by member when that member changed (GL keeps each program's uniforms, so this
 * is what the back end used to do by hand), framebuffers are cached by their textures, texture bindings by slot. Texture uploads
 * go through a pixel buffer ring (TTT_GL_PBO=0: straight from the CPU's memory). Uploads and creation use a unit of
 * their own, so the slots' bindings never change behind gs_hw.c's back.
 *
 * Integer only: clear colours arrive as float bit patterns.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu.h"

#define memset __builtin_memset
#define memcpy __builtin_memcpy
#define memcmp __builtin_memcmp

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef intptr_t GLintptr, GLsizeiptr;
typedef unsigned char GLboolean;
typedef char GLchar;

#define GL_POINTS                    0x0000
#define GL_LINES                     0x0001
#define GL_TRIANGLES                 0x0004
#define GL_TRIANGLE_STRIP            0x0005
#define GL_NEVER                     0x0200
#define GL_GREATER                   0x0204
#define GL_GEQUAL                    0x0206
#define GL_ALWAYS                    0x0207
#define GL_ZERO                      0
#define GL_ONE                       1
#define GL_SRC1_ALPHA                0x8589
#define GL_SRC_ALPHA                 0x0302
#define GL_ONE_MINUS_SRC_ALPHA       0x0303
#define GL_FUNC_ADD                  0x8006
#define GL_FUNC_SUBTRACT             0x800A
#define GL_FUNC_REVERSE_SUBTRACT     0x800B
#define GL_BLEND                     0x0BE2
#define GL_DEPTH_TEST                0x0B71
#define GL_CULL_FACE                 0x0B44
#define GL_DITHER                    0x0BD0
#define GL_SCISSOR_TEST              0x0C11
#define GL_TEXTURE_2D                0x0DE1
#define GL_TEXTURE_BUFFER            0x8C2A
#define GL_TEXTURE0                  0x84C0
#define GL_TEXTURE_MIN_FILTER        0x2801
#define GL_TEXTURE_MAG_FILTER        0x2800
#define GL_NEAREST                   0x2600
#define GL_LINEAR                    0x2601
#define GL_LINEAR_MIPMAP_LINEAR      0x2703
#define GL_TEXTURE_WRAP_S            0x2802
#define GL_TEXTURE_WRAP_T            0x2803
#define GL_CLAMP_TO_EDGE             0x812F
#define GL_REPEAT                    0x2901
#define GL_RGBA                      0x1908
#define GL_RGBA8                     0x8058
#define GL_RGBA16F                   0x881A
#define GL_RGBA8UI                   0x8D7C
#define GL_RGBA32UI                  0x8D70
#define GL_R16UI                     0x8234
#define GL_RGBA_INTEGER              0x8D99
#define GL_RED_INTEGER               0x8D94
#define GL_DEPTH_COMPONENT           0x1902
#define GL_DEPTH_COMPONENT32F        0x8CAC
#define GL_UNSIGNED_BYTE             0x1401
#define GL_UNSIGNED_SHORT            0x1403
#define GL_INT                       0x1404
#define GL_UNSIGNED_INT              0x1405
#define GL_FLOAT                     0x1406
#define GL_HALF_FLOAT                0x140B
#define GL_MAX_TEXTURE_SIZE          0x0D33
#define GL_SAMPLES_PASSED            0x8914
#define GL_QUERY_RESULT              0x8866
#define GL_QUERY_RESULT_AVAILABLE    0x8867
#define GL_TIME_ELAPSED              0x88BF
#define GL_TIMESTAMP                 0x8E28
#define GL_READ_FRAMEBUFFER          0x8CA8
#define GL_DRAW_FRAMEBUFFER          0x8CA9
#define GL_COLOR_ATTACHMENT0         0x8CE0
#define GL_DEPTH_ATTACHMENT          0x8D00
#define GL_FRAMEBUFFER_COMPLETE      0x8CD5
#define GL_COLOR_BUFFER_BIT          0x4000
#define GL_COLOR                     0x1800
#define GL_NONE                      0
#define GL_BACK                      0x0405
#define GL_ARRAY_BUFFER              0x8892
#define GL_STREAM_DRAW               0x88E0
#define GL_PIXEL_UNPACK_BUFFER       0x88EC
#define GL_VERTEX_SHADER             0x8B31
#define GL_FRAGMENT_SHADER           0x8B30
#define GL_COMPILE_STATUS            0x8B81
#define GL_LINK_STATUS               0x8B82
#define GL_VERSION                   0x1F02
#define GL_RENDERER                  0x1F01
#define GL_PACK_ALIGNMENT            0x0D05
#define GL_UNPACK_ALIGNMENT          0x0CF5
#define GL_MAX_TEXTURE_BUFFER_SIZE   0x8C2B
#define GL_NUM_EXTENSIONS            0x821D
#define GL_EXTENSIONS                0x1F03
#define GL_MAP_WRITE_BIT             0x0002
#define GL_MAP_INVALIDATE_RANGE_BIT  0x0004
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#define GL_MAP_UNSYNCHRONIZED_BIT    0x0020
#define GL_COLOR_LOGIC_OP            0x0BF2
#define GL_AND                       0x1501
#define GL_OR                        0x1507

static struct {
    GLenum (*GetError)(void);
    const unsigned char *(*GetString)(GLenum);
    void (*Enable)(GLenum);
    void (*Disable)(GLenum);
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (*Scissor)(GLint, GLint, GLsizei, GLsizei);
    void (*ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
    void (*LogicOp)(GLenum);
    void (*DepthMask)(GLboolean);
    void (*DepthFunc)(GLenum);
    void (*BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
    void (*BlendEquationSeparate)(GLenum, GLenum);
    void (*ClearBufferfv)(GLenum, GLint, const void *);
    void (*GenTextures)(GLsizei, GLuint *);
    void (*DeleteTextures)(GLsizei, const GLuint *);
    void (*BindTexture)(GLenum, GLuint);
    void (*ActiveTexture)(GLenum);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*TexBuffer)(GLenum, GLenum, GLuint);
    void (*PixelStorei)(GLenum, GLint);
    void (*GenFramebuffers)(GLsizei, GLuint *);
    void (*DeleteFramebuffers)(GLsizei, const GLuint *);
    void (*BindFramebuffer)(GLenum, GLuint);
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*CheckFramebufferStatus)(GLenum);
    void (*DrawBuffer)(GLenum);
    void (*ReadBuffer)(GLenum);
    void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
    void (*GenBuffers)(GLsizei, GLuint *);
    void (*BindBuffer)(GLenum, GLuint);
    void (*BufferData)(GLenum, GLsizeiptr, const void *, GLenum);
    void (*BufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
    void (*GenVertexArrays)(GLsizei, GLuint *);
    void (*BindVertexArray)(GLuint);
    void (*EnableVertexAttribArray)(GLuint);
    void (*VertexAttribIPointer)(GLuint, GLint, GLenum, GLsizei, const void *);
    void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    GLuint (*CreateShader)(GLenum);
    void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (*CompileShader)(GLuint);
    void (*GetShaderiv)(GLuint, GLenum, GLint *);
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    GLuint (*CreateProgram)(void);
    void (*AttachShader)(GLuint, GLuint);
    void (*LinkProgram)(GLuint);
    void (*GetProgramiv)(GLuint, GLenum, GLint *);
    void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void (*UseProgram)(GLuint);
    GLint (*GetUniformLocation)(GLuint, const GLchar *);
    void (*Uniform1i)(GLint, GLint);
    void (*Uniform2i)(GLint, GLint, GLint);
    void (*Uniform1ui)(GLint, GLuint);
    void (*Uniform4iv)(GLint, GLsizei, const GLint *);
    void (*Uniform4uiv)(GLint, GLsizei, const GLuint *);
    void (*DrawArrays)(GLenum, GLint, GLsizei);
    void (*Finish)(void);
    void *(*MapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
    GLboolean (*UnmapBuffer)(GLenum);
    void (*GetIntegerv)(GLenum, GLint *);
    void (*GenerateMipmap)(GLenum);
    void (*GenQueries)(GLsizei, GLuint *);
    void (*BeginQuery)(GLenum, GLuint);
    void (*EndQuery)(GLenum);
    void (*GetQueryObjectuiv)(GLuint, GLenum, GLuint *);
    void (*GetQueryObjectui64v)(GLuint, GLenum, uint64_t *);
    void (*QueryCounter)(GLuint, GLenum); /* optional (GL 3.3 has it; loaded if there) */
    /* optional: GL 4.3 or ARB_copy_image (gl_copy without binding framebuffers) */
    void (*CopyImageSubData)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint,
                             GLsizei, GLsizei, GLsizei);
    const unsigned char *(*GetStringi)(GLenum, GLuint);
} gl;

static const struct {
    const char *name;
    size_t offset;
} kGlFuncs[] = {
#define F(n) {"gl" #n, offsetof(__typeof__(gl), n)}
        F(GetError),
        F(GetString),
        F(Enable),
        F(Disable),
        F(Viewport),
        F(Scissor),
        F(ColorMask),
        F(LogicOp),
        F(DepthMask),
        F(DepthFunc),
        F(BlendFuncSeparate),
        F(BlendEquationSeparate),
        F(ClearBufferfv),
        F(GenTextures),
        F(DeleteTextures),
        F(BindTexture),
        F(ActiveTexture),
        F(TexImage2D),
        F(TexSubImage2D),
        F(TexParameteri),
        F(TexBuffer),
        F(PixelStorei),
        F(GenFramebuffers),
        F(DeleteFramebuffers),
        F(BindFramebuffer),
        F(FramebufferTexture2D),
        F(CheckFramebufferStatus),
        F(DrawBuffer),
        F(ReadBuffer),
        F(BlitFramebuffer),
        F(ReadPixels),
        F(GenBuffers),
        F(BindBuffer),
        F(BufferData),
        F(BufferSubData),
        F(GenVertexArrays),
        F(BindVertexArray),
        F(EnableVertexAttribArray),
        F(VertexAttribIPointer),
        F(VertexAttribPointer),
        F(CreateShader),
        F(ShaderSource),
        F(CompileShader),
        F(GetShaderiv),
        F(GetShaderInfoLog),
        F(CreateProgram),
        F(AttachShader),
        F(LinkProgram),
        F(GetProgramiv),
        F(GetProgramInfoLog),
        F(UseProgram),
        F(GetUniformLocation),
        F(Uniform1i),
        F(Uniform2i),
        F(Uniform1ui),
        F(Uniform4iv),
        F(Uniform4uiv),
        F(DrawArrays),
        F(Finish),
        F(MapBufferRange),
        F(UnmapBuffer),
        F(GetIntegerv),
        F(GenerateMipmap),
        F(GenQueries),
        F(BeginQuery),
        F(EndQuery),
        F(GetQueryObjectuiv),
        F(GetQueryObjectui64v),
#undef F
};

/* ------------------------------------------------------------------------------------------------ resources */

#define MAX_TEX      4096 /* texture handles (targets, snapshots, the fixed textures, texture pack replacements) */
#define MAX_BUF      16
#define MAX_FBO      48
#define MAX_PROG     32
#define MAX_POOL     8
#define SCRATCH_UNIT 31          /* creation and uploads: never one of the slots */
#define PBO_RING     (32u << 20) /* (TTT_GL_PBO=0: straight from the CPU) */

typedef struct {
    GLuint name;
    uint8_t fmt, used;
    int w, h;
} GlTex;

typedef struct {
    GLuint name, tex; /* tex: the buffer texture of a GPU_BUF_TEXEL buffer */
    GLenum target;
    size_t bytes;
} GlBuf;

typedef struct {
    GLuint prog;
    const GpuProgram *desc;
    GLint *loc;    /* per parameter member: its uniform's location (-1: not used by the program) */
    uint8_t *last; /* the values GL holds (all zero at first, as GL's own defaults) */
} GlProg;

static const struct {
    GLenum ifmt, fmt, type;
    int bpp;
} kFmt[GPU_FORMATS] = {
        {GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, 4},
        {GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT, 2},
        {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8},
        {GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, 4},
        {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4},
};

static GlTex sTex[MAX_TEX];
static GlBuf sBuf[MAX_BUF];
static GlProg sProg[MAX_PROG];
static int sCurProg = -1;
static struct {
    GpuTex c, z;
    GLuint fbo;
    GLuint pad; /* depth only: the colour texture drawn along (fbo_make) */
} sFbo[MAX_FBO];
static GLuint sDrawFbo = (GLuint)-1, sReadFbo = (GLuint)-1; /* what GL has bound (-1: not known) */
static GLuint sVao[GPU_LAYOUTS], sBoundVao = (GLuint)-1;    /* per vertex layout ([0]: none, an empty one) */
static void (*sWindowSize)(int *w, int *h);                 /* the window's height turns its rectangles over */
static GpuTex sSlot[32]; /* the texture bound to each slot (texel buffers: 0x80000000 | buffer; 0: a stand-in) */
/* Stand-ins: a 1 x 1 float (RGBA8) and integer (RGBA8UI) texture, bound to every slot that has no texture of its
   own. A sampler a program declares must never read texture 0: GL calls that incomplete (NVIDIA's debug output warns
   on every draw, Mesa returns zeros). The emulation never uses what a stand-in gives; the Vulkan device does the same
   with its own. */
static GLuint sStandIn[2];
static uint8_t sSlotKind[32]; /* 0 float sampler, 1 integer sampler, 2 texel buffer */

static void unit(int u);
static void stand_in(int slot) {
    if (sSlotKind[slot] != 2 && sStandIn[0] != 0) {
        unit(slot);
        gl.BindTexture(GL_TEXTURE_2D, sStandIn[sSlotKind[slot] == 1]);
    }
}
static int sActiveUnit = -1;
static GpuState sCur; /* the fixed-function state GL holds */
static int sScissorOn;
static GLuint sPbo;
static size_t sPboAt;
static int sPboOn;
static uint32_t sUploads[2]; /* texture uploads: from the CPU's memory, through the ring */
static GLuint *sPool[MAX_POOL];
static int sPoolN[MAX_POOL], sNpool;
static GLuint sSamplesQuery;
static struct {
    GpuBuf b;
    size_t at, bytes;
    void *cpu;
} sMapFallback;
static char sDescribe[256], sGpuInfo[192];
static int sMaxTexture, sMaxTexelBuffer;
static int sCopyImage; /* gl_copy by glCopyImageSubData (TTT_GL_COPYIMAGE=0: by a framebuffer blit, as before) */

static void unit(int u) {
    if (u != sActiveUnit) {
        gl.ActiveTexture(GL_TEXTURE0 + (GLenum)u);
        sActiveUnit = u;
    }
}

/* ------------------------------------------------------------------------------------------------ programs */

static GLuint shader(GLenum type, const char *src, char *why, int whylen) {
    GLuint s = gl.CreateShader(type);
    GLint ok = 0;
    gl.ShaderSource(s, 1, &src, NULL);
    gl.CompileShader(s);
    gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        log[0] = 0;
        gl.GetShaderInfoLog(s, sizeof log, NULL, log);
        snprintf(why, (size_t)whylen, "shader: %s", log);
        return 0;
    }
    return s;
}

static int build(GlProg *p, const GpuProgram *d, const GpuInit *in, char *why, int whylen) {
    GLuint v = shader(GL_VERTEX_SHADER, d->glVs, why, whylen), f;
    GLint ok = 0;
    int i;
    if (v == 0 || (f = shader(GL_FRAGMENT_SHADER, d->glFs, why, whylen)) == 0) {
        return 0;
    }
    p->prog = gl.CreateProgram();
    gl.AttachShader(p->prog, v);
    gl.AttachShader(p->prog, f);
    gl.LinkProgram(p->prog);
    gl.GetProgramiv(p->prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        log[0] = 0;
        gl.GetProgramInfoLog(p->prog, sizeof log, NULL, log);
        snprintf(why, (size_t)whylen, "link %s: %s", d->name, log);
        return 0;
    }
    p->desc = d;
    p->loc = malloc(sizeof *p->loc * (size_t)(d->nparams > 0 ? d->nparams : 1));
    p->last = calloc(1, d->paramBytes > 0 ? d->paramBytes : 1);
    if (p->loc == NULL || p->last == NULL) {
        snprintf(why, (size_t)whylen, "out of memory");
        return 0;
    }
    for (i = 0; i < d->nparams; i++) {
        p->loc[i] = gl.GetUniformLocation(p->prog, d->params[i].name);
    }
    gl.UseProgram(p->prog); /* the samplers' units: their slots */
    for (i = 0; i < in->nslots; i++) {
        GLint l = gl.GetUniformLocation(p->prog, in->slotNames[i]);
        if (l >= 0) {
            gl.Uniform1i(l, i);
        }
    }
    return 1;
}

static void gl_program(int id) {
    if (id != sCurProg) {
        gl.UseProgram(sProg[id].prog);
        sCurProg = id;
    }
}

/* The members of the current program's block that differ from what GL holds, as uniforms. */
static void gl_params(const void *data, uint32_t bytes) {
    GlProg *p = &sProg[sCurProg];
    const GpuProgram *d = p->desc;
    int i;
    (void)bytes;
    for (i = 0; i < d->nparams; i++) {
        const GpuParam *m = &d->params[i];
        const uint8_t *v = (const uint8_t *)data + m->offset;
        uint32_t n = m->type == GPU_P_IVEC4 || m->type == GPU_P_UVEC4 ? 16u * m->count
                     : m->type == GPU_P_IVEC2                         ? 8u
                                                                      : 4u;
        GLint l = p->loc[i];
        if (memcmp(p->last + m->offset, v, n) == 0) {
            continue;
        }
        memcpy(p->last + m->offset, v, n);
        if (l < 0) {
            continue;
        }
        switch (m->type) {
        case GPU_P_INT: gl.Uniform1i(l, *(const int32_t *)v); break;
        case GPU_P_UINT: gl.Uniform1ui(l, *(const uint32_t *)v); break;
        case GPU_P_IVEC2: gl.Uniform2i(l, ((const int32_t *)v)[0], ((const int32_t *)v)[1]); break;
        case GPU_P_IVEC4: gl.Uniform4iv(l, m->count, (const GLint *)v); break;
        default: gl.Uniform4uiv(l, m->count, (const GLuint *)v); break;
        }
    }
}

/* ------------------------------------------------------------------------------------------------ textures */

static GpuTex gl_tex_create(GpuFormat f, int w, int h, const void *data) {
    GpuTex t;
    for (t = 1; t < MAX_TEX && sTex[t].used; t++) {
    }
    if (t == MAX_TEX) {
        fprintf(stderr, "ttt: gl: out of texture handles\n");
        return 0;
    }
    gl.GenTextures(1, &sTex[t].name);
    unit(SCRATCH_UNIT);
    gl.BindTexture(GL_TEXTURE_2D, sTex[t].name);
    gl.TexImage2D(GL_TEXTURE_2D, 0, (GLint)kFmt[f].ifmt, w, h, 0, kFmt[f].fmt,
                  f == GPU_RGBA16F ? GL_FLOAT : kFmt[f].type, data);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    sTex[t].used = 1;
    sTex[t].fmt = (uint8_t)f;
    sTex[t].w = w;
    sTex[t].h = h;
    return t;
}

static void fbo_free(int i) {
    if (sDrawFbo == sFbo[i].fbo) {
        sDrawFbo = (GLuint)-1;
    }
    if (sReadFbo == sFbo[i].fbo) {
        sReadFbo = (GLuint)-1;
    }
    gl.DeleteFramebuffers(1, &sFbo[i].fbo);
    sFbo[i].fbo = 0;
    if (sFbo[i].pad != 0) {
        gl.DeleteTextures(1, &sFbo[i].pad);
        sFbo[i].pad = 0;
    }
}

static void gl_tex_destroy(GpuTex t) {
    int i;
    if (t == 0 || !sTex[t].used) {
        return;
    }
    for (i = 0; i < MAX_FBO; i++) {
        if (sFbo[i].fbo != 0 && (sFbo[i].c == t || sFbo[i].z == t)) {
            fbo_free(i);
        }
    }
    gl.DeleteTextures(1, &sTex[t].name);
    memset(&sTex[t], 0, sizeof sTex[t]);
    for (i = 0; i < 32; i++) {
        if (sSlot[i] == t) { /* (GL unbound the deleted texture: the slot's stand-in instead) */
            stand_in(i);
            sSlot[i] = 0;
        }
    }
}

static void gl_tex_sampling(GpuTex t, int filter, int wrap) {
    unit(SCRATCH_UNIT);
    gl.BindTexture(GL_TEXTURE_2D, sTex[t].name);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap == GPU_REPEAT ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap == GPU_REPEAT ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                     filter == GPU_LINEAR_MIPMAP ? GL_LINEAR_MIPMAP_LINEAR
                     : filter == GPU_LINEAR      ? GL_LINEAR
                                                 : GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter == GPU_NEAREST ? GL_NEAREST : GL_LINEAR);
}

static void *ring_map(GLenum target, int fresh, GLintptr at, GLsizeiptr bytes) {
    return gl.MapBufferRange(target, at, bytes,
                             GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT |
                                     (fresh ? GL_MAP_INVALIDATE_BUFFER_BIT : GL_MAP_INVALIDATE_RANGE_BIT));
}

static void gl_tex_upload(GpuTex t, int x, int y, int w, int h, const void *data) {
    const GlTex *g = &sTex[t];
    GLsizeiptr bytes = (GLsizeiptr)w * h * kFmt[g->fmt].bpp;
    unit(SCRATCH_UNIT);
    gl.BindTexture(GL_TEXTURE_2D, g->name);
    if (!sPboOn || bytes > (GLsizeiptr)PBO_RING) {
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, kFmt[g->fmt].fmt, kFmt[g->fmt].type, data);
        sUploads[0]++;
        return;
    }
    sUploads[1]++;
    if (sPboAt + (size_t)bytes > PBO_RING) {
        sPboAt = 0; /* wrapped: new storage (the driver keeps the old one until the GPU has copied from it) */
    }
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, sPbo);
    {
        void *p = ring_map(GL_PIXEL_UNPACK_BUFFER, sPboAt == 0, (GLintptr)sPboAt, bytes);
        if (p == NULL) {
            gl.BufferSubData(GL_PIXEL_UNPACK_BUFFER, (GLintptr)sPboAt, bytes, data);
        } else {
            memcpy(p, data, (size_t)bytes);
            gl.UnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
        }
    }
    gl.TexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, kFmt[g->fmt].fmt, kFmt[g->fmt].type,
                     (const void *)(uintptr_t)sPboAt);
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    sPboAt += ((size_t)bytes + 255) & ~(size_t)255;
}

static void gl_tex_mipmaps(GpuTex t) {
    unit(SCRATCH_UNIT);
    gl.BindTexture(GL_TEXTURE_2D, sTex[t].name);
    gl.GenerateMipmap(GL_TEXTURE_2D);
}

/* ------------------------------------------------------------------------------------------------ buffers */

static GpuBuf gl_buf_create(size_t bytes, int usage) {
    GpuBuf b;
    GlBuf *g;
    for (b = 1; b < MAX_BUF && sBuf[b].name != 0; b++) {
    }
    if (b == MAX_BUF) {
        return 0;
    }
    g = &sBuf[b];
    g->target = usage & GPU_BUF_TEXEL ? GL_TEXTURE_BUFFER : GL_ARRAY_BUFFER;
    g->bytes = bytes;
    gl.GenBuffers(1, &g->name);
    gl.BindBuffer(g->target, g->name);
    gl.BufferData(g->target, (GLsizeiptr)bytes, NULL, GL_STREAM_DRAW);
    if (usage & GPU_BUF_TEXEL) {
        gl.GenTextures(1, &g->tex);
        unit(SCRATCH_UNIT);
        gl.BindTexture(GL_TEXTURE_BUFFER, g->tex);
        gl.TexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, g->name);
    }
    return b;
}

static void *gl_buf_map(GpuBuf b, size_t at, size_t bytes, int fresh) {
    GlBuf *g = &sBuf[b];
    void *p;
    gl.BindBuffer(g->target, g->name);
    p = ring_map(g->target, fresh, (GLintptr)at, (GLsizeiptr)bytes);
    if (p != NULL) {
        return p;
    }
    /* not expected: the plain upload of what the caller writes here, at unmap */
    free(sMapFallback.cpu);
    sMapFallback.cpu = malloc(bytes);
    sMapFallback.b = b;
    sMapFallback.at = at;
    sMapFallback.bytes = bytes;
    return sMapFallback.cpu;
}

static void gl_buf_unmap(GpuBuf b) {
    GlBuf *g = &sBuf[b];
    if (sMapFallback.cpu != NULL && sMapFallback.b == b) {
        gl.BufferSubData(g->target, (GLintptr)sMapFallback.at, (GLsizeiptr)sMapFallback.bytes, sMapFallback.cpu);
        free(sMapFallback.cpu);
        sMapFallback.cpu = NULL;
        return;
    }
    gl.UnmapBuffer(g->target);
}

static void gl_bind_tex(int slot, GpuTex t) {
    if (sSlot[slot] == t) {
        return;
    }
    if (t == 0) {
        stand_in(slot);
    } else {
        unit(slot);
        gl.BindTexture(GL_TEXTURE_2D, sTex[t].name);
    }
    sSlot[slot] = t;
}

static void gl_bind_texel_buf(int slot, GpuBuf b) {
    GpuTex mark = 0x80000000u | b;
    if (sSlot[slot] == mark) {
        return;
    }
    unit(slot);
    gl.BindTexture(GL_TEXTURE_BUFFER, sBuf[b].tex);
    sSlot[slot] = mark;
}

static void gl_bind_vertices(GpuBuf b, int layout) {
    if (layout <= GPU_LAYOUT_NONE || layout >= GPU_LAYOUTS || sVao[layout] != 0) {
        return;
    }
    gl.GenVertexArrays(1, &sVao[layout]);
    gl.BindVertexArray(sVao[layout]);
    sBoundVao = sVao[layout];
    gl.BindBuffer(GL_ARRAY_BUFFER, sBuf[b].name);
    if (layout == GPU_LAYOUT_GS) {
        int k;
        for (k = 0; k < 6; k++) {
            gl.EnableVertexAttribArray((GLuint)k);
        }
        gl.VertexAttribIPointer(0, 2, GL_INT, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, x));
        gl.VertexAttribIPointer(1, 1, GL_UNSIGNED_INT, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, z));
        gl.VertexAttribIPointer(2, 1, GL_UNSIGNED_INT, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, rgba));
        gl.VertexAttribIPointer(3, 3, GL_UNSIGNED_INT, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, s));
        gl.VertexAttribIPointer(4, 1, GL_UNSIGNED_INT, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, fog));
        gl.VertexAttribIPointer(5, 1, GL_UNSIGNED_INT, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, state));
    } else { /* GPU_LAYOUT_UI: float position and texture coordinate, normalised colour */
        int k;
        for (k = 0; k < 3; k++) {
            gl.EnableVertexAttribArray((GLuint)k);
        }
        gl.VertexAttribPointer(0, 2, GL_FLOAT, 0, sizeof(GpuUiVtx), (const void *)offsetof(GpuUiVtx, x));
        gl.VertexAttribPointer(1, 2, GL_FLOAT, 0, sizeof(GpuUiVtx), (const void *)offsetof(GpuUiVtx, u));
        gl.VertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, 1, sizeof(GpuUiVtx), (const void *)offsetof(GpuUiVtx, rgba));
    }
}

/* ------------------------------------------------------------------------------------------------ targets */

/* A depth texture never goes alone: *pad gets a colour texture of its size, drawn along and never read. On Intel's
   Windows driver (UHD 620, 31.0.101.2145) a depth target load into a depth-only framebuffer (one 640 x 448 rectangle
   that writes gl_FragDepth) sometimes took 3 to 96 seconds of GPU time: the picture froze, the sound went on. With a
   colour attachment the same load takes as long as any other. */
static GLuint fbo_make(GpuTex c, GpuTex z, GLuint *pad) {
    GLuint f;
    *pad = 0;
    if (c == 0 && z != 0) {
        gl.GenTextures(1, pad);
        unit(SCRATCH_UNIT);
        gl.BindTexture(GL_TEXTURE_2D, *pad);
        gl.TexImage2D(GL_TEXTURE_2D, 0, (GLint)kFmt[GPU_RGBA8].ifmt, sTex[z].w, sTex[z].h, 0, kFmt[GPU_RGBA8].fmt,
                      kFmt[GPU_RGBA8].type, NULL);
    }
    gl.GenFramebuffers(1, &f);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, f);
    sDrawFbo = f;
    if (c != 0 || *pad != 0) {
        gl.FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c != 0 ? sTex[c].name : *pad,
                                0);
        gl.DrawBuffer(GL_COLOR_ATTACHMENT0);
    } else {
        gl.DrawBuffer(GL_NONE);
    }
    if (z != 0) {
        gl.FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sTex[z].name, 0);
    }
    if (gl.CheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "ttt: gl: incomplete framebuffer\n");
    }
    return f;
}

/* The framebuffer of colour texture c and depth texture z. */
static GLuint fbo_of(GpuTex c, GpuTex z) {
    int i, free_ = MAX_FBO;
    for (i = 0; i < MAX_FBO; i++) {
        if (sFbo[i].fbo != 0 && sFbo[i].c == c && sFbo[i].z == z) {
            return sFbo[i].fbo;
        }
        if (sFbo[i].fbo == 0 && free_ == MAX_FBO) {
            free_ = i;
        }
    }
    if (free_ == MAX_FBO) { /* full: start again */
        for (i = 0; i < MAX_FBO; i++) {
            fbo_free(i);
        }
        sDrawFbo = sReadFbo = (GLuint)-1;
        free_ = 0;
    }
    sFbo[free_].c = c;
    sFbo[free_].z = z;
    sFbo[free_].fbo = fbo_make(c, z, &sFbo[free_].pad);
    return sFbo[free_].fbo;
}

static void bind_draw(GLuint f) {
    if (f != sDrawFbo) {
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, f);
        sDrawFbo = f;
    }
}

static void bind_read(GLuint f) {
    if (f != sReadFbo) {
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, f);
        gl.ReadBuffer(f != 0 ? GL_COLOR_ATTACHMENT0 : GL_BACK);
        sReadFbo = f;
    }
}

static void gl_target(GpuTex c, GpuTex z) {
    bind_draw(c == 0 && z == 0 ? 0 : fbo_of(c, z));
}

/* A rectangle of the window counted from its top (gpu.h), as GL counts it: from the bottom. */
static int window_y(int y, int h) {
    int ww = 0, wh = 0;
    if (sDrawFbo != 0 || sWindowSize == NULL) {
        return y;
    }
    sWindowSize(&ww, &wh);
    return wh - y - h;
}

static void gl_viewport(int x, int y, int w, int h) {
    gl.Viewport(x, window_y(y, h), w, h);
}

static void gl_scissor(int on, int x, int y, int w, int h) {
    if (on != sScissorOn) {
        if (on) {
            gl.Enable(GL_SCISSOR_TEST);
        } else {
            gl.Disable(GL_SCISSOR_TEST);
        }
        sScissorOn = on;
    }
    if (on) {
        gl.Scissor(x, window_y(y, h), w, h);
    }
}

/* ------------------------------------------------------------------------------------------------ state, draws */

static GLenum factor(int f) {
    static const GLenum k[5] = {GL_ZERO, GL_ONE, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC1_ALPHA};
    return k[f];
}

static void gl_state(const GpuState *s) {
    static const GLenum kEq[3] = {GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT};
    static const GLenum kZ[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
    if (s->blend != sCur.blend) {
        if (s->blend) {
            gl.Enable(GL_BLEND);
        } else {
            gl.Disable(GL_BLEND);
        }
        sCur.blend = s->blend;
    }
    if (s->blend && s->eq != sCur.eq) {
        gl.BlendEquationSeparate(kEq[s->eq], GL_FUNC_ADD);
        sCur.eq = s->eq;
    }
    if (s->blend && (s->src != sCur.src || s->dst != sCur.dst || s->srcA != sCur.srcA || s->dstA != sCur.dstA)) {
        gl.BlendFuncSeparate(factor(s->src), factor(s->dst), factor(s->srcA), factor(s->dstA));
        sCur.src = s->src;
        sCur.dst = s->dst;
        sCur.srcA = s->srcA;
        sCur.dstA = s->dstA;
    } else if (!s->blend && (sCur.src == GPU_F_SRC1_ALPHA || sCur.dst == GPU_F_SRC1_ALPHA ||
                             sCur.srcA == GPU_F_SRC1_ALPHA || sCur.dstA == GPU_F_SRC1_ALPHA)) {
        /* Blending off, but factors left on the shader's second output: Intel's Windows driver (UHD 620) still takes
           that as dual-source blending and recompiles the one-output fragment shaders drawn meanwhile (its debug
           output says so), a stall each time. Plain factors while blending is off. */
        gl.BlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
        sCur.src = sCur.srcA = GPU_F_ONE;
        sCur.dst = sCur.dstA = GPU_F_ZERO;
    }
    if (s->cmask != sCur.cmask) {
        gl.ColorMask(s->cmask & 1, (s->cmask >> 1) & 1, (s->cmask >> 2) & 1, (s->cmask >> 3) & 1);
        sCur.cmask = s->cmask;
    }
    if (s->ztest != sCur.ztest) {
        if (s->ztest) {
            gl.Enable(GL_DEPTH_TEST);
        } else {
            gl.Disable(GL_DEPTH_TEST);
        }
        sCur.ztest = s->ztest;
    }
    if (s->ztest && s->zfunc != sCur.zfunc) {
        gl.DepthFunc(kZ[s->zfunc]);
        sCur.zfunc = s->zfunc;
    }
    if (s->ztest && s->zwrite != sCur.zwrite) {
        gl.DepthMask(s->zwrite != 0);
        sCur.zwrite = s->zwrite;
    }
    if (s->logic != sCur.logic) {
        if (s->logic == GPU_LOGIC_OFF) {
            gl.Disable(GL_COLOR_LOGIC_OP);
        } else {
            if (sCur.logic == GPU_LOGIC_OFF) {
                gl.Enable(GL_COLOR_LOGIC_OP);
            }
            gl.LogicOp(s->logic == GPU_LOGIC_AND ? GL_AND : GL_OR);
        }
        sCur.logic = s->logic;
    }
}

static void gl_draw(int topology, uint32_t first, uint32_t count) {
    static const GLenum kMode[4] = {GL_POINTS, GL_LINES, GL_TRIANGLES, GL_TRIANGLE_STRIP};
    GLuint vao = sVao[sProg[sCurProg].desc->vertex];
    if (vao != sBoundVao) {
        gl.BindVertexArray(vao);
        sBoundVao = vao;
    }
    gl.DrawArrays(kMode[topology], (GLint)first, (GLsizei)count);
}

static void gl_clear(const uint32_t rgbaBits[4]) {
    gl.ClearBufferfv(GL_COLOR, 0, rgbaBits);
}

static void gl_copy(GpuTex src, GpuTex dst, int x0, int y0, int x1, int y1) {
    if (sCopyImage && sTex[src].fmt == sTex[dst].fmt) {
        /* the same texels without binding the two framebuffers (and back to the target for the next draw): the GS
           emulation copies a target into its snapshot before each primitive that samples what the one before drew,
           about 150 times a picture during Yoshimitsu's sword trail (issue 24) */
        gl.CopyImageSubData(sTex[src].name, GL_TEXTURE_2D, 0, x0, y0, 0, sTex[dst].name, GL_TEXTURE_2D, 0, x0, y0, 0,
                            x1 - x0, y1 - y0, 1);
        return;
    }
    bind_read(fbo_of(src, 0));
    bind_draw(fbo_of(dst, 0));
    gl.BlitFramebuffer(x0, y0, x1, y1, x0, y0, x1, y1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

static void gl_read(GpuTex t, int x, int y, int w, int h, void *out) {
    const GlTex *g = &sTex[t];
    bind_read(fbo_of(t, 0));
    gl.ReadPixels(x, y, w, h, kFmt[g->fmt].fmt, kFmt[g->fmt].type, out);
}

static void gl_finish(void) {
    gl.Finish();
}

/* ------------------------------------------------------------------------------------------------ timers */

static int gl_query_pool(int n) {
    if (sNpool >= MAX_POOL || (sPool[sNpool] = malloc(sizeof(GLuint) * (size_t)n)) == NULL) {
        return 0;
    }
    gl.GenQueries(n, sPool[sNpool]);
    sPoolN[sNpool] = n;
    return ++sNpool;
}

static void gl_query_begin(int pool, int q) {
    gl.BeginQuery(GL_TIME_ELAPSED, sPool[pool - 1][q]);
}
static void gl_query_end(int pool, int q) {
    (void)pool;
    (void)q;
    gl.EndQuery(GL_TIME_ELAPSED);
}
static void gl_query_stamp(int pool, int q) {
    if (gl.QueryCounter != NULL) {
        gl.QueryCounter(sPool[pool - 1][q], GL_TIMESTAMP);
    }
}

static int gl_query_result(int pool, int q, uint64_t *ns) {
    GLuint avail = 0;
    gl.GetQueryObjectuiv(sPool[pool - 1][q], GL_QUERY_RESULT_AVAILABLE, &avail);
    if (!avail) {
        return 0;
    }
    gl.GetQueryObjectui64v(sPool[pool - 1][q], GL_QUERY_RESULT, ns);
    return 1;
}

static void gl_samples_begin(void) {
    if (sSamplesQuery == 0) {
        gl.GenQueries(1, &sSamplesQuery);
    }
    gl.BeginQuery(GL_SAMPLES_PASSED, sSamplesQuery);
}

static uint32_t gl_samples_end(void) {
    GLuint n = 0;
    gl.EndQuery(GL_SAMPLES_PASSED);
    gl.GetQueryObjectuiv(sSamplesQuery, GL_QUERY_RESULT, &n);
    return n;
}

/* ------------------------------------------------------------------------------------------------ the window */

static void gl_present(GpuTex src, int sw, int sh, int ww, int wh, const int dst[4], int linear) {
    static const uint32_t zero[4] = {0, 0, 0, 0};
    int yb = wh - dst[1] - dst[3]; /* GL's window rows count from the bottom */
    bind_draw(0);
    gl.DrawBuffer(GL_BACK);
    gl.Viewport(0, 0, ww, wh);
    if (sScissorOn) {
        gl.Disable(GL_SCISSOR_TEST);
        sScissorOn = 0;
    }
    gl.ClearBufferfv(GL_COLOR, 0, zero);
    bind_read(fbo_of(src, 0));
    /* line 0 of the picture at the top */
    gl.BlitFramebuffer(0, 0, sw, sh, dst[0], yb + dst[3], dst[0] + dst[2], yb, GL_COLOR_BUFFER_BIT,
                       linear ? GL_LINEAR : GL_NEAREST);
}

/* ------------------------------------------------------------------------------------------------ start */

static void gl_swap(void) {} /* (plat_window.c swaps through SDL) */

static int gl_read_window(uint8_t *rgba, int w, int h) {
    int y;
    uint8_t *row = malloc((size_t)w * 4);
    if (row == NULL) {
        return 0;
    }
    bind_read(0);
    gl.ReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    for (y = 0; y < h / 2; y++) { /* GL's rows count from the bottom */
        memcpy(row, rgba + (size_t)y * w * 4, (size_t)w * 4);
        memcpy(rgba + (size_t)y * w * 4, rgba + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4);
        memcpy(rgba + (size_t)(h - 1 - y) * w * 4, row, (size_t)w * 4);
    }
    free(row);
    return 1;
}

static const char *gl_describe(void) {
    return sDescribe;
}
static const char *gl_gpu_info(void) {
    return sGpuInfo;
}

static int gl_limit(int what) {
    switch (what) {
    case GPU_MAX_TEXTURE_SIZE: return sMaxTexture;
    case GPU_MAX_TEXEL_BUFFER: return sMaxTexelBuffer;
    case GPU_HAS_TIMER: return gl.QueryCounter != NULL;
    case GPU_HAS_SAMPLES_QUERY: return 1;
    case GPU_WINDOW_Y_UP: return 1;
    default: return 0;
    }
}

static void gl_stats(uint32_t uploads[3]) {
    uploads[0] = sUploads[0];
    uploads[1] = sUploads[1];
    uploads[2] = (uint32_t)sPboOn;
}

/* The device's memory on the CPU (its GL objects die with the context, which the caller destroys on a failure). */
static void release_cpu(void) {
    int i;
    for (i = 0; i < MAX_PROG; i++) {
        free(sProg[i].loc);
        free(sProg[i].last);
        sProg[i].loc = NULL;
        sProg[i].last = NULL;
    }
    for (i = 0; i < MAX_POOL; i++) {
        free(sPool[i]);
        sPool[i] = NULL;
    }
    free(sMapFallback.cpu);
    sMapFallback.cpu = NULL;
}

static void reset(void) {
    release_cpu();
    memset(sTex, 0, sizeof sTex);
    memset(sBuf, 0, sizeof sBuf);
    memset(sProg, 0, sizeof sProg);
    memset(sFbo, 0, sizeof sFbo);
    memset(sSlot, 0, sizeof sSlot);
    memset(sStandIn, 0, sizeof sStandIn); /* (the context's: gone with it) */
    memset(sSlotKind, 0, sizeof sSlotKind);
    memset(sPool, 0, sizeof sPool);
    sNpool = 0;
    sCurProg = sActiveUnit = -1;
    sDrawFbo = sReadFbo = sBoundVao = (GLuint)-1;
    memset(sVao, 0, sizeof sVao);
    sPbo = sSamplesQuery = 0;
    sScissorOn = 0;
    sPboAt = 0;
    sUploads[0] = sUploads[1] = 0;
}

static int gl_init(const GpuInit *in, char *why, int whylen) {
    static const GpuState plain = GPU_STATE_PLAIN;
    const unsigned char *ver, *ren;
    size_t i;
    int k;
    void *qc;

    reset(); /* (a context that failed is destroyed with all its objects: nothing of it is deleted here) */
    for (i = 0; i < sizeof kGlFuncs / sizeof kGlFuncs[0]; i++) {
        void *f = in->glGetProc(kGlFuncs[i].name);
        if (f == NULL) {
            snprintf(why, (size_t)whylen, "no %s", kGlFuncs[i].name);
            goto fail;
        }
        memcpy((char *)&gl + kGlFuncs[i].offset, &f, sizeof f);
    }
    qc = in->glGetProc("glQueryCounter");
    memcpy(&gl.QueryCounter, &qc, sizeof qc);
    ver = gl.GetString(GL_VERSION);
    { /* glCopyImageSubData: a GL 4.3 context or ARB_copy_image (a procedure address alone proves nothing on GLX) */
        const char *e = getenv("TTT_GL_COPYIMAGE");
        void *f = in->glGetProc("glCopyImageSubData"), *gs = in->glGetProc("glGetStringi");
        int major = ver != NULL ? atoi((const char *)ver) : 0, minor = 0, has = 0;
        const char *dot = ver != NULL ? strchr((const char *)ver, '.') : NULL;
        minor = dot != NULL ? atoi(dot + 1) : 0;
        memcpy(&gl.CopyImageSubData, &f, sizeof f);
        memcpy(&gl.GetStringi, &gs, sizeof gs);
        has = major > 4 || (major == 4 && minor >= 3);
        if (!has && gl.GetStringi != NULL) {
            GLint n = 0, j;
            gl.GetIntegerv(GL_NUM_EXTENSIONS, &n);
            for (j = 0; j < n && !has; j++) {
                const unsigned char *x = gl.GetStringi(GL_EXTENSIONS, (GLuint)j);
                has = x != NULL && strcmp((const char *)x, "GL_ARB_copy_image") == 0;
            }
        }
        sCopyImage = has && gl.CopyImageSubData != NULL && (e == NULL || strcmp(e, "0") != 0);
    }
    ren = gl.GetString(GL_RENDERER);
    for (k = 0; k < in->nprograms && k < MAX_PROG; k++) {
        if (!build(&sProg[k], &in->programs[k], in, why, whylen)) {
            goto fail;
        }
    }
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.GetIntegerv(GL_MAX_TEXTURE_SIZE, &sMaxTexture);
    gl.GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &sMaxTexelBuffer);
    {
        const char *e = getenv("TTT_GL_PBO");
        sPboOn = e == NULL || strcmp(e, "0") != 0;
        if (sPboOn) {
            gl.GenBuffers(1, &sPbo);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, sPbo);
            gl.BufferData(GL_PIXEL_UNPACK_BUFFER, PBO_RING, NULL, GL_STREAM_DRAW);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
    }
    { /* the stand-ins, bound to every sampler slot */
        static const uint8_t px[4] = {0, 0, 0, 0};
        int k;
        gl.GenTextures(2, sStandIn);
        for (k = 0; k < 2; k++) {
            GpuFormat f = k ? GPU_RGBA8UI : GPU_RGBA8;
            unit(SCRATCH_UNIT);
            gl.BindTexture(GL_TEXTURE_2D, sStandIn[k]);
            gl.TexImage2D(GL_TEXTURE_2D, 0, (GLint)kFmt[f].ifmt, 1, 1, 0, kFmt[f].fmt, kFmt[f].type, px);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        for (k = 0; k < in->nslots && k < 32; k++) {
            sSlotKind[k] = in->slotKinds != NULL ? in->slotKinds[k] : 0;
            stand_in(k);
            sSlot[k] = 0;
        }
    }
    gl.GenVertexArrays(1, &sVao[GPU_LAYOUT_NONE]);
    gl.BindVertexArray(sVao[GPU_LAYOUT_NONE]);
    sBoundVao = sVao[GPU_LAYOUT_NONE];
    sWindowSize = in->windowSize;
    gl.Disable(GL_CULL_FACE);
    gl.Disable(GL_DITHER);
    gl.Disable(GL_SCISSOR_TEST);
    gl.Disable(GL_BLEND);
    gl.Disable(GL_DEPTH_TEST);
    gl.DepthMask(0);
    gl.DepthFunc(GL_ALWAYS); /* (GL starts with LESS: sCur must say what GL holds) */
    gl.ColorMask(1, 1, 1, 1);
    sCur = plain;
    if (gl.GetError() != 0) {
        snprintf(why, (size_t)whylen, "GL error while setting up");
        goto fail;
    }
    snprintf(sDescribe, sizeof sDescribe, "%s, %s", ver != NULL ? (const char *)ver : "?",
             ren != NULL ? (const char *)ren : "?");
    snprintf(sGpuInfo, sizeof sGpuInfo, "%s (OpenGL %s)", ren != NULL ? (const char *)ren : "?",
             ver != NULL ? (const char *)ver : "?");
    return 1;

fail:
    release_cpu();
    return 0;
}

static void gl_shutdown(void) {
    reset();
}

const GpuOps gGpuGl = {
        .name = "gl",
        .init = gl_init,
        .shutdown = gl_shutdown,
        .describe = gl_describe,
        .gpuInfo = gl_gpu_info,
        .limit = gl_limit,
        .stats = gl_stats,
        .texCreate = gl_tex_create,
        .texDestroy = gl_tex_destroy,
        .texSampling = gl_tex_sampling,
        .texUpload = gl_tex_upload,
        .texMipmaps = gl_tex_mipmaps,
        .bufCreate = gl_buf_create,
        .bufMap = gl_buf_map,
        .bufUnmap = gl_buf_unmap,
        .bindTex = gl_bind_tex,
        .bindTexelBuf = gl_bind_texel_buf,
        .bindVertices = gl_bind_vertices,
        .target = gl_target,
        .viewport = gl_viewport,
        .scissor = gl_scissor,
        .program = gl_program,
        .params = gl_params,
        .state = gl_state,
        .draw = gl_draw,
        .clear = gl_clear,
        .copy = gl_copy,
        .read = gl_read,
        .finish = gl_finish,
        .queryPool = gl_query_pool,
        .queryBegin = gl_query_begin,
        .queryEnd = gl_query_end,
        .queryStamp = gl_query_stamp,
        .queryResult = gl_query_result,
        .samplesBegin = gl_samples_begin,
        .samplesEnd = gl_samples_end,
        .present = gl_present,
        .swap = gl_swap,
        .readWindow = gl_read_window,
};
