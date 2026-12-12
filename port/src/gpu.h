/*
 * The GPU device layer: what the GS emulation on the GPU (gs_hw.c) asks of a graphics API, and nothing of the GS.
 * Each API is one device (gpu_gl.c: OpenGL 3.3, gpu_vk.c: Vulkan 1.1), a table of functions chosen when the window
 * opens (video.renderer). The emulation drives a device the way it drove GL: it binds textures to fixed slots, picks
 * a target, a program and its parameters, sets the fixed-function state and draws; a device turns that into its API
 * and keeps what does not change (the GL device sets only the state that differs, the Vulkan device looks up a
 * pipeline per program and state). docs/port/gpu.md describes the contract.
 *
 * Integer only, like the GS path: values an API takes as floats (clear colours) travel as their bit patterns.
 * Every function runs on the window thread, which owns the API's context.
 */
#ifndef PORT_GPU_H
#define PORT_GPU_H
#include <stddef.h>
#include <stdint.h>

/* Resources are small integers, 0 = none. */
typedef uint32_t GpuTex;
typedef uint32_t GpuBuf;

/* Texture formats. The integer formats are read with texelFetch (no filtering); RGBA16F and RGBA8 may be filtered. */
typedef enum GpuFormat {
    GPU_RGBA8UI,  /* GS memory's mirror, the texture cache, staging: one GS word per texel */
    GPU_R16UI,    /* the page tables, CLUT buffers */
    GPU_RGBA16F,  /* colour targets and their snapshots (kd above 1 must not clamp) */
    GPU_DEPTH32F, /* depth targets */
    GPU_RGBA8,    /* the display picture, texture pack replacements (normalised) */
    GPU_FORMATS
} GpuFormat;

/* What a buffer is for (a device may need to know when creating it). */
enum { GPU_BUF_VERTEX = 1, GPU_BUF_TEXEL = 2 }; /* GPU_BUF_TEXEL: read as RGBA32UI texels (texelFetch) */

enum { GPU_POINTS, GPU_LINES, GPU_TRIANGLES, GPU_TRIANGLE_STRIP };

/* Sampling of a texture (set once per texture). */
enum { GPU_NEAREST, GPU_LINEAR, GPU_LINEAR_MIPMAP }; /* GPU_LINEAR_MIPMAP: mipmaps made from level 0 by the device */
enum { GPU_CLAMP, GPU_REPEAT };

/* Fixed-function state. */
enum { GPU_EQ_ADD, GPU_EQ_SUB, GPU_EQ_REV_SUB };
enum { GPU_F_ZERO, GPU_F_ONE, GPU_F_SRC_ALPHA, GPU_F_ONE_MINUS_SRC_ALPHA, GPU_F_SRC1_ALPHA };
enum { GPU_Z_NEVER, GPU_Z_ALWAYS, GPU_Z_GEQUAL, GPU_Z_GREATER };
enum { GPU_LOGIC_OFF, GPU_LOGIC_AND, GPU_LOGIC_OR };

typedef struct GpuState {
    uint8_t blend;      /* 0: off */
    uint8_t eq;         /* colour equation (alpha always adds) */
    uint8_t src, dst;   /* colour factors */
    uint8_t srcA, dstA; /* alpha factors */
    uint8_t cmask;      /* colour write mask: r g b a = bits 0..3 */
    uint8_t ztest;      /* 0: no depth test (and no depth write) */
    uint8_t zfunc;      /* GPU_Z_* */
    uint8_t zwrite;
    uint8_t logic; /* GPU_LOGIC_* (integer targets) */
    uint8_t pad;
} GpuState;

/* The state with nothing on: no blend, every colour channel written, no depth, no logic op. */
#define GPU_STATE_PLAIN {0, GPU_EQ_ADD, GPU_F_ONE, GPU_F_ZERO, GPU_F_ONE, GPU_F_ZERO, 0xF, 0, GPU_Z_ALWAYS, 0, 0, 0}

/* A member of a program's parameter block: its uniform's name (GL), type, array length and std140 offset. */
enum { GPU_P_INT, GPU_P_UINT, GPU_P_IVEC2, GPU_P_IVEC4, GPU_P_UVEC4 };
typedef struct GpuParam {
    const char *name;
    uint8_t type, count;
    uint16_t offset;
} GpuParam;

/* A program (port/tools/shaders.py writes them): its GL sources, its SPIR-V, its parameter block (std140; GL sets
   the members as uniforms, Vulkan reads the block at binding 0, samplers at binding 1 + slot). vertex: the vertex
   layout it reads (GPU_LAYOUT_*: none when it makes its own vertices, a rectangle from the vertex index). dual: its
   fragment shader has the second output that dual-source blending reads. */
enum { GPU_LAYOUT_NONE, GPU_LAYOUT_GS, GPU_LAYOUT_UI, GPU_LAYOUTS };
typedef struct GpuProgram {
    const char *name;
    const char *glVs, *glFs;
    const uint32_t *spvVs;
    uint32_t spvVsWords;
    const uint32_t *spvFs;
    uint32_t spvFsWords;
    uint32_t paramBytes;
    const GpuParam *params;
    int nparams;
    int vertex;
    int dual;
    uint32_t slots; /* bit n: its shaders read slot n (a device need not keep the other slots ready) */
} GpuProgram;

/* The vertex the draw programs read (integer attributes): 12.4 position, Z, colour, S / T / Q (float bits) or U / V,
   fog, the index of its state record. */
typedef struct GpuVtx {
    int32_t x, y;
    uint32_t z, rgba, s, t, q, fog, state;
} GpuVtx;

/* The vertex of the settings overlay's program (GPU_LAYOUT_UI, ImGui's): position in window pixels and texture
   coordinate as float bits (the overlay computes them; the devices only move the bytes), colour RGBA8. */
typedef struct GpuUiVtx {
    uint32_t x, y, u, v;
    uint32_t rgba;
} GpuUiVtx;

/* Common draws a device can prepare before first use. Formats are GpuFormat or -1 for no attachment
   (both -1 for the window). These are hints, not a restriction on what the game may draw. */
typedef struct GpuPipeline {
    int program, topology, colour, depth;
    GpuState state;
} GpuPipeline;

/* What a device needs at start: the window, the programs to build and the slots' names (GL binds samplers by name). */
typedef struct GpuInit {
    void *(*glGetProc)(const char *name); /* GL: the context's loader */
    void *window;                         /* Vulkan: the SDL window (with SDL_WINDOW_VULKAN) */
    void *(*vkGetInstanceProcAddr)(void); /* Vulkan: SDL_Vulkan_GetVkGetInstanceProcAddr */
    const char *const *(*vkInstanceExtensions)(uint32_t *count);
    int (*vkCreateSurface)(void *window, void *instance, void *surface); /* SDL_Vulkan_CreateSurface */
    void (*windowSize)(int *w, int *h);                                  /* the drawable's size in pixels */
    const GpuProgram *programs;
    int nprograms;
    const char *const *slotNames; /* sampler names by slot */
    const uint8_t *slotKinds;     /* by slot: 0 float sampler, 1 integer sampler, 2 texel buffer */
    int nslots;
    int vsync;             /* 0 off, 1 on, -1 adaptive where the device has it */
    const char *cacheFile; /* where a device may keep what it compiled (Vulkan pipelines); NULL: nowhere */
    const GpuPipeline *common;
    int ncommon;
} GpuInit;

/* Limits a device reports (limit()). */
/* GPU_WINDOW_Y_UP: the window's normalised y = -1 is its bottom row (GL), else its top row (Vulkan).
   GPU_UPLOAD_ENDS_PASS: a texture upload between draws ends the device's run of draws into a target (a Vulkan render
   pass), so data the draws read often is better written into a mapped texel buffer (bufMap) than uploaded. */
enum { GPU_MAX_TEXTURE_SIZE, GPU_MAX_TEXEL_BUFFER, GPU_HAS_TIMER, GPU_HAS_SAMPLES_QUERY, GPU_WINDOW_Y_UP,
       GPU_UPLOAD_ENDS_PASS };

typedef struct GpuOps {
    const char *name;                                      /* "gl", "vk" */
    int (*init)(const GpuInit *in, char *why, int whylen); /* 1: ready */
    void (*shutdown)(void);
    const char *(*describe)(void); /* API version and device: the console's `ttt: <name>:` line */
    const char *(*gpuInfo)(void);  /* the device and API for the crash report */
    int (*limit)(int what);
    void (*stats)(uint32_t uploads[3]); /* texture uploads: straight, through a staging ring; ring on */

    GpuTex (*texCreate)(GpuFormat f, int w, int h, const void *data);
    void (*texDestroy)(GpuTex t);
    void (*texSampling)(GpuTex t, int filter, int wrap);
    /* Rows y .. y + h - 1, columns x .. x + w - 1 from data (packed rows of the format's texels). */
    void (*texUpload)(GpuTex t, int x, int y, int w, int h, const void *data);
    void (*texMipmaps)(GpuTex t);

    GpuBuf (*bufCreate)(size_t bytes, int usage);
    /* Bytes at..at + bytes - 1 to write, unsynchronised: the GPU still reads earlier parts, never this one. fresh: the
       ring wrapped, the device gives the buffer new storage (the old stays until the GPU is done with it). */
    void *(*bufMap)(GpuBuf b, size_t at, size_t bytes, int fresh);
    void (*bufUnmap)(GpuBuf b);

    void (*bindTex)(int slot, GpuTex t);
    void (*bindTexelBuf)(int slot, GpuBuf b);
    void (*bindVertices)(GpuBuf b, int layout); /* the buffer the programs of that layout read */
    /* Draw into colour texture c and depth texture z; both 0: the window (after present(), or cleared by the first
       clear), whose viewport and scissor rectangles count from the top left. */
    void (*target)(GpuTex c, GpuTex z);
    void (*viewport)(int x, int y, int w, int h);
    void (*scissor)(int on, int x, int y, int w, int h);
    void (*program)(int id);
    void (*params)(const void *p, uint32_t bytes); /* the current program's parameter block */
    void (*state)(const GpuState *s);
    void (*draw)(int topology, uint32_t first, uint32_t count);
    void (*clear)(const uint32_t rgbaBits[4]); /* the current colour target, inside the scissor when on */

    /* Same-size copy of a rectangle (pixels, x1 / y1 exclusive) between colour textures of one format. */
    void (*copy)(GpuTex src, GpuTex dst, int x0, int y0, int x1, int y1);
    /* Synchronous read back of a rectangle into out, packed: RGBA8UI / RGBA8 4 bytes, R16UI 2, RGBA16F 8 per texel. */
    void (*read)(GpuTex t, int x, int y, int w, int h, void *out);
    void (*finish)(void); /* waits for the GPU (low latency) */

    /* Timers: a span of GPU time (begin / end, never nested) or a timestamp into query q of a pool of n. */
    int (*queryPool)(int n); /* returns the pool's id, 0 when timers are missing */
    void (*queryBegin)(int pool, int q);
    void (*queryEnd)(int pool, int q);
    void (*queryStamp)(int pool, int q);
    int (*queryResult)(int pool, int q, uint64_t *ns); /* 1 when available (ns elapsed, or the timestamp) */
    /* Samples that passed the depth / fragment tests during the draws between begin and end (debug checks). */
    void (*samplesBegin)(void);
    uint32_t (*samplesEnd)(void);

    /* The window's picture: src (sw x sh) into rectangle dst = {x, y, w, h} (top-left origin) of the ww x wh window,
       the rest black, filtered or not; the platform swaps after it (plat_window.c, after the overlay). */
    void (*present)(GpuTex src, int sw, int sh, int ww, int wh, const int dst[4], int linear);
    /* The picture present() recorded, on the screen (Vulkan: submit and queue it; GL: nothing, SDL swaps). */
    void (*swap)(void);
    /* The window's picture as it will be shown (asked before the swap): w x h RGBA8, top row first, in rgba once
       the swap is done (GL: at once). 1 when it will be there. For tests and comparisons (TTT_WINDOW_DUMP). */
    int (*readWindow)(uint8_t *rgba, int w, int h);
    /* V-sync from the next picture on: 0 off, 1 on, -1 adaptive (a late picture goes out at once). 1 when the device
       has that mode; else it keeps plain v-sync (or, for off, the closest it has). NULL: the platform sets it (GL). */
    int (*vsync)(int want);
} GpuOps;

extern const GpuOps gGpuGl;
extern const GpuOps gGpuVk;

#endif
