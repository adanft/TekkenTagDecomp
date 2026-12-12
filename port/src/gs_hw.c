/*
 * The GS on the GPU (T30 batch 3): the window's drawing. The software rasteriser of gs_core.c stays the reference
 * (headless runs, dumps, self-tests); this back end runs on the window thread (plat_window.c, which owns the graphics
 * API's context) when the window is open with TTT_RENDERER=gl (the default when windowed), and carries out the same
 * commands the front end queues for the raster workers, in order. It never calls a graphics API: it drives a GPU device
 * (gpu.h: gpu_gl.c for OpenGL 3.3), and its programs come from port/src/shaders/ (port/tools/shaders.py):
 *
 *   - GS memory: gs_core.c's 4 MB stay on the CPU for uploads, local copies and CLUT loads, and are mirrored in a
 *     1024 x 1024 RGBA8UI texture (one GS word per texel: word w at (w & 1023, w >> 10)). Every texture read decodes
 *     the GS's swizzled layout in the shader from that mirror (the page tables of gs_core.c as small textures), so any
 *     format, any CLUT trick and any reinterpretation reads what the GS would.
 *   - Render targets: FRAME / ZBUF buffers are linear GL textures (RGBA16F, DEPTH32F) the primitives draw into (colour
 *     0xFF = 1.0, alpha 0x80 = 1.0 as the GS's blend reads it, so that a blend weighed by the source alpha needs one
 *     colour output, see Key.prog). A target
 *     is loaded from the mirror when it is created or grows (whole pages), and written back into the mirror (a
 *     "resolve": a draw that scatters its pixels to their GS words) only when something reads its pages: a texture, a
 *     CLUT load, the display, an upload or another target over the same memory. A 24-bit target owns only the low 3
 *     bytes of its words (the game keeps PSMT8H / 4HL / 4HH fonts in the top byte of its frame buffer).
 *   - Per page the back end knows which bytes the CPU wrote and the mirror has not seen yet (pushed before the next
 *     GPU use, with a colour mask when only some bytes changed) and which bytes the GPU wrote that the CPU copy lacks
 *     (read back before the CPU writes or reads those bytes: uploads and local copies into resolved pages; a CLUT load
 *     from them runs on the GPU instead, see clut()).
 *   - Primitives become vertices (integer attributes: 12.4 positions, Z, colour, S / T / Q float bits or U / V, fog)
 *     and a per-primitive state record (texture, CLUT row, wrap, filter, TFX / TCC, fog, alpha test, scissor, blend
 *     selects) in a texture buffer; a draw call covers every primitive until the target or a fixed-function setting
 *     changes (blend equation, depth test / write, colour mask, the alpha test's fail mode). Both buffers are rings
 *     written unsynchronised (T30 batch 4). An alpha test with the same outcome for every pixel of a primitive (its
 *     alpha range: alpha_range) is no test, and a repeated pass on the same vertices shares the depth write of the
 *     first (same_depth): most two-pass batches of batch 3 are gone.
 *   - The shader computes everything the GS does per pixel in integers (texel addressing, wrap modes, CLUT, TEXA,
 *     bilinear with 4-bit fractions, TFX / TCC, fog, alpha test, FBA); the blend ((A - B) * C >> 7) + D is fixed-function
 *     dual-source blending: the shader outputs Cs * |ks| and |kd| for the batch's equation (add, subtract or reverse
 *     subtract). The targets are half floats so that kd above 1 (C = As up to 0xFF: the stages' lighting passes,
 *     Cd * As) is not clamped; values are clamped to 0..255 when written back into GS memory. The alpha test's
 *     FB_ONLY / ZB_ONLY / RGB_ONLY fail modes draw the batch twice with other masks (passing pixels, then failing
 *     ones), so such a batch only holds primitives with the same state record (the GS's own batches): a multi-pass
 *     surface (base, light, add) keeps its order per pixel.
 *   - Repeated work is cached: the CLUT buffers a load gave (by its fields, GS memory's generation and the buffer
 *     before it), the expanded CLUT rows (by content), the pages a target drew since its last resolve (by rows).
 *   - The display: both read circuits merged as PMODE asks (gs_core.c's display_into, as a shader reading the
 *     mirror), into a picture of the display's size; the window shows it letterboxed, TTT_DUMP writes it as PNG.
 *
 *   - Video options (T37, docs/port/video.md): targets at N x N GL pixels per GS pixel (GS memory stays 1x: a resolve
 *     reads each pixel's first sample; a texture that is a colour target in the same format samples the target's
 *     snapshot at full resolution), widescreen margins on 640-wide targets (the full-width draws go on into them, the
 *     HUD's sprites stay 4:3), the game's flicker filter replaced by the frame it copies, low latency (a frame
 *     presented when the game has copied it).
 *   - Integrated GPUs: a texture from GS memory is decoded once into the texture cache (tc_lookup) and read from there
 *     with one fetch per tap; batches run the smallest program variant that draws them (Key.prog).
 *   - Texture packs (T39, docs/port/textures.md, gs_texpack.c): a textured primitive's texture is named as PCSX2 names
 *     it (tp_lookup, cached per texture until its pages change), dumped when new, and sampled from a replacement
 *     (uRepl) instead of GS memory when one has its name.
 *
 * Not modelled here (counted, `ttt: gl:` line of the TTT_FRAMES report): the destination alpha test (DATE), C = Ad on
 * a 32 / 16-bit frame (taken as 0x80), partial FBMSK bytes, COLCLAMP 0 (wrap), PABE with a subtracting equation; 16-bit
 * frames keep more than 5 bits per channel and a blend result above 255 is only clamped when written back (the next
 * blend on that pixel sees it unclamped). Colours and depth go through the GPU's float units: pictures are close to
 * the software ones, not identical.
 *
 * No host floating point: everything here is integer; floats exist only inside the shaders, on the GPU. Nothing the
 * game reads comes from this file (the GS writes no game memory; SIGNAL / FINISH / LABEL stay on the game's thread).
 * The device loads its API at run time (no link against libGL or the Vulkan loader).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "port_host.h"
#include "gs.h"
#include "gs_int.h"
#include "plat_settings.h"
#include "plat_mods.h"
#include "gpu.h"
#include "gs_shaders_inl.h" /* the programs and their parameters (port/tools/shaders.py) */

void Port_Fatal(int code, const char *msg); /* plat_crash.c: the error report the guardian shows, then the exit */

/* The port builds with -fno-builtin (the game's own string functions), so every memset / memcpy / memcmp was a call
   through plat_libc.c's wrappers into the C library, a dozen per primitive (key, state record, depth writers): the
   compiler's own copies and compares of the fixed sizes instead (the same bytes; other sizes still call). */
#define memset __builtin_memset
#define memcpy __builtin_memcpy
#define memcmp __builtin_memcmp

/* The graphics card and its driver for the crash and error reports (plat_crash.c), set once the back end is ready. */
char gPortGpuInfo[192];

/* The draw program comes in variants (sProgDraw[], see Key.prog), so that the GPU runs a small one for most draws: an
   integrated GPU runs a large program or one with two colour outputs on fewer pixels at a time (Intel: 8 instead of 16,
   half the speed). CACHED: every texture of the batch is in the texture cache (or none is textured); SNAP: every
   texture of the batch is a target's snapshot (scale 2 and up, widescreen); neither: any texture. SINGLE: one
   colour output; the batch does not blend (ABE 0: the destination's weight is 0), or its destination weight is one GL
   reads from the source alpha the target stores (0x80 = 1.0): 0, 1, As or 1 - As (blend_state). */
#define PROG_CACHED 1
#define PROG_SNAP 2
#define PROG_SINGLE 4

/* The primitives. State record (3 uvec4 per primitive, see state_of()):
   s0.x flags: 0 tex, 1 fst, 2-3 tfx, 4 tcc, 5 gouraud, 6 fog, 7-8 filter, 9 fba, 10 atest, 11-13 atst, 14 lcm,
               15-16 lodl, 17 mmag linear, 18 mmin linear, 19 aem, 20 pabe, 21 blend, 22-29 A / B / C / D selects,
               30 the frame has no alpha (C = Ad reads 0x80)
   s0.y tbp | tbw << 14 | tpsm << 20 | lw << 26     s0.z lh | wms << 4 | wmt << 6 | CLUT row << 8 | aref << 24
   s0.w minu | maxu << 10 | lodk << 20               s1.x minv | maxv << 10 | afix << 20
   s1.y ta0 | ta1 << 8                               s1.z scissor x0 | x1 << 16   s1.w scissor y0 | y1 << 16
   s2.x fog colour      s2.y the snapshot's margin; without one, bit 31: the texels are in the texture cache (uTCache), at
                        texel (u, v) + (bits 0-12, bits 13-25) - 1024 (see tc_lookup)
   s2.z bit 0: a replacement texture (uRepl, T39) instead, of the texels x0 | w << 12 (bits 1-11, 12-23); s2.w y0 | h << 12 */
/* ------------------------------------------------------------------------------------------------ state */

#define MAX_RT 16
#define RT_ROWS 1024 /* rows of a target at most (the GS addresses 2048; the game draws within 1024) */
#define PAL_ROWS 2048
#define MAX_VERTS (1 << 18)   /* per draw-call flush */
#define MAX_STATES 32768
#define VB_RING (1 << 21)     /* vertices in the vertex buffer: written in turn, given new storage when it wraps */
#define ST_RING (1 << 18)     /* state records in the state buffer, the same way */

typedef struct Rt {
    int used, depth;
    uint32_t bp, bw, psm;   /* bp in blocks (FRAME / ZBUF give whole pages); psm: FRAME's, or 0x30 | ZBUF's */
    uint32_t rows;          /* rows loaded: whole pages */
    int dirty;              /* drawn since its last resolve, in rows dy0..dy1 */
    int dy0, dy1;
    int dpValid;            /* dpages: the pages of rows dy0..dy1 */
    uint32_t dpages[16];
    uint32_t pages[16];     /* the pages of its rows */
    uint32_t bytes;         /* the bytes of a word it owns: 0x7 for 24 bits */
    GpuTex tex;
    int w;
    /* T37 */
    int m;                  /* widescreen margin left and right (GS pixels; a 640-wide target only) */
    int tw, th;             /* the texture's size: (w + 2 m) x rows GS pixels, sScale GL pixels each */
    GpuTex snap;            /* a copy for texture reads of it at full resolution (snap_update) */
    int snapDirty, sx0, sx1, sy0, sy1; /* the rectangle drawn since that copy (GS pixels; x from -m) */
    uint32_t snapGen;       /* the copy's serial number */
    uint32_t mgen, snapMgen; /* the window picture its margins were last drawn in (and as of the copy) */
    int copyOf;             /* 1 + the target whose snapshot copyGen it holds, halved vertically (the game's flicker filter) */
    uint32_t copyGen;
} Rt;


/* What a draw call shares (a change ends the batch). Small fields in 20 bytes with no padding (pad, pad2: 0, from
   key_of's memset), so that key_eq compares, and a copy moves, three words (T15: prim compares and copies keys for
   every primitive, a tenth of its time with a word per field). */
typedef struct Key {
    int8_t rt, zrt;         /* target, depth target (-1: none) */
    int8_t src;             /* the target whose snapshot the texture is (-1: GS memory) */
    uint8_t kind;           /* 0 triangles, 1 lines, 2 points */
    uint8_t blend;          /* 0 off, 1 add, 2 subtract, 3 reverse subtract, 4 zero; bits 4-6 the weight (dst_weight) */
    uint8_t dwrite;         /* depth write (dfunc below) */
    uint8_t prog;           /* the draw program's variant: PROG_CACHED or PROG_SNAP, | PROG_SINGLE */
    uint8_t cmask;          /* colour mask r g b a = bits 0..3 */
    uint8_t pass;           /* 0 one pass, no alpha test; 1 one pass, failing pixels dropped; 2 two passes */
    uint8_t fmask, fdwrite; /* the second pass's masks */
    uint8_t pad;
    uint16_t dfunc;         /* the depth test: 1 + GPU_Z_* (0: none) */
    uint16_t pad2;
    GpuTex repl;            /* a texture pack's replacement the primitives sample instead (T39), 0 none */
} Key;
_Static_assert(sizeof(Key) == 20 && MAX_RT <= 127, "Key: 20 bytes without padding, target numbers in 8 bits");

/* What started each batch (sSplitBy): the first after a flush, the first field of the key that differs from the last
   batch's (key_diff's order), or a two-pass batch's primitive with a new state record meeting its pixels. */
static const char *const kSplitWhy[] = {"after a flush", "target", "depth target", "snapshot", "kind", "blend",
                                        "depth test", "depth write", "program", "colour mask", "alpha pass", "failing masks",
                                        "replacement", "two-pass overlap"};
static uint32_t sSplitBy[sizeof kSplitWhy / sizeof kSplitWhy[0]];

/* Whether two keys are equal (memcmp's answer: struct Key has no padding), without a call into the C library. */
static int key_eq(const Key *a, const Key *b) {
    uint64_t a0, a1, b0, b1;
    uint32_t a2, b2;
    memcpy(&a0, a, 8);
    memcpy(&a1, (const char *)a + 8, 8);
    memcpy(&a2, (const char *)a + 16, 4);
    memcpy(&b0, b, 8);
    memcpy(&b1, (const char *)b + 8, 8);
    memcpy(&b2, (const char *)b + 16, 4);
    return ((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2)) == 0;
}

static int key_diff(const Key *a, const Key *b) {
    const int f[12][2] = {{a->rt, b->rt}, {a->zrt, b->zrt}, {a->src, b->src}, {a->kind, b->kind}, {a->blend, b->blend},
                          {a->dfunc, b->dfunc}, {a->dwrite, b->dwrite}, {a->prog, b->prog}, {a->cmask, b->cmask},
                          {a->pass, b->pass}, {a->fmask != b->fmask || a->fdwrite != b->fdwrite, 0},
                          {a->repl != b->repl, 0}};
    int i;
    for (i = 0; i < 12; i++) {
        if (f[i][0] != f[i][1]) {
            return 1 + i;
        }
    }
    return 13;
}

static int sReady;
/* The video options (T37, docs/port/video.md), applied at the window's pictures. */
static int sScale = 1;     /* internal resolution: a GS pixel of a target is sScale x sScale GL pixels */
static int sMarg;          /* GS pixels added left and right of 640-wide targets (0 since the wider camera) */
/* Widescreen by a wider camera (video.aspect 16:9 / 21:9): the game draws its 640-wide picture with a camera that sees
   more at the sides (Port_CamScaleQ16, src/stage.c Cam_SetDistance), the window shows it stretched to the aspect
   (sPicMarg: the margin a square-pixel picture of that shape would have each side) and the processor's 2D comes back
   to its shape, squeezed toward the middle by sSqueeze (1/65536). */
static int sPicMarg;
static int32_t sSqueeze = 65536;
static uint32_t sPillarPic;        /* the window picture in which a 2D screen's picture was put in the middle */
static uint32_t sVu1Pic;           /* the window picture in which VU1 (PATH1) last drew: a 3D scene (a fight) */
static int sDeflicker = 1; /* 0: the frame the game blurs into its half-height display buffer is shown instead */
static int sSmooth = 1;    /* the picture scaled into the window bilinear (1) or nearest (0) */
static int sStretch;       /* the picture over the whole window, its shape not kept (video.stretch, issue 8) */
static int sLowLat;        /* low input lag: present a frame when the game copies it, glFinish after the swap */
static uint32_t sFrame = 2; /* window pictures (margins drawn in this one or the last are shown) */
static uint32_t sSnapGen;
static int sCopyPend = -1; /* the game is copying its frame into this target (its display buffer) */
static int sCopyHits;      /* copy primitives that covered the display buffer's last pixel (the copy's last cell) */
static int sEarlyShown;    /* low latency: the picture of the next VBlank is on the screen already */
static DispRegs sLastRegs;
static int sLastRegsValid;
static uint64_t sShowNs[2]; /* when the last two window pictures' VBlanks were queued (host ns) */
static uint64_t sBlitNs;    /* when the window last got a picture (host ns, window_blit) */
static struct { uint32_t presents, early, skipped, n[2]; uint64_t latSum[2], latMax[2]; } sPres; /* [1]: early presents */
/* T38: frame pacing (docs/port/video.md), from the window picture of VBlank TTT_PACE_FROM (default 600) on: the
   intervals between presents (swap returned) and between the VBlank pictures' queueing on the game's side, as
   histograms of 20 us bins up to 100 ms (longer ones only counted and in the max). */
#define PACE_BIN_NS 20000u
#define PACE_BINS 5000u
#define VBLANK_NS 16683333u /* 1 / 59.94 Hz */
typedef struct { uint32_t bins[PACE_BINS], n, over, late; uint64_t sum, max, last; } Pace;
static Pace sPacePres, sPaceQueue;
static uint32_t sPaceFrom, sPaceDropped; /* 0: TTT_PACE_FROM not read yet */
static uint32_t sPaceShows, sPaceRepeats; /* VBlank pictures, those without a new game frame since the last */
static uint16_t sPaceLastFrame;
static int sPaceOn;
static uint64_t sSwapSum, sSwapMax;
static int sDispW, sDispH; /* the display texture's size */
static int sCause; /* what asks for a resolve / read back (TTT_FRAMES report): 0 texture, 1 CLUT, 2 upload, 3 display, 4 target */
static uint32_t sResBy[5], sRbBy[5];
static const GpuOps *gpu; /* the device (gpu.h): GL or Vulkan */
static GpuTex sVramTex, sTabTex, sInvTex, sPalTex, sStageTex, sDispTex;
static GpuBuf sStateBuf, sVbo;
/* The programs' parameters as the shaders read them (gs_shaders_inl.h); a device sends what changed. */
static HwDrawP sDrawP[8]; /* by Key.prog */
static HwResolveP sResolveP;
static HwLoadP sLoadP;
static HwStageP sStageP;
static HwDisplayP sDispP;
static HwTexDecodeP sTexDecodeP;
static HwBitsP sBitsP;
static HwClutLoadP sClutLoadP;
static HwClutExpandP sClutExpandP;
static const uint8_t kDrawProg[8] = {HWP_DRAW0, HWP_DRAW1, HWP_DRAW2, HWP_DRAW0, HWP_DRAW4, HWP_DRAW5, HWP_DRAW6, HWP_DRAW4};
/* The fixed-function state the next draw uses (a device sets what changed). */
static GpuState sSt = GPU_STATE_PLAIN;
#define CLUT_ROWS 64 /* GPU CLUT buffers per texture; two textures, the rows taking turns (a pass reads the previous row) */
static GpuTex sClutTex[2];
/* The CLUT buffer's halves only the GPU has (sClutTex row sClutGpu: serial number, row (n >> 1) % CLUT_ROWS of texture
   n & 1); sClutHash is then a serial number (with the top bit set) instead of the content's hash. */
static uint32_t sClutUnk[16], sClutGpu, sClutSerial;
static int sClutUnkAny;
static uint32_t sMirrorGen; /* bumped whenever the mirror changes (resolves, pushes) */
/* The last load run on the GPU: the same one again, on the buffer it left and the same mirror, changes nothing (the game
   sends TEX0 with CLD 1 before every batch) */
static struct { uint64_t key, ktc, after; uint32_t mirrorGen; } sLastGpuLoad;
static Rt sRt[MAX_RT];
static uint32_t sRtGen;     /* bumped when a target may come, go or change its buffer (rt_find, rt_drop): sSame */
static uint8_t sCpuDirty[512]; /* bytes of the page the CPU wrote that the mirror lacks */
static uint8_t sGpuNewer[512]; /* bytes of the page the GPU wrote (resolves) that the CPU copy lacks */
static int sGpuPages;          /* pages with sGpuNewer bytes */
static uint32_t sMemGen;       /* bumped whenever the CPU copy of GS memory changes (uploads, copies, read backs) */
/* Issue 11: an upload into pages whose bytes the GPU wrote (sGpuNewer) reads nothing back. The CPU copy then holds the
   GPU's bytes stale but the upload's bits current: sCpuBits keeps those bits (a word per GS memory word) while the
   page is GPU-newer, and push sends the mirror only them (sBitsPush), so it ends up with both. A later read back still
   brings the page back whole (it pushes first). Only resolves change bits of the mirror the CPU does not write. */
static uint32_t *sCpuBits; /* 4 MB: on the heap, so the program image stays inside 0x08000000-0x09000000 */
__attribute__((constructor)) static void cpu_bits_alloc(void) {
    /* process-lifetime, like the static array it replaces: not one of Gl_Init's allocations (the parentheses keep a
       calloc macro, such as tests/test_port_gpu.py's allocation counter, from counting it) */
    sCpuBits = (calloc)(1u << 20, sizeof *sCpuBits);
    if (sCpuBits == NULL) {
        fprintf(stderr, "ttt: out of memory (GS memory bits)\n");
        Port_Fatal(1, "out of memory (GS memory bits)");
    }
}
static uint8_t sBitsPush[512]; /* per page: bits to push */
/* per page: the bytes of its words sCpuBits may have bits in (0: none). A 24-bit target's resolves (the trail fight's
   frame) leave the top byte's bits: without this, each one cleared the other bytes of those pages' words again. */
static uint8_t sBitsAny[512];
static int sBitsPushes;        /* pages with sBitsPush */
static GpuTex sBitsTex;
static uint64_t sClutHash;     /* the CLUT buffer's content (clut_hash) */
static uint32_t sDirtyEpoch, sCheckedEpoch; /* bumped when a target becomes dirty: sDirtyAny is then made again */
static int sChecked;
static uint32_t sDirtyAnyGen; /* bumped when sDirtyAny is made again */
static uint64_t sSnapCopies, sSnapPixels; /* snapshot updates and the target pixels they copied (TTT_FRAMES report) */
static uint32_t sSnapCheckEvery = UINT32_MAX, sSnapChecks, sSnapMismatch; /* TTT_GS_SNAPCHECK=n: every n-th update compared whole */
static uint32_t sSelfSnaps; /* 1x: primitives that sampled the target they draw into from its snapshot (self_source) */
static uint32_t sDirtyAny[16];     /* the pages of the targets drawn since their resolve, or more (dirty_any) */
/* The CLUT buffer, loaded in order with the primitives. Its identity sClutHash (clut_hash) is a sum of a hash per
   block of 16 entries (sBlkH, sBlkSum), so that a load writing one or two blocks (4-bit CLUTs, most loads) changes it
   without hashing the whole buffer again. sBlkOk: sBlkH holds the buffer's blocks (cleared by a write that does not
   hash them: clut_hash makes them again). A load of the whole buffer (8-bit CLUTs of 32-bit entries) only points at
   its entries (sClutSrc, one of clut()'s kept loads): they are copied in when the buffer is read (clut_sync), most
   loads never are (their CLUT rows are found by the buffer's identity). */
static uint16_t sClut[512];
static uint64_t sBlkH[32], sBlkSum;
static int sBlkOk;
static const uint16_t *sClutSrc;
static void clut_sync(void) {
    if (sClutSrc != NULL) {
        memcpy(sClut, sClutSrc, sizeof sClut);
        sClutSrc = NULL;
    }
}
static uint32_t (*sPal)[256];  /* CLUT rows waiting for the next draw call */
static uint8_t sPalA[PAL_ROWS][2]; /* per CLUT row: its entries' smallest and largest alpha */
static uint32_t sPalNext, sPalUp;
/* The CLUT rows made on the CPU go into a texel buffer (sPalBuf, pal.glsl) instead of sPalTex on a device whose
   uploads end its passes (GPU_UPLOAD_ENDS_PASS) and has room for it (TTT_GS_PALBUF=0: sPalTex): written into mapped
   memory, no copy command between draws. On Vulkan each upload of new rows ended the render pass of the draws around
   it, about 18 a picture (-35 to -47 % render passes). GL keeps sPalTex: it has no passes to end, the extra buffer
   maps cost it, and Intel's Windows GL driver showed a picture now and then with rows not yet written. sPalBufEpoch:
   sPalEpoch when the buffer last got new storage (a row written after a wrap of the rows must not land under the
   GPU's reads). */
static GpuBuf sPalBuf;
static int sPalBufOn;
static uint32_t sPalBufEpoch = (uint32_t)-1;
static struct { uint64_t ver; uint32_t cpsm, csa, bits; uint64_t texa; int row; } sPalKey = {0, 0, 0, 0, 0, -1};
static uint32_t sPalKeySet; /* bumped when sPalKey's fields are set (pal_row's slow path, a state reset): sSame */
static GpuVtx *sV;
static uint32_t sNv;
static uint32_t sClippedVerts; /* count toward the original flush boundary, not the upload */
static uint32_t (*sS)[12];
static uint32_t sNs;
static uint32_t sVbBase, sStBase, sStRing; /* where the next flush writes in the rings (vertices, state records) */
/* A draw call: the primitives sharing the fixed-function state (a two-pass alpha test also needs the same state record,
   as the GS's own batches: its failing pixels are drawn after the passing ones of the whole batch). */
typedef struct Batch {
    Key k;
    uint32_t first, count;
    uint8_t disjoint;  /* two-pass: its primitives cover different pixels (sShape), so drawn in any order */
    uint8_t keepBlend; /* preserve the merge boundary of a two-pass test removed by the texture cache */
} Batch;
#define MAX_BATCHES 32768
static Batch *sB;
static uint32_t sNb;

/* The primitives of the last two-pass batch, to tell whether a new one covers a pixel of theirs: a triangle (12.4
   window coordinates) or, for other kinds, only a box (GS pixels, one more each side). */
typedef struct Shape {
    int32_t x[3], y[3];
    int tri, bx0, bx1, by0, by1;
} Shape;
#define MAX_SHAPES 32
static Shape sShape[MAX_SHAPES];
static int sShapes;

/* Whether edge e of triangle a has all of b on its outer side: strictly, or along that same edge (both triangles have
   its two vertices; GL draws the pixels of a shared edge once). */
static int edge_apart(const Shape *a, int e, const Shape *b) {
    int p = e, q = (e + 1) % 3, r = (e + 2) % 3, i, on = 0, ends = 0;
    int64_t nx = -(int64_t)(a->y[q] - a->y[p]), ny = (int64_t)(a->x[q] - a->x[p]);
    int64_t side = nx * (a->x[r] - a->x[p]) + ny * (a->y[r] - a->y[p]);
    for (i = 0; i < 3; i++) {
        int64_t t = nx * (b->x[i] - a->x[p]) + ny * (b->y[i] - a->y[p]);
        if (side > 0 ? t > 0 : t < 0) {
            return 0;
        }
        if (t == 0) {
            on++;
            ends += (b->x[i] == a->x[p] && b->y[i] == a->y[p]) || (b->x[i] == a->x[q] && b->y[i] == a->y[q]);
        }
    }
    return on == 0 || (on == 2 && ends == 2);
}

/* Whether shapes a and b cover no pixel in common (conservative). */
static int shapes_apart(const Shape *a, const Shape *b) {
    int e;
    if (a->bx1 < b->bx0 || b->bx1 < a->bx0 || a->by1 < b->by0 || b->by1 < a->by0) {
        return 1;
    }
    if (!a->tri || !b->tri) {
        return 0;
    }
    for (e = 0; e < 3; e++) {
        if (edge_apart(a, e, b) || edge_apart(b, e, a)) {
            return 1;
        }
    }
    return 0;
}
/* The pages a texture's registers read (texture_hazard); apart: 1 + sDirtyAnyGen when sDirtyAny then missed them. */
static struct { uint64_t tex0, clamp; uint32_t pages[16]; int valid; uint32_t apart; } sTexPages;
/* The geometry of a primitive for same_depth(): type, vertex positions and Z, scissor. */
typedef struct Geo {
    int type;
    int32_t xyz[3][3];
    int sc[4];
} Geo;
/* The last primitives that wrote depth wherever they passed their depth test, since the last one with ALWAYS: depth
   only grew since, so each one's pixels hold its depth or more (see same_depth()). valid: how many (up to ZSET, the
   newest at n - 1); h: their vertices' hash. n numbers them as they come (the k-th in slot (k - 1) % ZSET), chained
   by hash (bucket: the number of the newest with h % ZSET, prev: of the one before it with the same; 0 none), so a
   look walks the few of its hash instead of all of them: the numbers of the `valid` newest are n - valid + 1 .. n,
   and a slot written again holds a number past the older ones', where the walk has stopped already. */
#define ZSET 64
static struct { int valid, zrt; uint64_t n, bucket[ZSET], prev[ZSET]; uint32_t h[ZSET]; Geo g[ZSET]; } sLastZ;
static int sZSet = -1;      /* how many it keeps: TTT_GS_ZSET (1: only the last one, as before) */

/* Whether two primitives have the same vertices (positions and Z, memcmp's answer). */
static int geo_same(const Geo *a, const Geo *b) {
    uint32_t diff = 0;
    int i, j;
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            diff |= (uint32_t)(a->xyz[i][j] ^ b->xyz[i][j]);
        }
    }
    return diff == 0;
}

/* Only a filter before the whole comparison (same_depth): equal geometry gives an equal hash, so which hash it is
   changes no match. Each word times its own odd constant, summed, then mixed: the multiplications run side by side
   instead of one chain of nine (a byte at a time was 6% of the window thread's time in a fight, a word at a time 3%). */
static uint32_t geo_hash(const Geo *g) {
    const int32_t *x = &g->xyz[0][0];
    uint32_t a = (uint32_t)x[0] * 0x9E3779B1u + (uint32_t)x[1] * 0x85EBCA77u + (uint32_t)x[2] * 0xC2B2AE3Du;
    uint32_t b = (uint32_t)x[3] * 0x27D4EB2Fu + (uint32_t)x[4] * 0x165667B1u + (uint32_t)x[5] * 0xD3A2646Du;
    uint32_t c = (uint32_t)x[6] * 0xFD7046C5u + (uint32_t)x[7] * 0xB55A4F09u + (uint32_t)x[8] * 0x7FEB352Du;
    uint32_t h = a + (b ^ (b >> 13)) * 0x846CA68Bu + (c ^ (c >> 11)) * 0x2C1B3C6Du + (uint32_t)g->type;
    h ^= h >> 15;
    h *= 0x297A2D39u;
    return h ^ (h >> 16);
}
static struct { uint32_t batches, draws, resolves, loads, pushes, readbacks, rts, date, ad, fbmsk, colclamp, pabe, overlapZ, shows, clutGpu, uploadBits, bitPushes; } sGlStat;
/* T39: texture packs (gs_texpack.c, docs/port/textures.md). A texture's name is computed once per its fields, its CLUT
   row and its pages' contents: a slot keeps the name until one of its pages changes (sPageGen, set from sGenClock when
   the CPU copy or the mirror of a page changes). */
typedef struct TpSlot {
    uint64_t k0, k1, k2;    /* TEX0's texture fields and CLAMP's; TEXA (16 / 24 bits); the CLUT's XXH3 (indexed) */
    uint64_t stamp;         /* sGenClock when named */
    uint32_t pages[16];
    int used, named, repl;  /* repl: the replacement's index, -1 none */
    uint32_t s10, s11;      /* the state record's s2.z / s2.w with the replacement: the texels it stands for */
} TpSlot;
#define TP_SLOTS 4096
static TpSlot *sTpSlot;
static uint64_t sPageGen[512], sGenClock = 1; /* 64 bits: never wraps, so a changed page is always newer */
static uint8_t sPageDrawn[512]; /* bytes of the page's words the GPU wrote (resolves) since the CPU wrote them (uploads, copies) */
static int sTpDump, sTpRepl;
static GpuTex *sTpTex;      /* per replacement: its texture (0: not uploaded yet) */
static uint8_t *sTpGone;    /* per replacement: nothing to upload (failed, or taken) */
static int sTpTexN;
static uint8_t sPalGpu[PAL_ROWS]; /* per CLUT row: made on the GPU (its entries are not known here) */
static uint64_t sPalXxh[PAL_ROWS]; /* per CLUT row: its entries' XXH3, 0 not computed yet */
static uint64_t sPalSum[PAL_ROWS]; /* per CLUT row made on the CPU: its entries' 64-bit FNV-1a (the texture cache's key) */
static struct { uint32_t named, drawn, other, gpuClut, uploads, replaced; } sTpStat;
/* The texture cache (tc_lookup): textures from GS memory decoded once into rectangles of one RGBA8UI texture (the
   atlas), each kept until a page it reads changes (sPageGen). The draw shader then reads a texel with one fetch
   instead of the page table, the mirror and the CLUT row: most of a frame's cost on an integrated GPU. */
typedef struct TcSlot {
    uint64_t k0, k1, k2;    /* TEX0's texture fields; the rectangle; the CLUT row's entries (indexed) or TEXA */
    uint64_t stamp;         /* sGenClock when decoded (or found in a target's pages) */
    uint64_t checked;       /* sGenClock when last found current */
    uint32_t flushes;       /* sFlushes when last drawn: queued draws read it until the next flush */
    uint32_t pages[16];
    int used, placed, direct; /* placed: it has a rectangle; direct: read from GS memory (in pages a target draws) */
    int inRt;               /* in a target's pages (TTT_GS_TEXTARGET): decoded again after each resolve of them */
    int ax, ay, w, h;       /* its rectangle in the atlas */
    int alpha128;           /* known to have alpha >= 128 at every texel */
} TcSlot;
#define TC_SLOTS 4096
/* TC_SLOTS entries, allocated by Hw_Init: not in the program image, which must stay inside the state hash's window for
   host addresses (plat_state.c HOST_HI) */
static TcSlot *sTcSlot;
static struct { uint64_t k0, k1, k2, clock; int slot; } sTcLast = {0, 0, 0, 0, -1};
static TcSlot *sTcDrawn;    /* the entry tc_lookup last returned: prim marks it drawn once the primitive is queued */
static uint32_t sTcGen;     /* bumped when an entry is made, made again or dropped (prim's kept answers of tc_lookup) */
static int sTcOn, sTcCheck, sTcTarget, sTcW, sTcH, sTcNextY; /* sTcTarget: TTT_GS_TEXTARGET (tc_lookup, tc_narrow) */
static struct { int y, x; } sTcShelf[11];  /* per height class (1 << c rows): the open shelf (y < 0: none) */
static GpuTex sTcTex;
static uint32_t sPalEpoch;  /* bumped when the CLUT rows start again from 0 */
static uint32_t sFlushes;   /* flushes so far */
static struct { uint32_t decodes, rtDecodes, hits, direct, resets, checked, differing; uint64_t texels, rtTexels; } sTcStat;

/* ------------------------------------------------------------------------------------------------ helpers */

/* TTT_GL_TIMER=2 (old hardware, any GPU): where each VBlank picture's GPU time goes, by kind of work. Timer queries do
   not nest, so the GL work is timed in spans of one kind each: the code doing a kind of GPU work names it (gk_set: it
   ends the open span when the kind changes and returns the kind before, which its caller's work goes back to after
   it), a span begins at that kind's first GL command (gk_go: work that issues none makes no span) and ends at the next
   change, so the CPU's time between GL work (queueing primitives) is in no span, whatever the GPU did meanwhile. Each
   span's GL_TIME_ELAPSED query goes round a ring, read a few pictures later once available, never waited for; a span
   that finds the ring full is not measured (dropped). Draw calls are split by class (gk_draw_kind): blending, depth,
   texture source and alpha test, the levers of a pixel's cost, with the primitives and pixels of each. The switch off,
   every hook below is one test of sGk. */
enum { GK_BLENDS = 3, GK_DEPTHS = 3, GK_TEXS = 7, GK_PASSES = 3, GK_DRAWS = GK_BLENDS * GK_DEPTHS * GK_TEXS * GK_PASSES };
enum { GK_UPLOAD = GK_DRAWS, GK_CLUTROWS, GK_CLUTGPU, GK_RESOLVE, GK_TLOAD, GK_SNAP, GK_DECODE, GK_READBACK, GK_PICTURE,
       GK_WINDOW, GK_EMPTY, GK_N }; /* GK_EMPTY: a span with no work, one per picture (what a span alone measures) */
#define GK_RING 16384
static int sGk;
static struct {
    int want, open;           /* the kind of the GL work now (-1 none); open: 1 its span runs, 2 it found the ring full */
    uint32_t head, tail;      /* the ring's spans issued and read */
    uint32_t pic, readPic;    /* pictures since the pacing VBlank; the one whose spans are being read */
    uint32_t pictures, spans, dropped;
    int pool;                 /* the device's timer queries, one per ring entry */
    uint32_t qpic[GK_RING];
    int16_t kind[GK_RING];
    uint64_t ns[GK_N], pend[GK_N]; /* GPU time of whole pictures read; of the picture being read */
    uint32_t nspan[GK_N];          /* spans issued, from the pacing VBlank on */
    uint64_t prims[GK_DRAWS], px[GK_DRAWS]; /* GL primitives and GS pixels they cover, from the pacing VBlank on */
} *sGkS;                      /* allocated with the switch only */
/* The GL work from here on is of this kind (-1: none); returns the kind before. */
static int gk_set(int kind) {
    int was = sGkS->want;
    if (kind != was) {
        if (sGkS->open == 1) {
            gpu->queryEnd(sGkS->pool, 0);
        }
        sGkS->open = 0;
        sGkS->want = kind;
    }
    return was;
}
/* A GL command of the current kind follows: its span begins if none runs. */
static void gk_go(void) {
    uint32_t i;
    if (sGkS->want < 0 || sGkS->open || !sPaceOn) {
        return;
    }
    if (sGkS->head - sGkS->tail >= GK_RING) {
        sGkS->open = 2;
        sGkS->dropped++;
        return;
    }
    i = sGkS->head++ % GK_RING;
    sGkS->kind[i] = (int16_t)sGkS->want;
    sGkS->qpic[i] = sGkS->pic;
    gpu->queryBegin(sGkS->pool, (int)i);
    sGkS->open = 1;
    sGkS->spans++;
    sGkS->nspan[sGkS->want]++;
}
/* The GL work of a block is of this kind, the caller's again after it (GK_OUT; one per scope). */
#define GK_IN(kind) const int gkPrev_ = sGk ? gk_set(kind) : -1
#define GK_OUT() do { if (sGk) { gk_set(gkPrev_); } } while (0)

/* A batch's class (an index below GK_DRAWS) at its draw: blending (none; one colour output; the two-output program, as
   merged batches use), depth (none, test, written), the texture source of its primitives (none, the texture cache's
   decoded texels, GS memory through a CLUT, GS memory direct colour, a target's snapshot, a texture pack's
   replacement; mixed when they differ) and the alpha test (none, failing pixels discarded, a second pass for them).
   Its primitives and the GS pixels its triangles cover are counted from the pacing VBlank on. st0: the state ring's
   index of the flush's first record. */
static int gk_draw_kind(const Batch *b, uint32_t st0) {
    const Key *k = &b->k;
    int blend = k->blend == 0 ? 0 : (k->prog & PROG_SINGLE) ? 1 : 2, depth = k->zrt < 0 ? 0 : k->dwrite ? 2 : 1;
    int step = k->kind == 0 ? 3 : k->kind == 1 ? 2 : 1, tex = -1, c;
    uint64_t area = 0;
    uint32_t j, n = 0;
    for (j = 0; j + (uint32_t)step <= b->count; j += (uint32_t)step, n++) {
        const GpuVtx *v = &sV[b->first + j];
        const uint32_t *s = sS[v->state - st0];
        uint32_t psm = (s[1] >> 20) & 63;
        int t = !(s[0] & 1) ? 0 : (s[0] >> 31) ? 4 : (s[10] & 1) ? 5 : (s[9] >> 31) ? 1 :
                psm == 0x13 || psm == 0x14 || psm == 0x1B || psm == 0x24 || psm == 0x2C ? 2 : 3;
        tex = tex < 0 || tex == t ? t : 6;
        if (step == 3) { /* twice the triangle's area in 1/256 pixels (12.4 coordinates) */
            int64_t a = (int64_t)(v[1].x - v[0].x) * (v[2].y - v[0].y) - (int64_t)(v[2].x - v[0].x) * (v[1].y - v[0].y);
            area += (uint64_t)(a < 0 ? -a : a);
        }
    }
    c = ((blend * GK_DEPTHS + depth) * GK_TEXS + (tex < 0 ? 0 : tex)) * GK_PASSES + k->pass;
    if (sPaceOn) {
        sGkS->prims[c] += n;
        sGkS->px[c] += area / 512;
    }
    return c;
}

/* The program the next draws run and its parameters (the struct sDrawP / sResolveP ... the code changes in place). */
static const void *sParams;
static uint32_t sParamBytes;
static void use(int prog, const void *params, uint32_t bytes) {
    gpu->program(prog);
    sParams = params;
    sParamBytes = bytes;
}
#define USE(prog, params) use((prog), &(params), sizeof(params))

/* A draw with the state and parameters as they are now. */
static void draw(int topology, uint32_t first, uint32_t count) {
    gpu->state(&sSt);
    gpu->params(sParams, sParamBytes);
    gpu->draw(topology, first, count);
}

/* A rectangle pass of the current program: every rectangle program's parameters start with uRect and uTarget. */
static void rect_pass(void *params, int x0, int y0, int x1, int y1, int tw, int th) {
    int32_t *h = params;
    if (sGk) {
        gk_go();
    }
    h[0] = x0;
    h[1] = y0;
    h[2] = x1;
    h[3] = y1;
    h[4] = tw;
    h[5] = th;
    draw(GPU_TRIANGLE_STRIP, 0, 4);
}

/* The state a batch left behind is not kept: each pass starts from this one (no blend, all channels, no depth). */
static void plain_state(void) {
    static const GpuState plain = GPU_STATE_PLAIN;
    sSt = plain;
}

/* The colour mask (r g b a = bits 0..3). */
static void color_mask(int m) { sSt.cmask = (uint8_t)m; }

static int set_overlaps(const uint32_t *a, const uint32_t *b) {
    int i;
    for (i = 0; i < 16; i++) {
        if (a[i] & b[i]) {
            return 1;
        }
    }
    return 0;
}

/* The bytes of a GS word a format writes (the formats inside the top byte of a 32-bit pixel, 24-bit colour / depth). */
static uint32_t psm_bytes(uint32_t psm) {
    switch (psm) {
    case 0x01: case 0x31: return 0x7;
    case 0x1B: case 0x24: case 0x2C: return 0x8;
    default: return 0xF;
    }
}

static uint32_t page_height(uint32_t psm) {
    uint32_t bits = (uint32_t)Gs_PsmBits(psm);
    return bits >= 24 ? 32 : bits == 4 ? 128 : 64;
}

/* ------------------------------------------------------------------------------------------------ GS memory */

/* Rows y..y + h - 1 (w texels each, packed) of texture t. Old hardware: the GL device sends them through a pixel buffer
   ring (TTT_GL_PBO), so the GPU copies them in order after the draws already queued instead of waiting for them. */
static void tex_rows(GpuTex t, int y, int w, int h, const void *data) {
    if (sGk) {
        gk_go();
    }
    gpu->texUpload(t, 0, y, w, h, data);
}

/* The pages the CPU wrote into the mirror: whole words with a texture upload, some bytes with a staged masked copy. */
static void push(void) {
    uint32_t *vram = Gs_Vram();
    int p = 0, staged = 0;
    GK_IN(GK_UPLOAD);

    while (p < 512) {
        int q;
        uint8_t m = sCpuDirty[p];
        if (m == 0) {
            p++;
            continue;
        }
        for (q = p; q < 512 && sCpuDirty[q] == m; q++) {
        }
        if (m == 0xF) {
            tex_rows(sVramTex, p * 2, 1024, (q - p) * 2, vram + p * 2048);
        } else {
            tex_rows(sStageTex, p * 2, 1024, (q - p) * 2, vram + p * 2048);
            if (!staged) {
                staged = 1;
                gpu->target(sVramTex, 0);
                gpu->viewport(0, 0, 1024, 1024);
                USE(HWP_STAGE, sStageP);
                plain_state();
            }
            color_mask(m);
            rect_pass(&sStageP, 0, p * 2, 1024, q * 2, 1024, 1024);
        }
        sGlStat.pushes++;
        sMirrorGen++;
        memset(sCpuDirty + p, 0, (size_t)(q - p));
        p = q;
    }
    color_mask(0xF);
    if (sBitsPushes != 0) { /* the bits uploads wrote into pages the GPU drew (sCpuBits) */
        gpu->target(sVramTex, 0);
        gpu->viewport(0, 0, 1024, 1024);
        USE(HWP_BITS, sBitsP);
        plain_state();
        for (p = 0; p < 512;) {
            int q;
            if (!sBitsPush[p]) {
                p++;
                continue;
            }
            for (q = p; q < 512 && sBitsPush[q]; q++) {
            }
            tex_rows(sStageTex, p * 2, 1024, (q - p) * 2, vram + p * 2048);
            tex_rows(sBitsTex, p * 2, 1024, (q - p) * 2, sCpuBits + p * 2048);
            sSt.logic = GPU_LOGIC_AND;
            sBitsP.pass = 0;
            rect_pass(&sBitsP, 0, p * 2, 1024, q * 2, 1024, 1024);
            sSt.logic = GPU_LOGIC_OR;
            sBitsP.pass = 1;
            rect_pass(&sBitsP, 0, p * 2, 1024, q * 2, 1024, 1024);
            for (; p < q; p++) {
                sBitsPush[p] = 0;
                if (sGpuNewer[p] == 0) { /* (the upload covered the GPU's bytes after all: the CPU copy is whole) */
                    memset(sCpuBits + p * 2048, 0, 2048 * 4);
                    sBitsAny[p] = 0;
                }
            }
            sGlStat.bitPushes++;
            sMirrorGen++;
        }
        sSt.logic = GPU_LOGIC_OFF;
        sBitsPushes = 0;
    }
    GK_OUT();
}

/* The CPU copy of the pages of `set` gets the bytes `mask` the GPU wrote there. */
static void readback(const uint32_t *set, uint32_t mask) {
    uint32_t *vram = Gs_Vram(), w;
    int any = 0, gkPrev = -1;

    if (sGpuPages == 0) {
        return;
    }
    for (w = 0; w < 16; w++) {
        uint32_t bits = set[w];
        while (bits != 0) {
            int p = (int)(w * 32 + (uint32_t)__builtin_ctz(bits));
            bits &= bits - 1;
            if (!(sGpuNewer[p] & mask)) {
                continue;
            }
            if (!any) {
                any = 1;
                push(); /* the mirror then holds every byte: whole words come back */
                if (sGk) {
                    gkPrev = gk_set(GK_READBACK);
                }
            }
            if (sGk) {
                gk_go();
            }
            gpu->read(sVramTex, 0, p * 2, 1024, 2, vram + p * 2048);
            sGpuNewer[p] = 0;
            sGpuPages--;
            if (sBitsAny[p]) { /* whole on the CPU now (push sent the bits first) */
                memset(sCpuBits + p * 2048, 0, 2048 * 4);
                sBitsAny[p] = 0;
            }
            sPageGen[p] = ++sGenClock;
            sMemGen++;
            sGlStat.readbacks++;
            sRbBy[sCause]++;
        }
    }
    if (sGk && any) {
        gk_set(gkPrev);
    }
}

/* What ended a run of queued primitives (flush's argument, counted in sFlushBy). */
enum { FL_FULL, FL_RESOLVE, FL_TARGET, FL_CLUT, FL_SNAP, FL_PACK, FL_TCRESET, FL_TCREDECODE, FL_UPLOAD, FL_COPY, FL_DISPLAY,
       FL_STATE, FL_N };
static const char *const kFlushWhy[FL_N] = {"full", "resolve", "target", "CLUT rows", "snapshot", "texture pack",
                                             "atlas reset", "texture re-decoded", "upload", "copy", "display", "state"};
static uint32_t sFlushBy[FL_N];
static uint64_t sFlushNs[5]; /* time in flush() from the pacing VBlank on: all of it, its uploads, its draw calls, its
                                 mask changes (set_masks), its grouping (group_pieces) */
/* Old hardware: the window thread's time by kind of work from the pacing VBlank on (host clock, the time of the work
   nested inside each left out: sInner holds the whole time of the timed work so far). */
enum { T_RESOLVE, T_UPLOAD, T_COPY, T_CLUT, T_SHOW, T_N };
static uint64_t sPassNs[T_N], sInner;
static uint32_t sGlCpu0; /* the window thread's CPU time (ms) at the pacing VBlank */
static uint64_t sGlWait0; /* its time waiting for commands then (ns) */
static uint64_t now_ns(void);
/* Those times and flush()'s are counted in stamp()'s ticks (sPassNs, sFlushNs, sInner) and turned into ns for the
   report (stamp_ns) by the ticks and ns that passed since the pacing VBlank (sStamp0, sStampNs0): on x86 the time
   stamp counter, as the C library's monotonic clock reads it, without the call (two per CLUT load, about 10,000 calls
   a VBlank in a fight: 4% of the window thread's time here, more where the clock goes through the system). */
static uint64_t sStamp0, sStampNs0;
static inline uint64_t stamp(void) {
#if defined(__x86_64__) || defined(__i386__)
    return __builtin_ia32_rdtsc();
#else
    return now_ns();
#endif
}
static uint64_t stamp_ns(uint64_t t) {
    uint64_t dn = now_ns() - sStampNs0, dt = stamp() - sStamp0;
    while (dn >= (1ull << 31) || dt >= (1ull << 31)) { /* (t % dt * dn stays within 64 bits) */
        dn >>= 1;
        dt >>= 1;
    }
    return dt == 0 ? t : t / dt * dn + t % dt * dn / dt;
}
#define TIMED(cat, call) do { \
        uint64_t t0_ = stamp(), i0_ = sInner, e_; \
        call; \
        e_ = stamp() - t0_; \
        if (sPaceOn) { sPassNs[cat] += e_ - (sInner - i0_); } \
        sInner = i0_ + e_; \
    } while (0)
static void flush(int why);
static void rt_drop(int i);

/* Writes target i back into GS memory (the mirror) if it was drawn since its last resolve. */
static void resolve_pass(int i);
static void resolve(int i) {
    if (sRt[i].dirty) {
        TIMED(T_RESOLVE, resolve_pass(i));
    }
}

static void resolve_pass(int i) {
    Rt *r = &sRt[i];
    uint32_t ph = page_height(r->psm), p0, pages, p;

    if (!r->dirty) {
        return;
    }
    flush(FL_RESOLVE);
    push();
    GK_IN(GK_RESOLVE);
    r->dirty = 0;
    /* the page rows drawn since the last resolve */
    p0 = (r->bp >> 5) + (uint32_t)r->dy0 / ph * r->bw;
    pages = ((uint32_t)r->dy1 / ph - (uint32_t)r->dy0 / ph + 1) * r->bw;
    if (p0 + pages > 512) {
        pages = 512 - p0;
    }
    gpu->target(sVramTex, 0);
    gpu->viewport(0, 0, 1024, 1024);
    USE(HWP_RESOLVE, sResolveP);
    plain_state();
    color_mask(r->bytes == 0xF ? 0xF : 0x7);
    gpu->bindTex(U_SRC, r->tex);
    sResolveP.buf[0] = r->bp;
    sResolveP.buf[1] = r->bw;
    sResolveP.buf[2] = r->psm;
    sResolveP.buf[3] = (uint32_t)r->depth;
    sResolveP.sM[0] = sScale;
    sResolveP.sM[1] = r->m;
    rect_pass(&sResolveP, 0, (int)p0 * 2, 1024, (int)(p0 + pages) * 2, 1024, 1024);
    GK_OUT();
    color_mask(0xF);
    for (p = p0; p < p0 + pages; p++) {
        sGpuPages += sGpuNewer[p] == 0;
        sGpuNewer[p] |= (uint8_t)r->bytes;
        sPageGen[p] = ++sGenClock;
        sPageDrawn[p] |= (uint8_t)r->bytes;
        if (sBitsAny[p] & r->bytes) { /* the resolve wrote those bytes of every word of the page: the CPU copy's are stale */
            uint32_t k, keep = (r->bytes & 1 ? 0 : 0xFFu) | (r->bytes & 2 ? 0 : 0xFF00u) | (r->bytes & 4 ? 0 : 0xFF0000u) |
                               (r->bytes & 8 ? 0 : 0xFF000000u);
            for (k = 0; k < 2048; k++) {
                sCpuBits[p * 2048 + k] &= keep;
            }
            sBitsAny[p] &= (uint8_t)~r->bytes;
        }
    }
    sGlStat.resolves++;
    sResBy[sCause]++;
    sMirrorGen++;
}

/* Whether target i drew pages of `set` (bytes `mask`) since its last resolve. */
static int drew_over(int i, const uint32_t *set, uint32_t mask) {
    Rt *r = &sRt[i];
    if (!r->used || !r->dirty || !(r->bytes & mask) || !set_overlaps(r->pages, set)) {
        return 0;
    }
    if (!r->dpValid) {
        memset(r->dpages, 0, sizeof r->dpages);
        Gs_PagesOf(r->dpages, r->bp, r->bw, r->psm, 0, r->bw * 64 - 1, (uint32_t)r->dy0, (uint32_t)r->dy1);
        r->dpValid = 1;
    }
    return set_overlaps(r->dpages, set);
}

/* The pages of the targets drawn since their last resolve, or more (made again only when a target became dirty: those
   resolved or dropped since stay in): a set that misses them has no page drew_over() finds. */
static const uint32_t *dirty_any(void) {
    if (sDirtyEpoch != sCheckedEpoch || !sChecked) { /* the targets drew elsewhere since: the union of their pages */
        int i, w;
        memset(sDirtyAny, 0, sizeof sDirtyAny);
        for (i = 0; i < MAX_RT; i++) {
            if (sRt[i].used && sRt[i].dirty) {
                for (w = 0; w < 16; w++) {
                    sDirtyAny[w] |= sRt[i].pages[w];
                }
            }
        }
        sCheckedEpoch = sDirtyEpoch;
        sChecked = 1;
        sDirtyAnyGen++;
    }
    return sDirtyAny;
}

/* Resolves every target that drew pages of `set` with bytes `mask`. */
static void resolve_over(const uint32_t *set, uint32_t mask) {
    int i;
    if (!set_overlaps(dirty_any(), set)) { /* (a CLUT load each batch: most often none) */
        return;
    }
    for (i = 0; i < MAX_RT; i++) {
        if (drew_over(i, set, mask)) {
            resolve(i);
        }
    }
}

/* Loads rows y0..y1 - 1 of target i from GS memory. */
static void rt_load(int i, uint32_t y0, uint32_t y1) {
    Rt *r = &sRt[i];
    flush(FL_TARGET);
    push();
    GK_IN(GK_TLOAD);
    gpu->target(r->depth ? 0 : r->tex, r->depth ? r->tex : 0);
    gpu->viewport(0, 0, r->tw, r->th);
    USE(HWP_LOAD, sLoadP);
    plain_state();
    sLoadP.sM[0] = sScale;
    sLoadP.sM[1] = r->m;
    sLoadP.buf[0] = r->bp;
    sLoadP.buf[1] = r->bw;
    sLoadP.buf[2] = r->psm;
    sLoadP.buf[3] = 0;
    if (r->depth) {
        uint32_t bits = (uint32_t)Gs_PsmBits(r->psm);
        sSt.ztest = 1;
        sSt.zfunc = GPU_Z_ALWAYS;
        sSt.zwrite = 1;
        sLoadP.buf[3] = bits == 32 ? 32u : bits == 24 ? 24u : 16u;
    }
    rect_pass(&sLoadP, 0, (int)y0 * sScale, r->tw, (int)y1 * sScale, r->tw, r->th);
    GK_OUT();
    plain_state();
    sGlStat.loads++;
    sLastZ.valid = 0;
}

static void rt_drop(int i) {
    if (!sRt[i].used) {
        return;
    }
    sRtGen++;
    sLastZ.valid = 0;
    resolve(i);
    flush(FL_TARGET);
    gpu->texDestroy(sRt[i].tex); /* (and the device's framebuffers of it) */
    gpu->texDestroy(sRt[i].snap);
    if (sCopyPend == i) {
        sCopyPend = -1;
    }
    memset(&sRt[i], 0, sizeof sRt[i]);
    sTexPages.valid = 0;
}

/* Drops every target but `keep` over the pages of `set` with bytes in `mask` (resolved first). */
static void drop_over(const uint32_t *set, uint32_t mask, int keep) {
    int i;
    for (i = 0; i < MAX_RT; i++) {
        if (i != keep && sRt[i].used && (sRt[i].bytes & mask) && set_overlaps(sRt[i].pages, set)) {
            rt_drop(i);
        }
    }
}

/* rt_get's last answer per kind (colour, depth) for the same arguments: a target is the only one of its buffer (one is
   made only when none matches), so while that one is still there with as many rows, rt_find finds it. */
typedef struct { uint32_t bp, bw, psm, rows, need; int i; } RtLast;
static RtLast sRtLast[2] = {{0, 0, 0, 0, 0, -1}, {0, 0, 0, 0, 0, -1}};
static int rt_find(int depth, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t rows);

/* The target for buffer (bp, bw, psm) with at least `rows` rows (created, grown and loaded as needed). */
static inline int rt_get(int depth, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t rows) {
    int j = sRtLast[depth].i;
    if (j >= 0 && sRtLast[depth].bp == bp && sRtLast[depth].bw == bw && sRtLast[depth].psm == psm && sRtLast[depth].rows == rows) {
        const Rt *r = &sRt[j];
        if (r->used && r->depth == depth && r->bp == bp && r->bw == (bw == 0 ? 1 : bw) && r->psm == psm &&
            sRtLast[depth].need <= r->rows) {
            return j;
        }
    }
    return rt_find(depth, bp, bw, psm, rows);
}

static __attribute__((noinline)) int rt_find(int depth, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t rows) {
    RtLast *last = sRtLast;
    uint32_t ph, set[16];
    int i, slot = -1;

    sRtGen++;
    last[depth].bp = bp;
    last[depth].bw = bw;
    last[depth].psm = psm;
    last[depth].rows = rows;
    last[depth].i = -1;
    ph = page_height(psm);
    if (bw == 0) {
        bw = 1;
    }
    rows = (rows + ph - 1) / ph * ph;
    if (rows > RT_ROWS) {
        rows = RT_ROWS;
    }
    for (i = 0; i < MAX_RT; i++) {
        Rt *r = &sRt[i];
        if (r->used && r->depth == depth && r->bp == bp && r->bw == bw && r->psm == psm) {
            if (rows <= r->rows) {
                last[depth].need = rows;
                last[depth].i = i;
                return i;
            }
            /* grow: the texture is as high as the rows (T37: scaled targets), so the target is written back and
               made again, loaded from GS memory */
            rt_drop(i);
            break;
        }
    }
    memset(set, 0, sizeof set);
    Gs_PagesOf(set, bp, bw, psm, 0, bw * 64 - 1, 0, rows - 1);
    drop_over(set, 0xF, -1);
    for (i = 0; i < MAX_RT && slot < 0; i++) {
        if (!sRt[i].used) {
            slot = i;
        }
    }
    if (slot < 0) { /* full: the first one goes */
        rt_drop(0);
        slot = 0;
    }
    flush(FL_TARGET);
    {
        Rt *r = &sRt[slot];
        memset(r, 0, sizeof *r);
        r->used = 1;
        r->depth = depth;
        r->bp = bp;
        r->bw = bw;
        r->psm = psm;
        r->rows = rows;
        r->bytes = psm_bytes(psm);
        r->w = (int)bw * 64;
        r->m = r->w == 640 ? sMarg : 0;
        r->tw = (r->w + 2 * r->m) * sScale;
        r->th = (int)rows * sScale;
        memcpy(r->pages, set, sizeof set);
        r->tex = gpu->texCreate(depth ? GPU_DEPTH32F : GPU_RGBA16F, r->tw, r->th, NULL);
        rt_load(slot, 0, rows);
    }
    sGlStat.rts++;
    last[depth].need = rows;
    last[depth].i = slot;
    return slot;
}

/* ------------------------------------------------------------------------------------------------ draws */

/* b: the equation (Key.blend, bits 0-3) and the destination's weight (bits 4-6: 0 the shader's second output, then
   0, 1, As, 1 - As from the source alpha). */
static void blend_state(int b) {
    static const uint8_t kDst[5] = {GPU_F_SRC1_ALPHA, GPU_F_ZERO, GPU_F_ONE, GPU_F_SRC_ALPHA, GPU_F_ONE_MINUS_SRC_ALPHA};
    int e = b & 15;
    sSt.blend = e != 0;
    if (e == 0) {
        return;
    }
    if (e == 4) {
        sSt.eq = GPU_EQ_ADD;
        sSt.src = GPU_F_ZERO;
        sSt.dst = GPU_F_ZERO;
        sSt.srcA = GPU_F_ONE;
        sSt.dstA = GPU_F_ZERO;
        return;
    }
    sSt.eq = e == 1 ? GPU_EQ_ADD : e == 2 ? GPU_EQ_SUB : GPU_EQ_REV_SUB;
    sSt.src = GPU_F_ONE;
    sSt.dst = kDst[(b >> 4) & 7];
    sSt.srcA = GPU_F_ONE;
    sSt.dstA = GPU_F_ZERO;
}

/* The colour and depth masks (the device sends what changed). */
static void set_masks(int cmask, int dwrite, int *curC, int *curD) {
    sSt.cmask = (uint8_t)cmask;
    sSt.zwrite = dwrite != 0;
    *curC = cmask;
    *curD = dwrite != 0;
}

static void ring_write(GpuBuf b, int fresh, size_t at, size_t bytes, const void *data);

/* A CLUT row as the shaders take it (pal.glsl): | 0x8000 when its entries are in sPalTex (made on the GPU, or every
   row without sPalBuf), else in sPalBuf. */
static uint32_t pal_key(int row) {
    return (uint32_t)row | (!sPalBufOn || sPalGpu[row & (PAL_ROWS - 1)] ? 0x8000u : 0u);
}

/* The CLUT rows made on the CPU since the last upload. */
static void pal_upload(void) {
    if (sPalNext > sPalUp) {
        GK_IN(GK_CLUTROWS);
        if (sPalBufOn) {
            int fresh = sPalBufEpoch != sPalEpoch;
            sPalBufEpoch = sPalEpoch;
            ring_write(sPalBuf, fresh, (size_t)sPalUp * 1024, (size_t)(sPalNext - sPalUp) * 1024, sPal[sPalUp]);
        } else {
            tex_rows(sPalTex, (int)sPalUp, 256, (int)(sPalNext - sPalUp), sPal[sPalUp]);
        }
        sPalUp = sPalNext;
        GK_OUT();
    }
}

/* The halves of the CLUT buffer that a load or a read with these fields writes / reads (gs_core.c's clut_fill /
   clut_read): bits of out[16]. */
static void clut_halves(uint32_t cpsm, uint32_t csa, uint32_t n, uint32_t out[16]) {
    int c32 = cpsm == 0 || cpsm == 1;
    memset(out, 0, 16 * sizeof *out);
    if (n == 256) { /* entries 0..255: every half (32 bits), the low 256 (16 bits) */
        memset(out, 0xFF, (c32 ? 16 : 8) * sizeof *out);
    } else { /* 16 entries from CSA: half a word of the set (and the same 256 halves on, 32 bits) */
        uint32_t e = c32 ? (csa * 16) & 255 : (csa * 16) & 511;
        out[e >> 5] |= 0xFFFFu << (e & 31);
        if (c32) {
            out[(e + 256) >> 5] |= 0xFFFFu << (e & 31);
        }
    }
}

/* The CLUT programs' parameters for the current buffer (cpu: 64 uvec4, unk: 4 uvec4, row). */
static void clut_params(uint32_t *cpu, uint32_t *unk, int32_t *row) {
    uint32_t i;
    clut_sync();
    for (i = 0; i < 256; i++) {
        cpu[i] = (uint32_t)sClut[i * 2] | (uint32_t)sClut[i * 2 + 1] << 16;
    }
    memcpy(unk, sClutUnk, sizeof sClutUnk);
    gpu->bindTex(U_CLUT, sClutTex[sClutGpu & 1]);
    *row = sClutUnkAny ? (int32_t)((sClutGpu >> 1) % CLUT_ROWS) : -1;
}

/* Writes `bytes` bytes at `at` of buffer b; `fresh`: the ring wrapped (new storage). */
static void ring_write(GpuBuf b, int fresh, size_t at, size_t bytes, const void *data) {
    void *p = gpu->bufMap(b, at, bytes, fresh);
    memcpy(p, data, bytes);
    gpu->bufUnmap(b);
}

/* Old hardware (TTT_GS_MERGE, on by default): neighbouring batches that differ only in an adding blend's destination
   weight (no blending, or 0 / 1 / As / 1 - As read by GL, or the shader's second output) become one batch through the
   shader's second output (blend 1, no SINGLE): the fighters' opaque, As and add passes alternate on every strip, a
   draw call each, which costs a weak driver more than the two-output program's slower pixels. The same weights, the
   same order: the same pixels. */
static int sMerge = -1;
static uint32_t sMerged, sSwitch[2]; /* draw program and blend changes between batches */

static int mergeable(const Key *k) {
    return k->pass != 2 && (k->blend == 0 || (k->blend & 15) == 1);
}

static void merge_batches(void) {
    uint32_t i, n = 0;
    if (sMerge < 0) {
        const char *e = getenv("TTT_GS_MERGE");
        sMerge = e == NULL || strcmp(e, "0") != 0;
    }
    for (i = 0; i < sNb; i++) {
        Batch *a = n ? &sB[n - 1] : NULL, *b = &sB[i];
        if (!b->count) {
            continue; /* wholly clipped: keep the batch boundary until the two-pass order is fixed */
        }
        /* Removing a second pass can otherwise promote long runs of neighbours to the slower two-output program. */
        if (sMerge && a && !a->keepBlend && !b->keepBlend && mergeable(&a->k) && mergeable(&b->k) &&
            a->first + a->count == b->first) {
            Key x = a->k, y = b->k;
            x.blend = y.blend = 1;
            x.prog &= ~PROG_SINGLE;
            y.prog &= ~PROG_SINGLE;
            if (key_eq(&x, &y)) {
                a->k = x;
                a->count += b->count;
                sMerged++;
                continue;
            }
        }
        sB[n++] = *b;
    }
    sNb = n;
}

/* Old hardware (TTT_GS_GROUP, on by default; issues 11, 12): some stages draw one material in passes over many small
   pieces. Ogre's and Hwoarang's draw each piece of 3-20 triangles opaque, then Cd * As, then Cs * As + Cd, all
   alpha-tested in two passes: three batches a piece, some 1700 pieces and 10000 draw calls a VBlank, each one costly
   on a weak driver (the depth mask switched for each). Batches that repeat in a cycle of keys (a piece: 2 to
   GROUP_PERIOD batches) are drawn key by key over a group of pieces instead, when no two pieces of the group cover a
   pixel in common (their triangles, tris_apart): each pixel then gets the same writes in the same order, so the same
   picture. Only triangles from GS memory (no snapshot): draw calls then meet only through the target's pixels. */
#define GROUP_PIECES 16 /* pieces in a group at most */
#define GROUP_TRIS 64   /* a piece's triangles at most (more: not grouped) */
#define GROUP_PERIOD 4  /* batches in a piece at most */
static int sGroupOn = -1;
static uint32_t sGroups, sGroupPieces, sGroupMet; /* groups made, the pieces in them, groups ended by a piece meeting */
static uint32_t sGroupJoined; /* batches fewer for the groups: n pieces of `per` batches drawn as `per` */
/* A piece's triangle: its box and, once needed (ready), its edges (12.4), each as n . p + c, positive inside (deg: no
   inside). */
typedef struct GTri {
    int32_t x[3], y[3], x0, x1, y0, y1;
    int ready, deg;
    int64_t nx[3], ny[3], c[3];
} GTri;
static GTri sGrTri[GROUP_PIECES][GROUP_TRIS];
/* The queued vertices in the order the batches draw them after group_pieces (sNseg 0: as queued): runs of sV, put
   together into the GPU's buffer by the upload itself (ring_gather) rather than moved within sV first. */
static struct { uint32_t src, n; } sSeg[MAX_BATCHES];
static uint32_t sNseg;

static void seg_add(uint32_t src, uint32_t n) {
    if (sNseg > 0 && sSeg[sNseg - 1].src + sSeg[sNseg - 1].n == src) {
        sSeg[sNseg - 1].n += n;
        return;
    }
    sSeg[sNseg].src = src;
    sSeg[sNseg++].n = n;
}
static struct { int n, x0, x1, y0, y1; } sGrPiece[GROUP_PIECES];

static int groupable(const Batch *b) {
    return b->k.kind == 0 && b->k.src < 0 && b->count % 3 == 0;
}

/* Whether batches a and b have the same vertex positions. */
static int same_xy(const Batch *a, const Batch *b) {
    uint32_t i;
    if (a->count != b->count) {
        return 0;
    }
    for (i = 0; i < a->count; i++) {
        uint64_t u, v; /* x and y */
        memcpy(&u, &sV[a->first + i].x, 8);
        memcpy(&v, &sV[b->first + i].x, 8);
        if (u != v) {
            return 0;
        }
    }
    return 1;
}

/* The triangles of the piece of batches b0 .. b0 + per - 1 into sGrTri[m], sGrPiece[m] (0: too many). */
static int piece_shapes(uint32_t b0, uint32_t per, int m) {
    uint32_t j, i;
    int n = 0, x0 = INT32_MAX, x1 = INT32_MIN, y0 = INT32_MAX, y1 = INT32_MIN;
    for (j = 0; j < per; j++) {
        const Batch *b = &sB[b0 + j];
        if (j != 0 && same_xy(&sB[b0], b)) {
            continue;
        }
        if (n + (int)(b->count / 3) > GROUP_TRIS) {
            return 0;
        }
        for (i = 0; i < b->count; i += 3) {
            GTri *t = &sGrTri[m][n++];
            const GpuVtx *o = &sV[b->first + i];
            int e;
            t->ready = 0;
            for (e = 0; e < 3; e++) {
                t->x[e] = o[e].x, t->y[e] = o[e].y;
            }
            t->x0 = t->x[0] < t->x[1] ? t->x[0] : t->x[1];
            t->x0 = t->x[2] < t->x0 ? t->x[2] : t->x0;
            t->x1 = t->x[0] > t->x[1] ? t->x[0] : t->x[1];
            t->x1 = t->x[2] > t->x1 ? t->x[2] : t->x1;
            t->y0 = t->y[0] < t->y[1] ? t->y[0] : t->y[1];
            t->y0 = t->y[2] < t->y0 ? t->y[2] : t->y0;
            t->y1 = t->y[0] > t->y[1] ? t->y[0] : t->y[1];
            t->y1 = t->y[2] > t->y1 ? t->y[2] : t->y1;
            x0 = t->x0 < x0 ? t->x0 : x0, x1 = t->x1 > x1 ? t->x1 : x1;
            y0 = t->y0 < y0 ? t->y0 : y0, y1 = t->y1 > y1 ? t->y1 : y1;
        }
    }
    sGrPiece[m].n = n, sGrPiece[m].x0 = x0, sGrPiece[m].x1 = x1, sGrPiece[m].y0 = y0, sGrPiece[m].y1 = y1;
    return n > 0;
}

static void tri_edges(GTri *t) {
    int e;
    t->deg = 0;
    for (e = 0; e < 3; e++) {
        int p = e, q = e == 2 ? 0 : e + 1, r = e == 0 ? 2 : e - 1;
        int64_t nx = -(int64_t)(t->y[q] - t->y[p]), ny = (int64_t)(t->x[q] - t->x[p]);
        int64_t c = -(nx * t->x[p] + ny * t->y[p]), side = nx * t->x[r] + ny * t->y[r] + c;
        if (side < 0) {
            nx = -nx, ny = -ny, c = -c;
        }
        t->deg |= side == 0;
        t->nx[e] = nx, t->ny[e] = ny, t->c[e] = c;
    }
    t->ready = 1;
}

/* Whether GL samples a pixel at (x, y) (12.4): the vertex shader puts GS pixel (x, y) at the centre of GL's, sScale GL
   pixels a GS pixel. */
static int pixel_centre(int32_t x, int32_t y) {
    return ((x * sScale) & 15) == 0 && ((y * sScale) & 15) == 0;
}

/* Whether edge e of triangle a has all of b on its outer side: strictly; or along that same edge (both triangles have
   its two vertices: GL draws the pixels of a shared edge once); or but for one vertex of b on its line that is no
   pixel's centre (the two then share only that point, so no pixel). */
static int tri_out(const GTri *a, int e, const GTri *b) {
    int v, on = 0, ends = 0, last = 0;
    int p = e, q = e == 2 ? 0 : e + 1;
    for (v = 0; v < 3; v++) {
        int64_t t = a->nx[e] * b->x[v] + a->ny[e] * b->y[v] + a->c[e];
        if (t > 0) {
            return 0;
        }
        if (t == 0) {
            on++;
            last = v;
            ends += (b->x[v] == a->x[p] && b->y[v] == a->y[p]) || (b->x[v] == a->x[q] && b->y[v] == a->y[q]);
        }
    }
    return on == 0 || (on == 2 && ends == 2) || (on == 1 && !pixel_centre(b->x[last], b->y[last]));
}

/* Whether triangles a and b cover no pixel in common (conservative). */
static int tris_apart(GTri *a, GTri *b) {
    int e;
    if (a->x1 < b->x0 || b->x1 < a->x0 || a->y1 < b->y0 || b->y1 < a->y0) {
        return 1;
    }
    if (!a->ready) {
        tri_edges(a);
    }
    if (!b->ready) {
        tri_edges(b);
    }
    if (a->deg || b->deg) {
        return 0;
    }
    for (e = 0; e < 3; e++) {
        if (tri_out(a, e, b) || tri_out(b, e, a)) {
            return 1;
        }
    }
    return 0;
}

/* Whether piece m covers no pixel of pieces 0 .. m - 1. */
static int piece_apart(int m) {
    int o, a, b;
    for (o = 0; o < m; o++) {
        if (sGrPiece[m].x1 < sGrPiece[o].x0 || sGrPiece[o].x1 < sGrPiece[m].x0 || sGrPiece[m].y1 < sGrPiece[o].y0 ||
            sGrPiece[o].y1 < sGrPiece[m].y0) {
            continue;
        }
        for (a = 0; a < sGrPiece[m].n; a++) {
            GTri *t = &sGrTri[m][a];
            if (t->x1 < sGrPiece[o].x0 || sGrPiece[o].x1 < t->x0 || t->y1 < sGrPiece[o].y0 || sGrPiece[o].y1 < t->y0) {
                continue;
            }
            for (b = 0; b < sGrPiece[o].n; b++) {
                if (!tris_apart(t, &sGrTri[o][b])) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

/* The batches' cycle length at batch i (0: none). */
static uint32_t cycle_at(uint32_t i) {
    uint32_t per, j;
    for (per = 2; per <= GROUP_PERIOD && i + 2 * per <= sNb; per++) {
        for (j = 0; j < per; j++) {
            if (!groupable(&sB[i + j]) || !key_eq(&sB[i + j].k, &sB[i + per + j].k)) {
                break;
            }
        }
        if (j == per) {
            return per;
        }
    }
    return 0;
}

static void group_pieces(void) {
    uint32_t i = 0, w = 0, groups0 = sGroups;
    if (sGroupOn < 0) {
        const char *e = getenv("TTT_GS_GROUP");
        sGroupOn = e == NULL || strcmp(e, "0") != 0;
    }
    if (!sGroupOn || sNb < 4) {
        return;
    }
    sNseg = 0;
    while (i < sNb) {
        uint32_t per = cycle_at(i), n = 0, j, m;
        if (per != 0 && piece_shapes(i, per, 0)) {
            for (n = 1; n < GROUP_PIECES && i + (n + 1) * per <= sNb; n++) {
                uint32_t b0 = i + n * per;
                for (j = 0; j < per && key_eq(&sB[b0 + j].k, &sB[i + j].k); j++) {
                }
                if (j < per || !piece_shapes(b0, per, (int)n)) {
                    break;
                }
                if (!piece_apart((int)n)) {
                    sGroupMet++;
                    break;
                }
            }
        }
        if (n < 2) {
            seg_add(sB[i].first, sB[i].count);
            sB[w++] = sB[i++];
            continue;
        }
        { /* the group's vertices key by key, then its batches. With TTT_GL_TIMER=2 (gk_draw_kind reads the batches'
             vertices in sV) they are moved there: put together after the queued ones (at most GROUP_PIECES *
             GROUP_PERIOD * GROUP_TRIS * 3), then back. */
            uint32_t start = sB[i].first, at = 0, end = sB[i + n * per - 1].first + sB[i + n * per - 1].count;
            GpuVtx *tmp = &sV[sNv];
            Batch nb[GROUP_PERIOD];
            for (m = 0; m + 1 < n * per && sB[i + m].first + sB[i + m].count == sB[i + m + 1].first; m++) {
            }
            if (m + 1 < n * per || (sGk && sNv + (end - start) > MAX_VERTS)) {
                seg_add(sB[i].first, sB[i].count);
                sB[w++] = sB[i++]; /* not one run of vertices (not expected), or no room: not grouped */
                continue;
            }
            for (j = 0; j < per; j++) {
                nb[j] = sB[i + j];
                nb[j].first = start + at;
                nb[j].count = 0;
                for (m = 0; m < n; m++) {
                    const Batch *b = &sB[i + m * per + j];
                    if (sGk) {
                        memcpy(&tmp[at], &sV[b->first], b->count * sizeof *sV);
                    } else {
                        seg_add(b->first, b->count);
                    }
                    at += b->count;
                    nb[j].count += b->count;
                    nb[j].disjoint &= b->disjoint;
                }
            }
            if (sGk) {
                memcpy(&sV[start], tmp, at * sizeof *sV);
            }
            for (j = 0; j < per; j++) {
                sB[w++] = nb[j];
            }
            sGroups++;
            sGroupPieces += n;
            sGroupJoined += (n - 1) * per;
            i += n * per;
        }
    }
    sNb = w;
    if (sGk || sGroups == groups0) {
        sNseg = 0; /* (in place, or as queued) */
    }
}

/* ring_write of the queued vertices in sSeg's order. */
static void ring_gather(int fresh, size_t at, size_t bytes) {
    char *p = gpu->bufMap(sVbo, at, bytes, fresh);
    uint32_t i;
    for (i = 0; i < sNseg; i++) {
        size_t n = (size_t)sSeg[i].n * sizeof *sV;
        memcpy(p, &sV[sSeg[i].src], n);
        p += n;
    }
    gpu->bufUnmap(sVbo);
}

/* Carries out the queued primitives: their vertices and state records go to the GPU in one upload, then one draw call
   per batch (two with an alpha test that writes on failure), setting only the GL state that changes between them. */
#define FL_TIMED(n, x) do { if (sPaceOn) { uint64_t a_ = stamp(); x; sFlushNs[n] += stamp() - a_; } else { x; } } while (0)
static void flush(int why) {
    uint64_t t0, t1;
    uint32_t i;
    int curRt = -1, curZ = -1, curBlend = -1, curPass = -1, curCmask = -1, curDmask = -1, curSrc = -1, curProg = -1;
    GpuTex curRepl = 0;
    HwDrawP *u = &sDrawP[0];
    uint32_t st0 = sStBase; /* the state records' place in their ring (TTT_GL_TIMER=2: gk_draw_kind) */
    int gkPrev = -1;

    if (sNb == 0) {
        return;
    }
    sClippedVerts = 0;
    sFlushes++;
    sFlushBy[why]++;
    t0 = stamp();
    if (sGk) {
        gkPrev = gk_set(-1);
    }
    push();
    pal_upload();
    if (sNv == 0) {
        /* Even a fully clipped window ends the texture cache's read interval and releases the state records. */
        sNb = sNs = 0;
        if (sGk) {
            gk_set(gkPrev);
        }
        return;
    }
    merge_batches();
    FL_TIMED(4, group_pieces());
    /* Both go after what earlier flushes wrote, unsynchronised (the GPU still reads those parts, never these); a ring
       that wraps gets new storage (the driver keeps the old one until the GPU is done with it). Giving the buffers new
       storage at every flush cost the driver fresh pages each time (T30 batch 4: 700 page faults per fight VBlank). */
    ring_write(sStateBuf, sStBase == 0, (size_t)sStBase * 48, (size_t)sNs * 48, sS);
    sStBase += sNs;
    if (sStBase + MAX_STATES > sStRing) {
        sStBase = 0; /* prim() numbers the next records from there */
    }
    if (sVbBase + sNv > VB_RING) {
        sVbBase = 0;
    }
    if (sNseg > 0) {
        ring_gather(sVbBase == 0, (size_t)sVbBase * sizeof(GpuVtx), (size_t)sNv * sizeof(GpuVtx));
        sNseg = 0;
    } else {
        ring_write(sVbo, sVbBase == 0, (size_t)sVbBase * sizeof(GpuVtx), (size_t)sNv * sizeof(GpuVtx), sV);
    }
    t1 = stamp();
    for (i = 0; i < sNb; i++) {
        const Key *k = &sB[i].k;
        int mode = k->kind == 0 ? GPU_TRIANGLES : k->kind == 1 ? GPU_LINES : GPU_POINTS, zbits = 0;
        if (sGk) { /* the batch's state changes and draws are its class's span */
            gk_set(gk_draw_kind(&sB[i], st0));
            gk_go();
        }
        gpu->target(sRt[k->rt].tex, k->zrt >= 0 ? sRt[k->zrt].tex : 0);
        if (k->src != curSrc && k->src >= 0) {
            gpu->bindTex(U_SNAP, sRt[k->src].snap);
            curSrc = k->src;
        }
        if (k->repl != curRepl && k->repl != 0) {
            gpu->bindTex(U_REPL, k->repl);
            curRepl = k->repl;
        }
        if (sTcCheck) { /* TTT_GS_TEXCHECK: the pixels whose texels differ from GS memory's (counted, nothing drawn), by
                           the full program whatever the batch's */
            const Rt *r = &sRt[k->rt];
            HwDrawP *c = &sDrawP[0];
            USE(HWP_DRAW0, sDrawP[0]);
            c->scale = sScale;
            gpu->viewport(0, 0, r->tw, r->th);
            c->size[0] = r->w + 2 * r->m;
            c->size[1] = (int32_t)r->rows;
            c->marg = r->m;
            c->zBits = 0;
            sSt.cmask = 0;
            sSt.zwrite = 0;
            sSt.ztest = 0;
            c->pass = 3;
            gpu->samplesBegin();
            draw(mode, sVbBase + sB[i].first, sB[i].count);
            sTcStat.checked++;
            sTcStat.differing += gpu->samplesEnd();
            curCmask = curDmask = curZ = curPass = curProg = -1;
        }
        if (k->prog != curProg) { /* the parameters are the program's: all of them again */
            curProg = k->prog;
            u = &sDrawP[curProg];
            USE(kDrawProg[curProg], sDrawP[curProg]);
            u->scale = sScale;
            sSwitch[0]++;
            curRt = curZ = curPass = -1;
        }
        if (k->rt != curRt) {
            const Rt *r = &sRt[k->rt];
            curRt = k->rt;
            gpu->viewport(0, 0, r->tw, r->th);
            u->size[0] = r->w + 2 * r->m;
            u->size[1] = (int32_t)r->rows;
            u->marg = r->m;
        }
        if (k->zrt >= 0) {
            uint32_t bits = (uint32_t)Gs_PsmBits(sRt[k->zrt].psm);
            zbits = bits == 32 ? 32 : bits == 24 ? 24 : 16;
        }
        if (zbits != curZ) {
            u->zBits = zbits;
            u->zMax = zbits == 32 ? 0xFFFFFFFFu : zbits == 24 ? 0xFFFFFFu : 0xFFFFu;
            sSt.ztest = zbits != 0;
            curZ = zbits;
        }
        if (zbits != 0) {
            sSt.zfunc = (uint8_t)(k->dfunc - 1);
        }
        if (k->blend != curBlend) {
            blend_state(k->blend);
            curBlend = k->blend;
            sSwitch[1]++;
        }
        if (k->pass == 2 && sB[i].disjoint && k->fmask == curCmask && (k->fdwrite != 0) == curDmask) {
            /* A pixel of the batch's primitives either passes or fails, and they cover different pixels: either order
               draws the same, and starting with the failing ones when the masks already are theirs saves two mask
               changes. Switching depth writes for every batch (an alpha-tested stage) stalls the GPU at 4x. */
            u->pass = 2;
            FL_TIMED(2, draw(mode, sVbBase + sB[i].first, sB[i].count));
            FL_TIMED(3, set_masks(k->cmask, k->dwrite, &curCmask, &curDmask));
            u->pass = 1;
            curPass = 1;
            FL_TIMED(2, draw(mode, sVbBase + sB[i].first, sB[i].count));
            sGlStat.draws += 2;
            continue;
        }
        FL_TIMED(3, set_masks(k->cmask, k->dwrite, &curCmask, &curDmask));
        if ((k->pass != 0) != curPass) {
            curPass = k->pass != 0;
            u->pass = curPass;
        }
        FL_TIMED(2, draw(mode, sVbBase + sB[i].first, sB[i].count));
        sGlStat.draws++;
        if (k->pass == 2) { /* the failing pixels: usually only the depth mask changes (FB_ONLY) */
            FL_TIMED(3, set_masks(k->fmask, k->fdwrite, &curCmask, &curDmask));
            u->pass = 2;
            curPass = 2;
            FL_TIMED(2, draw(mode, sVbBase + sB[i].first, sB[i].count));
            sGlStat.draws++;
        }
    }
    sVbBase += sNv;
    plain_state();
    if (sGk) {
        gk_set(gkPrev);
    }
    {
        uint64_t e = stamp() - t0;
        sInner += e;
        if (sPaceOn) {
            sFlushNs[0] += e;
            sFlushNs[1] += t1 - t0;
        }
    }
    sGlStat.batches += sNb;
    sNv = 0;
    sNs = 0;
    sNb = 0;
}

/* TTT_GS_PALCHECK=1 (T15): each row pal_row finds by its CLUT entries is also looked for by its colours, as before
   that shortcut (Gs_Palette and the comparison with the cached rows); `other` counts those where the colours give
   another row or none (never, if the shortcut is exact). Report line `ttt: gl: CLUT rows:`. */
static int sPalCheck;
static uint32_t sPalByRaw, sPalChecked, sPalOther;

/* The CLUT buffer entries a 4-bit texture's row is made of (gs_core.c clut_read): 16 from CSA's, and for CT32 / CT24
   their upper halves 256 entries on; the rest of raw zero. */
static void pal_raw(uint32_t cpsm, uint32_t csa, uint16_t raw[32]) {
    uint32_t i;
    clut_sync();
    if (cpsm == 0 || cpsm == 1) {
        uint32_t e = csa * 16 & 255;
        for (i = 0; i < 16; i++) {
            raw[i] = sClut[e + i];
            raw[16 + i] = sClut[e + i + 256];
        }
    } else {
        for (i = 0; i < 16; i++) {
            raw[i] = sClut[csa * 16 + i];
            raw[16 + i] = 0;
        }
    }
}

/* The CLUT row of an indexed texture (expanded through TEXA), shared by the primitives that use the same one. The
   cache's rows made on the CPU all hold different colours (a row is made only when none of them has the colours), so
   the one with this texture's colours, if any, is a single one. T15: a 4-bit texture's row with the same CLUT entries
   (raw), CPSM, CSA and TEXA has them (the colours are made of nothing else): it is that row, found without making
   the colours (93% of the 4-bit rows looked for by content in a fight; the CLUT buffer's other entries change). */
static int pal_row(const Draw *d) {
    static struct { uint64_t ver, texa; uint32_t cpsm, csa, bits, hash, n; int row; uint16_t raw[32]; } cache[32];
    static uint32_t cacheNext;
    uint32_t cpsm = (d->tex0 >> 51) & 15, csa = (d->tex0 >> 56) & 31, tmp[256], n = d->tbits == 8 ? 256 : 16, h = 2166136261u, i;
    uint16_t raw[32];

    if (sPalKey.row >= 0 && sPalKey.ver == sClutHash && sPalKey.cpsm == cpsm && sPalKey.csa == csa && sPalKey.bits == d->tbits &&
        sPalKey.texa == d->texa) {
        return sPalKey.row;
    }
    clut_sync();
    sPalKeySet++;
    sPalKey.ver = sClutHash;
    sPalKey.cpsm = cpsm;
    sPalKey.csa = csa;
    sPalKey.bits = d->tbits;
    sPalKey.texa = d->texa;
    if (sClutUnkAny) { /* entries the CPU copy lacks: the row is made on the GPU (pal_gpu) */
        uint32_t need[16];
        int k, onGpu = 0;
        clut_halves(cpsm, csa, n, need);
        for (k = 0; k < 16; k++) {
            onGpu |= (need[k] & sClutUnk[k]) != 0;
        }
        if (onGpu) {
            for (i = 0; i < 32; i++) {
                if (cache[i].row >= 0 && cache[i].row < (int)sPalNext && cache[i].ver == sClutHash && cache[i].cpsm == cpsm &&
                    cache[i].csa == csa && cache[i].bits == d->tbits && cache[i].texa == d->texa) {
                    sPalKey.row = cache[i].row;
                    return sPalKey.row;
                }
            }
            if (sPalNext == PAL_ROWS) {
                flush(FL_CLUT);
                sPalNext = sPalUp = 0;
                sPalEpoch++;
                for (i = 0; i < 32; i++) {
                    cache[i].row = -1;
                }
            }
            pal_upload(); /* the CPU rows before it, so that a later upload does not cover it */
            GK_IN(GK_CLUTGPU);
            gpu->target(sPalTex, 0);
            gpu->viewport(0, 0, 256, PAL_ROWS);
            USE(HWP_CLUTEXPAND, sClutExpandP);
            plain_state();
            clut_params(sClutExpandP.cpu, sClutExpandP.unk, &sClutExpandP.row);
            sClutExpandP.ex[0] = cpsm;
            sClutExpandP.ex[1] = csa;
            sClutExpandP.ex[2] = n;
            sClutExpandP.ex[3] = (uint32_t)(d->texa & 0xFF) | (uint32_t)((d->texa >> 32) & 0xFF) << 8 |
                                 (uint32_t)((d->texa >> 15) & 1) << 16;
            rect_pass(&sClutExpandP, 0, (int)sPalNext, 256, (int)sPalNext + 1, 256, PAL_ROWS);
            GK_OUT();
            sGlStat.clutGpu++;
            sPalA[sPalNext][0] = 0; /* not known here */
            sPalA[sPalNext][1] = 255;
            sPalGpu[sPalNext] = 1;
            i = cacheNext++ & 31;
            cache[i].ver = sClutHash;
            cache[i].texa = d->texa;
            cache[i].cpsm = cpsm;
            cache[i].csa = csa;
            cache[i].bits = d->tbits;
            cache[i].hash = 0;
            cache[i].n = 0; /* never matched by content */
            cache[i].row = (int)sPalNext;
            sPalKey.row = (int)sPalNext++;
            sPalUp = sPalNext;
            return sPalKey.row;
        }
    }
    /* the same CLUT content, entry range and TEXA give the same row (the game alternates a few CLUTs) */
    for (i = 0; i < 32; i++) {
        if (cache[i].row >= 0 && cache[i].row < (int)sPalNext && cache[i].ver == sClutHash && cache[i].cpsm == cpsm && cache[i].csa == csa &&
            cache[i].bits == d->tbits && cache[i].texa == d->texa) {
            sPalKey.row = cache[i].row;
            return sPalKey.row;
        }
    }
    if (n == 16) {
        pal_raw(cpsm, csa, raw);
        for (i = 0; i < 32; i++) {
            if (cache[i].row >= 0 && cache[i].row < (int)sPalNext && cache[i].n == 16 && cache[i].cpsm == cpsm &&
                cache[i].csa == csa && cache[i].bits == d->tbits && cache[i].texa == d->texa &&
                memcmp(cache[i].raw, raw, sizeof raw) == 0) {
                sPalKey.row = cache[i].row;
                sPalByRaw++;
                if (sPalCheck) { /* the row the colours give, as below (read only) */
                    uint32_t j, k, hc = 2166136261u;
                    int byColour = -1;
                    Gs_Palette(sClut, d, tmp);
                    for (k = 0; k < n; k++) {
                        hc = (hc ^ tmp[k]) * 16777619u;
                    }
                    for (j = 0; j < 32 && byColour < 0; j++) {
                        if (cache[j].row >= 0 && cache[j].row < (int)sPalNext && cache[j].hash == hc && cache[j].n == n &&
                            memcmp(sPal[cache[j].row], tmp, n * 4) == 0) {
                            byColour = cache[j].row;
                        }
                    }
                    sPalChecked++;
                    sPalOther += byColour != sPalKey.row;
                }
                return sPalKey.row;
            }
        }
    }
    Gs_Palette(sClut, d, tmp);
    for (i = 0; i < n; i++) {
        h = (h ^ tmp[i]) * 16777619u;
    }
    for (i = 0; i < 32; i++) { /* another CLUT with the same colours */
        if (cache[i].row >= 0 && cache[i].row < (int)sPalNext && cache[i].hash == h && cache[i].n == n &&
            memcmp(sPal[cache[i].row], tmp, n * 4) == 0) {
            sPalKey.row = cache[i].row;
            return sPalKey.row;
        }
    }
    if (sPalNext == PAL_ROWS) {
        flush(FL_CLUT);
        sPalNext = sPalUp = 0;
        sPalEpoch++;
        for (i = 0; i < 32; i++) {
            cache[i].row = -1;
        }
    }
    memcpy(sPal[sPalNext], tmp, n * 4);
    sPalSum[sPalNext] = 14695981039346656037ull;
    for (i = 0; i < n; i++) {
        sPalSum[sPalNext] = (sPalSum[sPalNext] ^ tmp[i]) * 1099511628211ull;
    }
    sPalGpu[sPalNext] = 0;
    sPalXxh[sPalNext] = 0;
    sPalA[sPalNext][0] = 255;
    sPalA[sPalNext][1] = 0;
    for (i = 0; i < n; i++) {
        uint8_t a = (uint8_t)(tmp[i] >> 24);
        sPalA[sPalNext][0] = a < sPalA[sPalNext][0] ? a : sPalA[sPalNext][0];
        sPalA[sPalNext][1] = a > sPalA[sPalNext][1] ? a : sPalA[sPalNext][1];
    }
    i = cacheNext++ & 31;
    cache[i].ver = sClutHash;
    cache[i].texa = d->texa;
    cache[i].cpsm = cpsm;
    cache[i].csa = csa;
    cache[i].bits = d->tbits;
    cache[i].hash = h;
    cache[i].n = n;
    if (n == 16) {
        memcpy(cache[i].raw, raw, sizeof raw);
    }
    cache[i].row = (int)sPalNext;
    sPalKey.row = (int)sPalNext++;
    return sPalKey.row;
}

/* draw_setup() leaves the texture fields of an untextured primitive unset: only the fields that apply are read, each
   cut to its width. */
static void state_of(const Draw *d, int palRow, uint32_t s[12]) {
    uint32_t fl = 0;
    memset(s, 0, 12 * sizeof *s);
    fl |= (uint32_t)(d->fst & 1) << 1 | (uint32_t)(d->gouraud & 1) << 5 | (uint32_t)(d->fog & 1) << 6 | (uint32_t)(d->fba & 1) << 9;
    fl |= (uint32_t)(d->atest & 1) << 10 | (d->atst & 7) << 11 | (uint32_t)(d->pabe & 1) << 20 | (uint32_t)(d->blend & 1) << 21;
    fl |= (d->asel & 3) << 22 | (d->bsel & 3) << 24 | (d->csel & 3) << 26 | (d->dsel & 3) << 28 | (uint32_t)(d->fbits != 32) << 30;
    if (d->tex) {
        fl |= 1u | (d->tfx & 3) << 2 | (d->tcc & 1) << 4 | (uint32_t)(d->filter & 3) << 7 | (uint32_t)(d->lcm & 1) << 14;
        fl |= (uint32_t)(d->lodl & 3) << 15 | (uint32_t)(d->mmagLinear & 1) << 17 | (uint32_t)(d->mminLinear & 1) << 18 | (d->aem & 1) << 19;
        s[1] = (d->tbp & 0x3FFF) | (d->tbw & 63) << 14 | (d->tpsm & 63) << 20 | (uint32_t)(d->lw & 15) << 26;
        s[2] = (uint32_t)(d->lh & 15) | (d->wms & 3) << 4 | (d->wmt & 3) << 6 | (uint32_t)(palRow & 0xFFFF) << 8;
        s[3] = (uint32_t)(d->minu & 1023) | (uint32_t)(d->maxu & 1023) << 10 | ((uint32_t)d->lodk & 0xFFF) << 20;
        s[4] = (uint32_t)(d->minv & 1023) | (uint32_t)(d->maxv & 1023) << 10;
        s[5] = (d->ta0 & 255) | (d->ta1 & 255) << 8;
    }
    s[0] = fl;
    s[2] |= (d->aref & 255) << 24;
    s[4] |= (d->afix & 255) << 20;
    s[6] = (uint32_t)d->scx0 | (uint32_t)d->scx1 << 16;
    s[7] = (uint32_t)d->scy0 | (uint32_t)d->scy1 << 16;
    s[8] = (uint32_t)d->fogcol & 0xFFFFFF;
}

/* The alpha the shader tests, as a range over the primitive: the vertices' alpha (one less for Gouraud shading, where
   the GPU's interpolation of equal values may land just below them), the texels' (a CLUT row's entries, TEXA for 24 /
   16 bits; bilinear filtering stays between its texels' alpha) and TFX / TCC. */
static void alpha_range(const Draw *d, const Vtx *v, int type, int palRow, uint32_t *lo, uint32_t *hi) {
    uint32_t cl, ch, tl, th;
    if (type == CMD_TRIANGLE && d->gouraud) {
        uint32_t a0 = v[0].rgba >> 24, a1 = v[1].rgba >> 24, a2 = v[2].rgba >> 24;
        cl = a0 < a1 ? a0 : a1;
        cl = a2 < cl ? a2 : cl;
        ch = a0 > a1 ? a0 : a1;
        ch = a2 > ch ? a2 : ch;
    } else { /* sprites and lines take the last vertex's colour, points their own */
        cl = ch = v[type == CMD_POINT ? 0 : 1].rgba >> 24;
    }
    if (d->gouraud && cl > 0) {
        cl--;
    }
    if (!d->tex || !d->tcc) {
        *lo = cl;
        *hi = ch;
        return;
    }
    if (d->tbits <= 8) {
        tl = sPalA[palRow][0];
        th = sPalA[palRow][1];
    } else if (d->tbits == 24) {
        tl = d->aem ? 0 : d->ta0;
        th = d->ta0;
    } else if (d->tbits == 16) {
        tl = d->ta0 < d->ta1 ? d->ta0 : d->ta1;
        th = d->ta0 > d->ta1 ? d->ta0 : d->ta1;
        tl = d->aem ? 0 : tl;
    } else {
        tl = 0;
        th = 255;
    }
    switch (d->tfx) {
    case 0: tl = (tl * cl) >> 7; th = (th * ch) >> 7; break;
    case 2: tl += cl; th += ch; break;
    default: break;
    }
    *lo = tl > 255 ? 255 : tl;
    *hi = th > 255 ? 255 : th;
}

/* The destination's weight GL can read from the source alpha (blend_state bits 4-6: 1 zero, 2 one, 3 As, 4 1 - As),
   0 when the draw needs the shader's second output. Only when C = As and the alpha stored is As (no FBA), blended on
   every pixel (no PABE): the weight is |a As + b|. 1 - As only while As stays at or below 0x80 (ahi: the primitive's
   highest alpha): above it the GS's weight is negative and the GS clamps the sum, which one output into a float target
   cannot give (the source term is clamped first and a negative sum is stored), so those draws keep two outputs. */
static int dst_weight(const Draw *d, uint32_t ahi) {
    int a, b;
    if (d->csel != 0 || d->fba || d->pabe) {
        return 0;
    }
    a = (d->asel == 1) - (d->bsel == 1);
    b = d->dsel == 1;
    if (a == 0) {
        return b ? 2 : 1;
    }
    if (!b) {
        return 3;
    }
    return a < 0 && ahi <= 0x80 ? 4 : 0;
}

/* The alpha test's outcome over alpha range lo..hi: 1 every pixel passes, -1 every pixel fails, 0 it depends. */
static int alpha_outcome(uint32_t atst, uint32_t aref, uint32_t lo, uint32_t hi) {
    switch (atst & 7) {
    case 0: return -1;
    case 1: return 1;
    case 2: return hi < aref ? 1 : lo >= aref ? -1 : 0;
    case 3: return hi <= aref ? 1 : lo > aref ? -1 : 0;
    case 4: return lo == aref && hi == aref ? 1 : aref < lo || aref > hi ? -1 : 0;
    case 5: return lo >= aref ? 1 : hi < aref ? -1 : 0;
    case 6: return lo > aref ? 1 : hi <= aref ? -1 : 0;
    default: return aref < lo || aref > hi ? 1 : lo == aref && hi == aref ? -1 : 0;
    }
}

/* The fixed-function part of a primitive. `outcome`: the alpha test's (alpha_outcome) when known for every pixel: such
   a primitive needs one pass with the passing or the failing masks and no test in the shader, and joins the batches
   of any state record (most of the fighters' and the stage's FB_ONLY surfaces: CLUT alpha all 0x80 against
   GEQUAL 0x80). */
static void key_of(const Draw *d, int rt, int zrt, int kind, int outcome, Key *k) {
    static const int kZ[4] = {1 + GPU_Z_NEVER, 1 + GPU_Z_ALWAYS, 1 + GPU_Z_GEQUAL, 1 + GPU_Z_GREATER};
    uint32_t m = d->fbmsk;
    int cmask = 0, i, fmask, fdw;

    memset(k, 0, sizeof *k);
    k->rt = rt;
    k->zrt = zrt;
    k->kind = kind;
    k->blend = 1; /* without ABE: the shader's weights are 1 and 0, so opaque and blended primitives share a batch */
    if (d->blend) {
        int ksNeg = d->bsel == 0 && d->asel != 0 && d->dsel != 0, kdNeg = d->bsel == 1 && d->asel != 1 && d->dsel != 1;
        k->blend = ksNeg && kdNeg ? 4 : ksNeg ? 3 : kdNeg ? 2 : 1;
        if (d->csel == 1 && d->fbits != 24) {
            sGlStat.ad++;
        }
        if (d->pabe && k->blend == 3) {
            sGlStat.pabe++;
        }
        if (!d->colclamp) {
            sGlStat.colclamp++;
        }
    }
    if (m == 0) {
        cmask = 15; /* (most primitives: every byte written) */
    } else {
        for (i = 0; i < 4; i++) {
            uint32_t b = (m >> (8 * i)) & 0xFF;
            if (b != 0xFF) {
                cmask |= 1 << i;
            }
            if (b != 0 && b != 0xFF) {
                sGlStat.fbmsk++;
            }
        }
    }
    if (d->date) {
        sGlStat.date++;
    }
    k->dfunc = zrt >= 0 ? (d->ztest ? kZ[d->ztst & 3] : 1 + GPU_Z_ALWAYS) : 0;
    k->dwrite = zrt >= 0 && d->zwrite;
    k->cmask = cmask;
    if (!d->atest || outcome > 0) {
        return;
    }
    switch (d->afail) {
    case 0: fmask = 0; fdw = 0; break;                 /* KEEP */
    case 1: fmask = cmask; fdw = 0; break;             /* FB_ONLY */
    case 2: fmask = 0; fdw = k->dwrite; break;         /* ZB_ONLY */
    default: fmask = cmask & 7; fdw = 0; break;        /* RGB_ONLY */
    }
    if (d->fbits == 24) { /* no alpha in the frame */
        fmask &= 7;
        if ((cmask & 7) == fmask) {
            fmask = cmask;
        }
    }
    if (outcome < 0) { /* every pixel fails: one pass with the failing masks */
        k->cmask = fmask;
        k->dwrite = fdw;
        k->pass = 0;
    } else if (fmask == cmask && fdw == k->dwrite) {
        k->pass = 0; /* the test changes nothing */
    } else if (fmask == 0 && fdw == 0) {
        k->pass = 1;
    } else {
        k->pass = 2;
        k->fmask = fmask;
        k->fdwrite = fdw;
    }
}

/* A primitive that should not write depth may when the write changes nothing: the fighters' and the stage's
   multi-pass surfaces draw a strip several times on the same vertices, so the later passes share the batch of the
   first instead of alternating the depth mask. P may write depth when its vertices (positions and Z, in order: the GPU
   makes the same fragments and depths) are those of Q, the last primitive that wrote depth wherever it passed its
   depth test (no per-pixel alpha test; ALWAYS, GEQUAL or GREATER), P's scissor lies inside Q's and P's test is GEQUAL
   or GREATER: wherever P passes, the depth is already its own (Q wrote it, or Q failed only on an equal one). */
static void geo_of(const Draw *d, const Cmd *c, Geo *g) {
    const Vtx *v = c->u.prim.v;
    int n = c->type == CMD_TRIANGLE ? 3 : c->type == CMD_POINT ? 1 : 2, i;
    memset(g, 0, sizeof *g);
    g->type = c->type;
    for (i = 0; i < n; i++) {
        g->xyz[i][0] = v[i].x;
        g->xyz[i][1] = v[i].y;
        g->xyz[i][2] = (int32_t)v[i].z;
    }
    g->sc[0] = d->scx0;
    g->sc[1] = d->scx1;
    g->sc[2] = d->scy0;
    g->sc[3] = d->scy1;
}

static void same_depth(const Draw *d, const Cmd *c, Key *k) {
    Geo g;
    if (k->zrt < 0) {
        return;
    }
    if (!k->dwrite) {
        if (sLastZ.valid && sLastZ.zrt == k->zrt && k->pass != 2 && (k->dfunc == 1 + GPU_Z_GEQUAL || k->dfunc == 1 + GPU_Z_GREATER)) {
            uint32_t h;
            uint64_t q;
            int j;
            geo_of(d, c, &g);
            h = geo_hash(&g);
            for (q = sLastZ.bucket[h & (ZSET - 1)]; q != 0 && sLastZ.n - q < (uint64_t)sLastZ.valid; q = sLastZ.prev[j]) {
                const Geo *z; /* (newest first: a later pass of the same strip) */
                j = (int)((q - 1) & (ZSET - 1));
                z = &sLastZ.g[j];
                if (sLastZ.h[j] == h && g.type == z->type && geo_same(&g, z) && g.sc[0] >= z->sc[0] &&
                    g.sc[1] <= z->sc[1] && g.sc[2] >= z->sc[2] && g.sc[3] <= z->sc[3]) {
                    k->dwrite = 1; /* where it passes, the depth there is its own: writing it changes nothing */
                    break;
                }
            }
        }
        return;
    }
    if (k->pass == 0 && (k->dfunc == 1 + GPU_Z_ALWAYS || k->dfunc == 1 + GPU_Z_GEQUAL || k->dfunc == 1 + GPU_Z_GREATER)) {
        int j;
        if (k->dfunc == 1 + GPU_Z_ALWAYS || sLastZ.zrt != k->zrt) {
            sLastZ.valid = 0; /* may have lowered the depth under the earlier ones */
        }
        j = (int)(sLastZ.n++ & (ZSET - 1));
        if (sZSet < 0) {
            const char *e = getenv("TTT_GS_ZSET");
            sZSet = e != NULL && atoi(e) >= 1 && atoi(e) <= ZSET ? atoi(e) : ZSET;
        }
        sLastZ.valid += sLastZ.valid < sZSet;
        sLastZ.zrt = k->zrt;
        geo_of(d, c, &sLastZ.g[j]);
        sLastZ.h[j] = geo_hash(&sLastZ.g[j]);
        sLastZ.prev[j] = sLastZ.bucket[sLastZ.h[j] & (ZSET - 1)];
        sLastZ.bucket[sLastZ.h[j] & (ZSET - 1)] = sLastZ.n;
    } else if (sLastZ.zrt == k->zrt) {
        sLastZ.valid = 0;
    }
}

/* The texels a UV primitive reads along one axis, from its vertices' coordinates cmin..cmax (10.4) as the shader
   samples them: texel c >> 4 (nearest), or (c - 8) >> 4 and the next one (bilinear); an edge the primitive does not
   cover (a sprite's right / bottom one: `open`) is never sampled. Left as the wrap mode's whole range when REPEAT
   would move them. */
static void uv_span(uint32_t wm, int size, int mn, int mx, int cmin, int cmax, int open, int linear, uint32_t *lo, uint32_t *hi) {
    int a, b;
    Gs_TexRange(wm, size, mn, mx, lo, hi);
    if (wm > 1) {
        return;
    }
    if (open && cmax > cmin) {
        cmax--;
    }
    a = linear ? (cmin - 8) >> 4 : cmin >> 4;
    b = linear ? ((cmax - 8) >> 4) + 1 : cmax >> 4;
    if (wm == 1) { /* CLAMP */
        a = a < 0 ? 0 : a > size - 1 ? size - 1 : a;
        b = b < 0 ? 0 : b > size - 1 ? size - 1 : b;
    } else if (a < 0 || b > size - 1) {
        return;
    }
    *lo = (uint32_t)a;
    *hi = (uint32_t)b;
}

/* A sprite's texel coordinates (10.4) along one axis at the pixels it draws: its vertices at p0 / p1 (12.4) with
   coordinates c0 / c1, inside the scissor's pixels lo..hi. The pixels: from the first at or after p0 to the one at p1
   (an edge on a pixel: drawn or not by the driver's rule, taken as drawn); a picture scaled S times samples up to
   (S - 1) / S of a pixel further (gs_shaders: the GS pixel's first GL pixel at its centre). cmin / cmax: the lowest and
   highest coordinate sampled, give or take 1 (the GPU interpolates in float). 1: done; 0: no pixel inside the scissor;
   -1: no answer (an edge-on sprite). The scissor matters: a strip that reaches past it samples there what is never
   drawn (the game's flicker filter: its last strip's bottom edge would read the display buffer itself). */
static int sprite_span(int p0, int c0, int p1, int c1, int lo, int hi, int *cmin, int *cmax) {
    int first, last, ca, cb, t;
    int64_t pa, pb, num, den;
    if (p0 == p1) {
        return -1;
    }
    if (p0 > p1) {
        t = p0, p0 = p1, p1 = t;
        t = c0, c0 = c1, c1 = t;
    }
    first = (p0 + 15) >> 4;
    last = p1 >> 4;
    first = first < lo ? lo : first;
    last = last > hi ? hi : last;
    if (first > last) {
        return 0;
    }
    pa = (int64_t)first * 16;
    pb = (int64_t)last * 16 + (sScale > 1 ? 15 : 0);
    den = (int64_t)(p1 - p0);
    num = (pa - p0) * (int64_t)(c1 - c0); /* (c at pa: c0 + num / den, floored or ceiled below) */
    ca = c0 + (int)(num >= 0 ? num / den : -((-num + den - 1) / den));
    num = (pb - p0) * (int64_t)(c1 - c0);
    cb = c0 + (int)(num >= 0 ? (num + den - 1) / den : -((-num) / den));
    *cmin = (ca < cb ? ca : cb) - 1;
    *cmax = (ca > cb ? ca : cb) + 1;
    return 1;
}

/* Texture reads of pages a target drew: that target goes back to GS memory first. A UV sprite or triangle reads only
   the texels its vertices' UV reach (uv_span), as gs_core.c's classify() for sprites: a copy of one buffer into
   another in strips then resolves its source once, not per strip, and glyphs from a font in a frame buffer's top byte
   do not resolve the buffers next to it. */
/* `snap`: the target whose snapshot the primitive samples (-1: none). Its texels come from that snapshot, not GS
   memory: it is not resolved for this primitive and stays dirty, so a later reader of GS memory still resolves it. A
   primitive that draws into the target it samples (the frame read back by triangles) then costs no resolve each.
   `self`: the target the primitive draws into, which it may sample from its snapshot (self_source): not resolved
   either; 1 when it drew the texture's pages since its last resolve (then the snapshot is sampled). */
/* texture_hazard's inputs that come from the registers alone: made once for a run of primitives with the same
   registers (sSame). */
typedef struct HazKeys {
    uint64_t t0, cl;
    uint32_t mask;
} HazKeys;

static void haz_keys(const Draw *d, HazKeys *q) {
    q->t0 = d->tex0 & 0x3FFFFFFFFull;
    q->cl = (uint64_t)d->wms | (uint64_t)d->wmt << 2 | (uint64_t)d->minu << 4 | (uint64_t)d->maxu << 14 | (uint64_t)d->minv << 24 |
            (uint64_t)d->maxv << 34;
    q->mask = psm_bytes(d->tpsm);
}

static int texture_hazard(const Draw *d, const Cmd *c, int snap, int self, const HazKeys *q) {
    uint64_t t0 = q->t0, cl = q->cl;
    uint32_t mask = q->mask;
    int i, hit = 0, refine = 0, linear = d->filter != 0;

    if ((c->type == CMD_SPRITE || c->type == CMD_TRIANGLE) && d->fst) {
        const Vtx *v = c->u.prim.v;
        int n = c->type == CMD_SPRITE ? 2 : 3, k, iu0 = 0, iu1 = 0, iv0 = 0, iv1 = 0;
        int openU = 0;
        uint32_t u0, u1, v0, v1;
        for (k = 1; k < n; k++) {
            iu0 = v[k].u < v[iu0].u ? k : iu0;
            iu1 = v[k].u > v[iu1].u ? k : iu1;
            iv0 = v[k].v < v[iv0].v ? k : iv0;
            iv1 = v[k].v > v[iv1].v ? k : iv1;
        }
        if (n == 2) { /* the corner with the largest U on the sprite's right edge: not drawn (GL's fill rule leaves out
                         right edges; which of the top and bottom edges it leaves out is the driver's: V keeps both) */
            openU = iu1 != iu0 && v[iu1].x > v[iu0].x;
        }
        uv_span(d->wms, d->tw, d->minu, d->maxu, v[iu0].u, v[iu1].u, openU, linear, &u0, &u1);
        uv_span(d->wmt, d->th, d->minv, d->maxv, v[iv0].v, v[iv1].v, 0, linear, &v0, &v1);
        refine = n == 2; /* a sprite: sprite_span below, when these texels meet a target's drawn pages */
        memset(sTexPages.pages, 0, sizeof sTexPages.pages);
        Gs_PagesOf(sTexPages.pages, d->tbp, d->tbw, d->tpsm, u0, u1, v0, v1);
        sTexPages.valid = 0;
    } else if (!sTexPages.valid || sTexPages.tex0 != t0 || sTexPages.clamp != cl) {
        uint32_t u0, u1, v0, v1;
        Gs_TexRange(d->wms, d->tw, d->minu, d->maxu, &u0, &u1);
        Gs_TexRange(d->wmt, d->th, d->minv, d->maxv, &v0, &v1);
        memset(sTexPages.pages, 0, sizeof sTexPages.pages);
        Gs_PagesOf(sTexPages.pages, d->tbp, d->tbw, d->tpsm, u0, u1, v0, v1);
        sTexPages.tex0 = t0;
        sTexPages.clamp = cl;
        sTexPages.valid = 1;
        sTexPages.apart = 0;
    }
    sCause = 0;
    {
        const uint32_t *dirty = dirty_any();
        if (sTexPages.valid && sTexPages.apart == sDirtyAnyGen + 1) {
            return 0; /* the same pages against the same union: apart again (most textured primitives) */
        }
        if (!set_overlaps(dirty, sTexPages.pages)) {
            sTexPages.apart = sTexPages.valid ? sDirtyAnyGen + 1 : 0;
            return 0;
        }
        if (refine) { /* only the texels of the pixels the sprite draws inside the scissor (divisions: only here) */
            const Vtx *v = c->u.prim.v;
            int a0, a1, b0, b1;
            uint32_t u0, u1, v0, v1;
            if (sprite_span(v[0].x, v[0].u, v[1].x, v[1].u, d->scx0, d->scx1, &a0, &a1) == 1 &&
                sprite_span(v[0].y, v[0].v, v[1].y, v[1].v, d->scy0, d->scy1, &b0, &b1) == 1) {
                uv_span(d->wms, d->tw, d->minu, d->maxu, a0, a1, 0, linear, &u0, &u1);
                uv_span(d->wmt, d->th, d->minv, d->maxv, b0, b1, 0, linear, &v0, &v1);
                memset(sTexPages.pages, 0, sizeof sTexPages.pages);
                Gs_PagesOf(sTexPages.pages, d->tbp, d->tbw, d->tpsm, u0, u1, v0, v1);
                if (!set_overlaps(dirty, sTexPages.pages)) {
                    return 0;
                }
            }
        }
    }
    for (i = 0; i < MAX_RT; i++) {
        if (i != snap && drew_over(i, sTexPages.pages, mask)) {
            if (i == self) {
                hit = 1;
            } else {
                resolve(i);
            }
        }
    }
    return hit;
}

/* Target i is drawn in columns x0..x1 (from -m), rows y0..y1. */
static void mark(int i, int x0, int x1, int y0, int y1) {
    Rt *r = &sRt[i];
    if (!r->snapDirty) {
        r->snapDirty = 1;
        r->sx0 = x0;
        r->sx1 = x1;
        r->sy0 = y0;
        r->sy1 = y1;
    } else {
        r->sx0 = x0 < r->sx0 ? x0 : r->sx0;
        r->sx1 = x1 > r->sx1 ? x1 : r->sx1;
        r->sy0 = y0 < r->sy0 ? y0 : r->sy0;
        r->sy1 = y1 > r->sy1 ? y1 : r->sy1;
    }
    if (!r->dirty) {
        r->dirty = 1;
        r->dy0 = y0;
        r->dy1 = y1;
        r->dpValid = 0;
        sDirtyEpoch++;
        return;
    }
    if (y0 < r->dy0 || y1 > r->dy1) {
        r->dy0 = y0 < r->dy0 ? y0 : r->dy0;
        r->dy1 = y1 > r->dy1 ? y1 : r->dy1;
        r->dpValid = 0;
    }
}

/* ---- T37: scaled and widescreen targets ---- */

/* Whether texture reads of targets go to their snapshots (full resolution, margins) instead of GS memory: at 1x 4:3
   with the game's flicker filter both are the same, and GS memory stays the path (the pictures of T30). Low latency
   needs them to see the game's copy of its frame; the wider camera, to tell a copy of a target from the 2D it squeezes
   (prim). */
static int snapping(void) { return sScale > 1 || sMarg > 0 || !sDeflicker || sLowLat || sSqueeze != 65536; }

/* Margins drawn in the window picture `gen` are shown up to the next one: later the target's margins are stale (a menu
   drawn over a fight's frame) and show black. */
static int fresh(uint32_t gen) { return gen != 0 && gen + 2 > sFrame; }

/* Target i's snapshot made current: the rectangle drawn since the last one copied (all of it the first time). A
   primitive reading the target it draws into (the frame bent by a mesh of triangles) then copies only what the
   primitives before it drew, not whole rows. */
static void snap_update(int i) {
    Rt *r = &sRt[i];
    int x0 = 0, x1 = r->tw, y0 = 0, y1 = r->th;
    if (r->snap != 0 && !r->snapDirty) {
        return;
    }
    flush(FL_SNAP);
    if (r->snap == 0) {
        r->snap = gpu->texCreate(GPU_RGBA16F, r->tw, r->th, NULL);
    } else {
        x0 = (r->sx0 + r->m) * sScale;
        x1 = (r->sx1 + 1 + r->m) * sScale;
        x0 = x0 < 0 ? 0 : x0;
        x1 = x1 > r->tw ? r->tw : x1;
        y0 = r->sy0 * sScale;
        y1 = (r->sy1 + 1) * sScale < r->th ? (r->sy1 + 1) * sScale : r->th;
    }
    if (x1 > x0) {
        GK_IN(GK_SNAP);
        if (sGk) {
            gk_go();
        }
        gpu->copy(r->tex, r->snap, x0, y0, x1, y1);
        GK_OUT();
    }
    sSnapCopies++;
    sSnapPixels += x1 > x0 ? (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0) : 0;
    if (sSnapCheckEvery == UINT32_MAX) {
        const char *e = getenv("TTT_GS_SNAPCHECK");
        sSnapCheckEvery = e != NULL && atoi(e) > 0 ? (uint32_t)atoi(e) : 0;
    }
    if (sSnapCheckEvery != 0 && sSnapCopies % sSnapCheckEvery == 0) { /* diagnostics: the copy equals the target, all of it */
        size_t n = (size_t)r->tw * (size_t)r->th * 4;
        uint16_t *a = malloc(n * 2), *b = malloc(n * 2);
        if (a != NULL && b != NULL) {
            gpu->read(r->tex, 0, 0, r->tw, r->th, a);
            gpu->read(r->snap, 0, 0, r->tw, r->th, b);
            sSnapChecks++;
            sSnapMismatch += memcmp(a, b, n * 2) != 0;
        }
        free(a);
        free(b);
    }
    r->snapDirty = 0;
    r->snapGen = ++sSnapGen;
    r->snapMgen = r->mgen;
}

/* The colour target a texture is, in a format that reads the same values (32 / 24 bits over 32, 16 over 16): its
   snapshot is then sampled instead of GS memory. -1: none (other formats, CLUT textures, reinterpretations read GS
   memory as the GS would, at 1x). */
static int snap_source(const Draw *d) {
    int i;
    if (!snapping() || d->tbits < 16) {
        return -1;
    }
    for (i = 0; i < MAX_RT; i++) {
        const Rt *r = &sRt[i];
        if (r->used && !r->depth && r->bp == d->tbp && r->bw == (d->tbw != 0 ? d->tbw : 1) &&
            (r->psm == d->tpsm || (r->psm == 0x00 && d->tpsm == 0x01))) {
            return i;
        }
    }
    return -1;
}

/* ---- issue 12: at 1x, primitives that sample the target they draw into ---- */

/* Yoshimitsu's sword trail draws about 146 STQ triangles a frame that sample the frame they draw into, each reading
   rows the one before drew: at 1x 4:3 a resolve before every one (about 290 per trail VBlank: the page rows drawn
   since the last one, with the state switches around the pass). Such a primitive samples the target's snapshot
   instead, as scaled and widescreen targets do: it copies only the rectangle the primitives before it drew. At 1x the
   snapshot holds the values GS memory would and snap_texel samples as texel() does, while the texels lie inside the
   target (beyond it GS memory goes on into other pages, where the snapshot's edge would be read): the same picture.
   Each triangle still waits for the one before (it reads what that one drew); a texture barrier with the triangles
   reading the target itself was tried and is not exact: the trail's texels lie among the pixels the same triangle
   draws, in an order the GPU does not keep (and it was no faster). */

/* One axis of the texels a primitive samples, from its vertices' coordinates c0..c1 (1/16 texel): texel c >> 4
   (nearest), or (c - 8) >> 4 and the next one (bilinear), wrapped (CLAMP, REGION_CLAMP: clamped; REPEAT that does not
   move them: as they are; else the wrap mode's whole range). known 0: the wrap mode's whole range. */
static void self_axis(uint32_t wm, int size, int mn, int mx, int known, int c0, int c1, int linear, int *lo, int *hi) {
    uint32_t r0, r1;
    int a = linear ? (c0 - 8) >> 4 : c0 >> 4, b = linear ? ((c1 - 8) >> 4) + 1 : c1 >> 4;
    Gs_TexRange(wm, size, mn, mx, &r0, &r1);
    *lo = (int)r0;
    *hi = (int)r1;
    if (!known) {
        return;
    }
    if (wm == 0 && a >= 0 && b <= size - 1) {
        *lo = a;
        *hi = b;
    } else if (wm == 1 || wm == 2) {
        int l = wm == 1 ? 0 : mn, h = wm == 1 ? size - 1 : mx;
        *lo = a < l ? l : a > h ? h : a;
        *hi = b < l ? l : b > h ? h : b;
    }
}

/* Target rt when primitive c, drawing into it at 1x 4:3, may sample it from its snapshot (-1: no): the texture is rt in
   a format that reads the same values (snap_source's match) and the texels it reads lie inside rt. They are bounded
   for UV triangles and sprites by the vertices' UV, for STQ triangles by S / Q and T / Q of the vertices (with the Qs
   of one sign the coordinates inside lie between the vertices'; two texels more each side for the rounding of the
   per-pixel division); else by the wrap modes' whole ranges. */
/* self_source's test of the registers and the target alone: 0 when it returns -1 whatever the vertices. */
static int self_may(const Draw *d, int rt) {
    const Rt *r = &sRt[rt];
    return !(snapping() || r->depth || d->tbits < 16 || r->bp != d->tbp || r->bw != (d->tbw != 0 ? d->tbw : 1) ||
             !(r->psm == d->tpsm || (r->psm == 0x00 && d->tpsm == 0x01)));
}

/* The texels primitive c may read after the wrap modes, as self_source bounds them: u[0]..u[1], t[0]..t[1]. */
static void prim_texels(const Draw *d, const Cmd *c, int *u, int *t) {
    const Vtx *v = c->u.prim.v;
    int n = c->type == CMD_TRIANGLE ? 3 : 2, known = 0, i;
    int32_t u0 = 0, u1 = 0, t0 = 0, t1 = 0;
    if ((c->type == CMD_SPRITE || c->type == CMD_TRIANGLE) && d->fst) {
        u0 = u1 = v[0].u;
        t0 = t1 = v[0].v;
        for (i = 1; i < n; i++) {
            u0 = v[i].u < u0 ? v[i].u : u0;
            u1 = v[i].u > u1 ? v[i].u : u1;
            t0 = v[i].v < t0 ? v[i].v : t0;
            t1 = v[i].v > t1 ? v[i].v : t1;
        }
        u0--, u1++, t0--, t1++; /* the GPU's interpolation */
        known = 1;
    } else if (c->type == CMD_TRIANGLE) {
        int neg = 0;
        known = 1;
        for (i = 0; i < 3 && known; i++) {
            int32_t a, b;
            known = Gs_StqTexel(v[i].s, v[i].q, d->lw, &a) && Gs_StqTexel(v[i].t, v[i].q, d->lh, &b);
            neg += (int)(v[i].q >> 31);
            u0 = i == 0 || a < u0 ? a : u0;
            u1 = i == 0 || a > u1 ? a : u1;
            t0 = i == 0 || b < t0 ? b : t0;
            t1 = i == 0 || b > t1 ? b : t1;
        }
        known = known && (neg == 0 || neg == 3);
        u0 -= 32, u1 += 32, t0 -= 32, t1 += 32;
    }
    self_axis(d->wms, d->tw, d->minu, d->maxu, known, u0, u1, d->filter != 0, &u[0], &u[1]);
    self_axis(d->wmt, d->th, d->minv, d->maxv, known, t0, t1, d->filter != 0, &t[0], &t[1]);
}

/* (only where self_may) */
static int self_source(const Draw *d, const Cmd *c, int rt) {
    const Rt *r = &sRt[rt];
    int u[2], t[2];
    prim_texels(d, c, u, t);
    return u[0] >= 0 && u[1] <= r->w - 1 && t[0] >= 0 && t[1] <= (int)r->rows - 1 ? rt : -1;
}

/* ---- T39: texture packs ---- */

/* Replacement i as a GL texture, uploaded when the worker has decoded it (0 until then, or none). */
static GpuTex tp_texture(int i) {
    uint8_t *px;
    int w, h, r;
    if (i >= sTpTexN) {
        int n = Tp_Count();
        GpuTex *t = realloc(sTpTex, (size_t)n * sizeof *t);
        uint8_t *g = t != NULL ? realloc(sTpGone, (size_t)n) : NULL;
        if (t == NULL || g == NULL) {
            sTpTex = t != NULL ? t : sTpTex;
            return 0;
        }
        memset(t + sTpTexN, 0, (size_t)(n - sTpTexN) * sizeof *t);
        memset(g + sTpTexN, 0, (size_t)(n - sTpTexN));
        sTpTex = t;
        sTpGone = g;
        sTpTexN = n;
        if (i >= n) {
            return 0;
        }
    }
    if (sTpTex[i] != 0 || sTpGone[i]) {
        return sTpTex[i];
    }
    r = Tp_Take(i, &px, &w, &h);
    if (r < 0) {
        sTpGone[i] = 1;
    }
    if (r <= 0) {
        return 0;
    }
    flush(FL_PACK); /* the unit and the binding change */
    sTpTex[i] = gpu->texCreate(GPU_RGBA8, w, h, px);
    gpu->texSampling(sTpTex[i], GPU_LINEAR_MIPMAP, GPU_REPEAT);
    gpu->texMipmaps(sTpTex[i]);
    Tp_Free(px);
    sTpGone[i] = 1;
    sTpStat.uploads++;
    return sTpTex[i];
}

/* The texture pack's part in a textured primitive from GS memory: the texture named (dumped when new) and its
   replacement's GL texture, 0 none. Only reads GS memory's CPU copy; textures in pages the GPU drew are not named. */
static GpuTex tp_lookup(const Draw *d, int palRow, uint32_t *s10, uint32_t *s11) {
    static struct { uint64_t k0, k1, k2, clock; GpuTex tex; int slot; } last;
    uint64_t k0 = (uint64_t)(d->tbp & 0x3FFF) | (uint64_t)(d->tbw & 63) << 14 | (uint64_t)(d->tpsm & 63) << 20 |
                  (uint64_t)(d->lw & 15) << 26 | (uint64_t)(d->lh & 15) << 30 | (uint64_t)(d->wms & 3) << 34 | (uint64_t)(d->wmt & 3) << 36 |
                  (uint64_t)(d->minu & 1023) << 38 | (uint64_t)(d->maxu & 1023) << 48;
    uint64_t k1 = (uint64_t)(d->minv & 1023) | (uint64_t)(d->maxv & 1023) << 10, k2 = 0;
    const uint32_t *pal = NULL;
    TpSlot *t;
    uint32_t w, h;
    int i;

    if (d->tbits <= 8) {
        if (sPalGpu[palRow]) {
            sTpStat.gpuClut++;
            return 0;
        }
        pal = sPal[palRow];
        if (sPalXxh[palRow] == 0) {
            sPalXxh[palRow] = Tp_Hash(pal, (d->tbits == 8 ? 256 : 16) * 4) | 1; /* the key only */
        }
        k2 = sPalXxh[palRow];
    } else if (d->tbits != 32) {
        k1 |= (uint64_t)((d->ta0 & 255) | (d->ta1 & 255) << 8 | (d->aem & 1) << 16) << 20;
    }
    if (last.slot >= 0 && last.k0 == k0 && last.k1 == k1 && last.k2 == k2 && last.clock == sGenClock && sTpSlot[last.slot].used) {
        *s10 = sTpSlot[last.slot].s10;
        *s11 = sTpSlot[last.slot].s11;
        return last.tex;
    }
    h = (uint32_t)((k0 ^ k0 >> 32) * 2654435761u ^ (k1 ^ k2 ^ k2 >> 32) * 2246822519u);
    t = &sTpSlot[(h ^ h >> 15) & (TP_SLOTS - 1)];
    if (t->used && t->k0 == k0 && t->k1 == k1 && t->k2 == k2 && t->stamp != sGenClock) { /* named before: are its pages unchanged? */
        for (w = 0; w < 16 && t->used; w++) {
            uint32_t bits = t->pages[w];
            while (bits != 0) {
                int p = (int)(w * 32 + (uint32_t)__builtin_ctz(bits));
                bits &= bits - 1;
                if (sPageGen[p] > t->stamp) {
                    t->used = 0;
                    break;
                }
            }
        }
    }
    if (!t->used || t->k0 != k0 || t->k1 != k1 || t->k2 != k2) {
        TpName n;
        memset(t, 0, sizeof *t);
        t->used = 1;
        t->k0 = k0;
        t->k1 = k1;
        t->k2 = k2;
        t->stamp = sGenClock;
        t->repl = -1;
        Tp_Rect(d, &n); /* the texels a name covers: TW x TH, or the CLAMP region (the game's atlases) */
        Gs_PagesOf(t->pages, d->tbp, d->tbw, d->tpsm, n.x0, n.x0 + n.w - 1, n.y0, n.y0 + n.h - 1);
        t->named = 1;
        for (w = 0; w < 16; w++) {
            uint32_t bits = t->pages[w];
            while (bits != 0) {
                int p = (int)(w * 32 + (uint32_t)__builtin_ctz(bits));
                bits &= bits - 1;
                t->named &= (sPageDrawn[p] & psm_bytes(d->tpsm)) == 0;
            }
        }
        for (i = 0; i < MAX_RT && t->named; i++) { /* drawn by the game (render to texture), not a pack's */
            t->named = !drew_over(i, t->pages, psm_bytes(d->tpsm));
        }
        if (t->named) { /* an upload into pages the GPU drew leaves its other bytes there (issue 11, sCpuBits) */
            sCause = 0;
            readback(t->pages, psm_bytes(d->tpsm));
            t->stamp = sGenClock; /* (the read back changed nothing the name depends on) */
        }
        if (!t->named) {
            sTpStat.drawn++;
        } else if (!Tp_Name(Gs_Vram(), d, pal, &n)) {
            sTpStat.other++;
            t->named = 0;
        } else {
            sTpStat.named++;
            t->s10 = 1u | n.x0 << 1 | n.w << 12;
            t->s11 = n.y0 | n.h << 12;
            t->repl = sTpRepl ? Tp_Find(&n) : -1;
            if (t->repl == -2) { /* the replacements folder is still being read: name it again next time */
                t->repl = -1;
                t->used = 0;
            }
            if (sTpDump) {
                Tp_Dump(Gs_Vram(), d, pal, &n);
            }
        }
    }
    last.k0 = k0;
    last.k1 = k1;
    last.k2 = k2;
    last.clock = sGenClock;
    last.slot = (int)(t - sTpSlot);
    last.tex = t->repl >= 0 ? tp_texture(t->repl) : 0;
    *s10 = t->s10;
    *s11 = t->s11;
    if (last.tex == 0 && t->repl >= 0 && !sTpGone[t->repl]) {
        last.slot = -1; /* not decoded yet: ask again next time */
    }
    return last.tex;
}

/* The texels texel() of kDrawFs may read along one axis after its wrap mode: start and count. */
static void tc_axis(uint32_t wm, uint32_t l, uint32_t mn, uint32_t mx, uint32_t *o, uint32_t *n) {
    uint32_t size = 1u << (l < 10 ? l : 10);
    if (wm <= 1) { /* REPEAT, CLAMP */
        *o = 0;
        *n = size;
    } else if (wm == 2) { /* REGION_CLAMP: between MIN and MAX (either way round) */
        *o = mn < mx ? mn : mx;
        *n = (mn < mx ? mx - mn : mn - mx) + 1;
    } else { /* REGION_REPEAT: (u & MSK) | FIX */
        *o = mx;
        *n = (mn | mx) - mx + 1;
    }
}

/* Every entry dropped and the atlas empty again, after the queued draws that read it. */
static void tc_reset(void) {
    int c;
    flush(FL_TCRESET);
    memset(sTcSlot, 0, TC_SLOTS * sizeof *sTcSlot);
    for (c = 0; c < 11; c++) {
        sTcShelf[c].y = -1;
    }
    sTcNextY = 0;
    sTcLast.slot = -1;
    sTcGen++;
}

/* A w x h rectangle of the atlas: on the open shelf of its height class, or a new one; 0 when the atlas is full. */
static int tc_place(int w, int h, int *ax, int *ay) {
    int c = 0;
    while ((1 << c) < h) {
        c++;
    }
    if (sTcShelf[c].y < 0 || sTcShelf[c].x + w > sTcW) {
        if (sTcNextY + (1 << c) > sTcH) {
            return 0;
        }
        sTcShelf[c].y = sTcNextY;
        sTcShelf[c].x = 0;
        sTcNextY += 1 << c;
    }
    *ax = sTcShelf[c].x;
    *ay = sTcShelf[c].y;
    sTcShelf[c].x += w;
    return 1;
}

/* A textured primitive from GS memory reads its texture from the cache: s2.y of its state record (see kDrawVs), 0 when
   it reads GS memory (the cache off, a texture in a target's pages, too large). Queued draws read an entry until the
   next flush: one decoded again while they wait flushes them first (pages only change after a flush, so this is not
   expected), and the atlas starts again only after a flush. */
/* The parts of a texture's cache key that come from its registers alone (tc_lookup adds the CLUT row's part): made
   once for a run of primitives with the same registers (sSame). */
typedef struct TcKeys {
    uint64_t k0, k1;
    uint32_t x0, y0, w, h;
} TcKeys;

static void tc_keys(const Draw *d, TcKeys *q) {
    q->k0 = (uint64_t)(d->tbp & 0x3FFF) | (uint64_t)(d->tbw & 63) << 14 | (uint64_t)(d->tpsm & 63) << 20;
    tc_axis(d->wms & 3, d->lw & 15, d->minu & 1023, d->maxu & 1023, &q->x0, &q->w);
    tc_axis(d->wmt & 3, d->lh & 15, d->minv & 1023, d->maxv & 1023, &q->y0, &q->h);
    q->k1 = (uint64_t)q->x0 | (uint64_t)q->y0 << 11 | (uint64_t)q->w << 22 | (uint64_t)q->h << 33;
}

/* DECAL takes alpha from the texture alone. Bilinear filtering cannot lower it below the smallest tap.
   Test the draw state on hits too: it isn't part of the texture key. */
static int decal_ge128(const Draw *d) {
    return d->tcc && d->tfx == 1 && d->atst == 5 && d->aref == 128;
}

/* An unused CLUT entry below 128 need not force a second pass. Check at most one page's worth of indices
   per decode, never waiting for the GPU. Aligned PSMT8 blocks are contiguous in GS memory: the order of
   the 256 indices inside a block does not matter here. */
static int tc_alpha128(const Draw *d, int palRow, const TcKeys *q) {
    const uint16_t *tab;
    const uint8_t *vram;
    const uint32_t *pal;
    uint32_t x, y, i;
    if (d->tpsm != 0x13 || !d->atest || !decal_ge128(d) || sPalGpu[palRow] || sPalA[palRow][0] >= 128 ||
        ((q->x0 | q->y0 | q->w | q->h) & 15) || q->w * q->h > 8192) {
        return 0;
    }
    tab = Gs_PageTable(3);
    vram = (const uint8_t *)Gs_Vram();
    pal = sPal[palRow];
    for (y = q->y0; y < q->y0 + q->h; y += 16) {
        for (x = q->x0; x < q->x0 + q->w; x += 16) {
            uint32_t page = (y >> 6) * (d->tbw >> 1) + (x >> 7);
            uint32_t block = (d->tbp + page * 32 + (tab[(y & 63) * 128 + (x & 127)] >> 8)) & 0x3FFF;
            if (sGpuNewer[block >> 5]) {
                return 0;
            }
            for (i = 0; i < 256; i++) {
                if (!(pal[vram[block * 256 + i]] & 0x80000000u)) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static uint32_t tc_lookup(const Draw *d, int palRow, const TcKeys *q, int rt) {
    uint32_t x0 = q->x0, y0 = q->y0, w = q->w, h = q->h, i, hash;
    uint64_t k0 = q->k0, k1 = q->k1, k2 = 0;
    TcSlot *t;
    int stale = 0;

    if (d->tbits <= 8) { /* the CLUT row's entries (rows are made again for the same entries); made on the GPU: the row */
        k2 = sPalGpu[palRow] ? 1ull << 63 | (uint64_t)sPalEpoch << 16 | (uint64_t)palRow : sPalSum[palRow] & ~(1ull << 63);
    } else if (d->tbits != 32) {
        k2 = (uint64_t)((d->ta0 & 255) | (d->ta1 & 255) << 8 | (d->aem & 1) << 16);
    }
    if (sTcLast.slot >= 0 && sTcLast.k0 == k0 && sTcLast.k1 == k1 && sTcLast.k2 == k2 && sTcLast.clock == sGenClock) {
        t = &sTcSlot[sTcLast.slot];
    } else {
        hash = (uint32_t)((k0 ^ k0 >> 32) * 2654435761u ^ (k1 ^ k1 >> 32) * 2246822519u ^ (k2 ^ k2 >> 32) * 3266489917u);
        t = &sTcSlot[(hash ^ hash >> 15) & (TC_SLOTS - 1)];
        if (!t->used || t->k0 != k0 || t->k1 != k1 || t->k2 != k2) { /* new (another texture's slot: its rectangle stays
                                                                         taken until the atlas starts again) */
            memset(t, 0, sizeof *t);
            t->used = 1;
            t->k0 = k0;
            t->k1 = k1;
            t->k2 = k2;
            Gs_PagesOf(t->pages, d->tbp, d->tbw, d->tpsm, x0, x0 + w - 1, y0, y0 + h - 1);
            stale = 1;
        } else if (t->checked != sGenClock) { /* are its pages unchanged? */
            for (i = 0; i < 16 && !stale; i++) {
                uint32_t bits = t->pages[i];
                while (bits != 0) {
                    int pg = (int)(i * 32 + (uint32_t)__builtin_ctz(bits));
                    bits &= bits - 1;
                    if (sPageGen[pg] > t->stamp) {
                        stale = 1;
                        break;
                    }
                }
            }
        }
        if (stale) {
            sTcGen++;
            t->direct = t->inRt = 0;
            for (i = 0; i < MAX_RT && !t->direct; i++) { /* drawn by the game: read as it changes, from GS memory */
                int in = sRt[i].used && set_overlaps(sRt[i].pages, t->pages);
                /* TTT_GS_TEXTARGET 1 and up: decoded too while no target is drawing its pages (the target this
                   primitive draws into, or one drawn since its last resolve), as a resolve of them changes its pages */
                t->direct = in && (sTcTarget == 0 || (int)i == rt || sRt[i].dirty);
                t->inRt |= in;
            }
            if (!t->direct && !t->placed) {
                if (!tc_place((int)w, (int)h, &t->ax, &t->ay)) {
                    TcSlot keep = *t;
                    tc_reset();
                    sTcStat.resets++;
                    *t = keep;
                    if (!tc_place((int)w, (int)h, &t->ax, &t->ay)) { /* larger than the atlas */
                        t->direct = 1;
                    }
                }
                t->placed = !t->direct;
                t->w = (int)w;
                t->h = (int)h;
            }
            if (!t->direct) {
                t->alpha128 = tc_alpha128(d, palRow, q);
                if (t->flushes == sFlushes && sNb != 0) {
                    flush(FL_TCREDECODE);
                }
                push();
                pal_upload();
                GK_IN(GK_DECODE);
                gpu->target(sTcTex, 0);
                gpu->viewport(0, 0, sTcW, sTcH);
                USE(HWP_TEXDECODE, sTexDecodeP);
                plain_state();
                sTexDecodeP.td[0] = (uint32_t)k0;
                sTexDecodeP.td[1] = pal_key(palRow);
                sTexDecodeP.td[2] = (uint32_t)((d->ta0 & 255) | (d->ta1 & 255) << 8 | (d->aem & 1) << 16);
                sTexDecodeP.td[3] = x0 | y0 << 16;
                sTexDecodeP.to[0] = t->ax;
                sTexDecodeP.to[1] = t->ay;
                rect_pass(&sTexDecodeP, t->ax, t->ay, t->ax + t->w, t->ay + t->h, sTcW, sTcH);
                GK_OUT();
                sTcStat.decodes++;
                sTcStat.texels += (uint64_t)w * h;
                sTcStat.rtDecodes += (uint32_t)t->inRt;
                sTcStat.rtTexels += t->inRt ? (uint64_t)w * h : 0;
            }
            t->stamp = sGenClock;
        }
        t->checked = sGenClock;
        sTcLast.k0 = k0;
        sTcLast.k1 = k1;
        sTcLast.k2 = k2;
        sTcLast.clock = sGenClock;
        sTcLast.slot = (int)(t - sTcSlot);
    }
    if (t->direct) {
        return 0;
    }
    sTcStat.hits += !stale;
    sTcDrawn = t;
    return 1u << 31 | (uint32_t)(t->ax - (int)x0 + 1024) | (uint32_t)(t->ay - (int)y0 + 1024) << 13;
}

/* TTT_GS_TEXTARGET 2: a texture whose pages a target is drawing reads GS memory (tc_lookup). When it is another colour
   target's buffer (the same base and width: the game reading a finished frame while it draws the next picture, as its
   flicker filter does) and the texels primitive c reads (prim_texels) lie inside that target, an entry of the target's
   rectangle alone serves it: its pages are that target's, decoded again after a resolve of them. 0: GS memory. */
static uint32_t tc_narrow(const Draw *d, const Cmd *c, int palRow, const TcKeys *q, int rt) {
    const Rt *r = NULL;
    TcKeys n;
    int i, u[2], t[2];
    uint32_t x1, y1;
    for (i = 0; i < MAX_RT && r == NULL; i++) {
        if (sRt[i].used && !sRt[i].depth && i != rt && sRt[i].bp == d->tbp && sRt[i].bw == (d->tbw != 0 ? d->tbw : 1u)) {
            r = &sRt[i];
        }
    }
    if (r == NULL) {
        return 0;
    }
    x1 = q->x0 + q->w < (uint32_t)r->w ? q->x0 + q->w : (uint32_t)r->w;
    y1 = q->y0 + q->h < r->rows ? q->y0 + q->h : r->rows;
    if (q->x0 >= x1 || q->y0 >= y1) {
        return 0;
    }
    prim_texels(d, c, u, t);
    if (u[0] < (int)q->x0 || u[1] >= (int)x1 || t[0] < (int)q->y0 || t[1] >= (int)y1) {
        return 0;
    }
    n = *q;
    n.w = x1 - q->x0;
    n.h = y1 - q->y0;
    n.k1 = (uint64_t)n.x0 | (uint64_t)n.y0 << 11 | (uint64_t)n.w << 22 | (uint64_t)n.h << 33;
    return tc_lookup(d, palRow, &n, rt);
}

/* A sprite that covers the first or the last pixel of a widescreen target's row (w wide, margins m) goes on to the
   margin's edge; with UV (a copy of a widescreen target) U goes on at the same rate (negative U: the snapshot's left
   margin). 1 when it changed (o: the two vertices). */
static int extend_sprite(const Vtx *v, Vtx *o, int w, int m, int uv) {
    int a = v[0].x <= v[1].x ? 0 : 1, b = 1 - a, ch = 0;
    int64_t dx = (int64_t)v[b].x - v[a].x, du = (int64_t)v[b].u - v[a].u;
    o[0] = v[0];
    o[1] = v[1];
    if (dx <= 0) {
        return 0;
    }
    if (v[a].x <= 0) {
        int32_t nx = -m * 16;
        if (uv) {
            o[a].u = v[a].u - (int32_t)(du * (v[a].x - nx) / dx);
        }
        o[a].x = nx;
        ch = 1;
    }
    if (v[b].x > (w - 1) * 16) { /* it covers the last pixel (the game's copies end at w - 0.5) */
        int32_t nx = (w + m) * 16;
        if (uv) {
            o[b].u = v[b].u + (int32_t)(du * (nx - v[b].x) / dx);
        }
        o[b].x = nx;
        ch = 1;
    }
    return ch;
}

/* A sprite's edges on whole pixels, UV moved with them (scaled targets): it covers the GS pixels it covers at 1x and
   no part of a pixel more or less, so that sprites side by side (the game's copies in 64-pixel strips from x.0 to
   x+63.5) leave no gap between them at a finer scale. One axis: positions p (12.4), texels t (10.4). */
static void align_axis(int32_t *p0, int32_t *p1, int32_t *t0, int32_t *t1, int uv) {
    int32_t *a = *p0 <= *p1 ? p0 : p1, *b = a == p0 ? p1 : p0, *ta = a == p0 ? t0 : t1, *tb = a == p0 ? t1 : t0;
    int64_t d = (int64_t)*b - *a, dt = (int64_t)*tb - *ta;
    int32_t na = (*a + 15) & ~15, nb = (*b + 15) & ~15;
    if (d <= 0) {
        return;
    }
    if (uv) {
        *ta += (int32_t)(dt * (na - *a) / d);
        *tb += (int32_t)(dt * (nb - *b) / d);
    }
    *a = na;
    *b = nb;
}

/* The margin each side of a 640 x 448 picture for a display aspect ratio, in GS pixels as the window shows them
   (square): "16:9" 78, "21:9" 203, else 0 (4:3: the game's picture as before T37). */
int Hw_AspectMargin(const char *aspect) {
    int num = 0, den = 1;
    if (strcmp(aspect, "16:9") == 0) {
        num = 16;
        den = 9;
    } else if (strcmp(aspect, "21:9") == 0) {
        num = 21;
        den = 9;
    }
    return num == 0 ? 0 : (448 * num / den - 640 + 1) / 2;
}

/* The horizontal scale of the wider camera and of the 2D for a display aspect, in 1/65536: the 640 x 448 picture
   (shown with square pixels, 10:7) over a num:den window, 640 * den / (448 * num); 4:3 and anything else 1. */
int32_t Hw_AspectSqueezeQ16(const char *aspect) {
    int num = 0, den = 1;
    if (strcmp(aspect, "16:9") == 0) {
        num = 16;
        den = 9;
    } else if (strcmp(aspect, "21:9") == 0) {
        num = 21;
        den = 9;
    }
    return num == 0 ? 65536 : (int32_t)((65536LL * 640 * den + 448 * num / 2) / (448 * num));
}

static inline void vtx_set(GpuVtx *o, int32_t x, int32_t y, uint32_t z, uint32_t rgba, uint32_t s, uint32_t t, uint32_t q, uint32_t fog,
                           uint32_t state) {
    o->x = x;
    o->y = y;
    o->z = z;
    o->rgba = rgba;
    o->s = s;
    o->t = t;
    o->q = q;
    o->fog = fog;
    o->state = state;
}

/* Whether state record st differs from the newest one (memcmp's answer, inline). */
static int state_new(const uint32_t *st) {
    const uint32_t *l;
    uint32_t diff = 0;
    int i;
    if (sNs == 0) {
        return 1;
    }
    l = sS[sNs - 1];
    for (i = 0; i < 12; i++) {
        diff |= st[i] ^ l[i];
    }
    return diff != 0;
}

static void early_present(int t);
static GsField sField; /* the field of the flicker filter's last copy, in order with the drawing (early presents) */

/* Most primitives come with the registers of the one before them (the triangles of a strip, the sprites of a line of
   text: 79% in a fight). What prim() makes of the registers alone is kept for the next primitive with the same Draw,
   byte for byte, and each part taken again only where its own lookup would answer the same: the targets while none
   came, went or changed (sRtGen: rt_get's last answers stand); the snapshot source and self_may, which read only
   the targets and the video options; the keys of the texture lookups; the CLUT row while the key pal_row's first test
   compares stands (sPalKeySet) and the CLUT buffer's content is the same (pal_row's own test then); the
   fixed-function key for the same kind and alpha test outcome (its counts of approximations still count each
   primitive); the state record for the same inputs. A primitive the front end marked `same` (Cmd.same: no register
   its Draw reads got a new value since the last primitive) carries no Draw: its Draw is the last one, sSame->d (kept
   whatever happens to the rest), and it needs no comparison.
   The last few Draws are kept so (SAME_WAYS): a multi-pass material draws each small piece once per pass, so the
   registers cycle through two to four Draws (Ogre's stage: 97% of the changes go back to one of the last four). A CLUT
   load comes before each piece and changes only the CLUT row, which is looked up again; the Draws' clutVer is not read
   here and is left out of the comparison. Any other command drops them all (exec_other). */
enum { SAME_TEX = 1, SAME_PAL = 2, SAME_ST = 4, SAME_KEY = 8, SAME_TC = 16 };
#define SAME_WAYS 4
typedef struct Same {
    int valid, has;         /* has: the SAME_* parts made since the registers changed */
    uint32_t rtGen, palSet;
    int rt, zrt;
    int snap, selfMay;      /* snap_source's answer, self_may's */
    HazKeys haz;
    TcKeys tc;
    uint32_t tcRes, tcPal, tcEpoch, tcGen; /* tc_lookup's answer for CLUT row tcPal (of sPalEpoch tcEpoch), as of */
    uint64_t tcClock;       /* sGenClock tcClock and sTcGen tcGen (it stands while they do: SAME_TC), its entry */
    TcSlot *tcSlot;
    int stRow, stOut, stWide, stSrc; /* the state record st's inputs: CLUT row, a known alpha test outcome, widescreen, */
    uint32_t stTc;          /* snapshot source, texture cache entry */
    uint32_t st[12];        /* the state record */
    uint32_t stAt;          /* sStPushes after the last primitive with it (then the newest record) */
    uint32_t used;          /* when same_way last chose it */
    int kind, outcome;      /* k's arguments */
    Key k;
    int kStatAny;
    uint32_t kStat[5];      /* what key_of added to the counts of C = Ad, PABE, COLCLAMP 0, FBMSK bytes and DATE */
    Draw d;
} Same;
static Same sSameW[SAME_WAYS], *sSame = &sSameW[0]; /* sSame: the last primitive's */
static uint32_t sStPushes;  /* state records written into sS so far */

/* Whether two primitives' registers are the same (memcmp's answer: the whole Draw, its padding included). The raw
   registers come first, so different ones mostly differ within the first 96 bytes. */
static int draw_same(const Draw *a, const Draw *b) {
    const uint64_t *p = (const uint64_t *)(const void *)a, *q = (const uint64_t *)(const void *)b;
    uint64_t diff = 0;
    size_t i;
    _Static_assert(sizeof(Draw) % 8 == 0 && sizeof(Draw) > 96, "Draw: whole 64-bit words");
    for (i = 0; i < 12; i++) {
        diff |= p[i] ^ q[i];
    }
    if (diff != 0) {
        return 0;
    }
    for (; i < sizeof(Draw) / 8; i++) {
        diff |= p[i] ^ q[i];
    }
    return diff == 0;
}

/* The way that holds Draw d (its clutVer apart), else the least recently used one, taken for d (made again: valid 0). */
static Same *same_way(const Draw *d) {
    static uint32_t clock;
    Same *s, *old = &sSameW[0];
    int w;
    for (w = 0; w < SAME_WAYS; w++) {
        s = &sSameW[w];
        s->d.clutVer = d->clutVer;
        if (s != sSame && draw_same(d, &s->d)) {
            s->used = ++clock;
            return s;
        }
        old = s->used < old->used ? s : old;
    }
    old->d = *d;
    old->valid = 0;
    old->used = ++clock;
    return old;
}

/* Frame skip (a window thread behind). A window picture is the display buffer as the flicker filter's copy left it,
   and the game makes that copy first thing after a VBlank, from the frame it drew in the VBlank before: a picture holds
   the primitives of its own VBlank and of the one before. While two pictures newer than the one being drawn are
   already queued, neither it nor the next will be shown (show), so its primitives are left out, but only those
   drawing into a target drawn for each of the last two pictures as well (the frame, its auxiliary textures and the
   display buffer, redrawn whole for every picture): a target drawn once (a texture made at a stage's start) is always
   drawn. Those two pictures are then not presented, and the third is whole again: with one VBlank in four left out,
   every other picture of the 20 stages' fights is byte-identical (TTT_GL_SKIP=test, tests/test_port_window.py). Skipping
   starts only within 25 ms of the last present, so a window thread that never catches up still presents (show's own
   rule); a PC that keeps up has no newer picture queued and skips nothing. Off by default: on the i3 with the VU1
   programs in C (the window thread then behind more often) whole black pictures flashed on screen with it, which the
   dumps (test mode starts skipping at a picture's start, the real rule part way) never showed. TTT_GL_SKIP=1 turns it
   on; never with dumps (every picture is compared) or states. */
#define FS_TARGETS 16
static struct {
    int on;            /* -1 until decided; 2: TTT_GL_SKIP=test */
    int skipping;      /* this picture's primitives are being left out */
    int stale;         /* pictures still to come that hold primitives left out (not presented) */
    uint32_t tick;     /* primitives since the last look at the queue */
    uint32_t fbp[FS_TARGETS], n, last;
    uint8_t hist[FS_TARGETS], now[FS_TARGETS]; /* drawn for the last pictures (bit 0: the last one); for this one */
    int lastIdx;
    uint64_t prims;    /* primitives left out */
    uint32_t pics;     /* pictures whose primitives were left out */
    uint32_t picsPaced; /* ... from TTT_PACE_FROM on (the timed part of a run) */
} sFs = {-1};

static void fs_init(void) {
    const char *e = getenv("TTT_GL_SKIP");
    if (e != NULL && strcmp(e, "test") == 0) {
        sFs.on = 2; /* port tests: the VBlanks after 4n + 1 left out, whatever the queue, dumps too */
    } else {
        /* (TTT_DUMP itself: Gs_DumpDir is set at the GS thread's first VBlank, which this thread can get ahead of) */
        const char *dump = getenv("TTT_DUMP");
        sFs.on = e != NULL && strcmp(e, "1") == 0 && (dump == NULL || *dump == 0) && getenv("TTT_SYNCTEST") == NULL &&
                 getenv("TTT_ROLLBACK") == NULL && getenv("TTT_SAVESTATE") == NULL && getenv("TTT_LOADSTATE") == NULL;
    }
    sFs.lastIdx = -1;
}

/* Whether a primitive into the target at fbp is left out (and notes the target as drawn for this picture). */
static int fs_skip(uint32_t fbp) {
    int i = sFs.lastIdx;
    if (i < 0 || sFs.last != fbp) {
        uint32_t k;
        for (k = 0; k < sFs.n && sFs.fbp[k] != fbp; k++) {
        }
        if (k == sFs.n) {
            if (k == FS_TARGETS) {
                return 0; /* (more targets than kept: drawn) */
            }
            sFs.fbp[sFs.n++] = fbp;
            sFs.hist[k] = 0;
        }
        i = sFs.lastIdx = (int)k;
        sFs.last = fbp;
    }
    sFs.now[i] = 1;
    if (!sFs.skipping && sFs.on == 1 && (++sFs.tick & 31) == 0 && Gs_GlShowsQueued() >= 3 && sBlitNs != 0 &&
        now_ns() - sBlitNs < 25000000ull) {
        sFs.skipping = 1;
        sFs.pics++;
        sFs.picsPaced += sPaceOn;
    }
    return sFs.skipping && (sFs.hist[i] & 3) == 3;
}

/* At each window picture (of VBlank `vblank`): whether it holds primitives left out (it is then not presented); the
   next picture starts. */
static int fs_picture(uint32_t vblank) {
    int was;
    uint32_t k;
    for (k = 0; k < sFs.n; k++) {
        sFs.hist[k] = (uint8_t)(sFs.hist[k] << 1 | sFs.now[k]);
        sFs.now[k] = 0;
    }
    if (sFs.skipping) {
        sFs.stale = 2;
    }
    was = sFs.stale > 0;
    sFs.stale -= was;
    sFs.skipping = sFs.on == 2 && vblank % 4 == 1;
    sFs.pics += sFs.on == 2 && sFs.skipping;
    sFs.tick = 0;
    return was;
}

static void prim(const Cmd *c) {
    Same *s = sSame;
    const Draw *d = c->same ? &s->d : &c->u.prim.d;
    const Vtx *v = c->u.prim.v;
    int kind = c->type == CMD_LINE ? 1 : c->type == CMD_POINT ? 2 : 0, nv = c->type == CMD_TRIANGLE ? 3 : c->type == CMD_POINT ? 1 : 2;
    int outcome = 0, newState, rt, zrt = -1, palRow = 0, need = c->type == CMD_SPRITE ? 6 : 3, bx0, bx1, by0, by1;
    int proven = 0;
    int src = -1, wide = 0, present = 0;
    GpuTex repl = 0;
    uint32_t replS[2] = {0, 0}, tc = 0, alo = 0, ahi = 255;
    Key k;
    Vtx ext[2], sq[3];

    sCause = 4;
    if (c->type == CMD_SPRITE) {
        Gs_FieldSprite(&sField, d, v);
    }
    if (!c->same) {
        s->d.clutVer = d->clutVer;
        if (!draw_same(d, &s->d)) {
            s = sSame = same_way(d);
        }
    }
    if (sFs.on != 0) {
        if (sFs.on < 0) {
            fs_init();
        }
        if (sFs.on > 0 && fs_skip(d->fbp)) {
            sFs.prims++;
            return;
        }
    }
    if (s->valid && s->rtGen == sRtGen) {
        rt = s->rt;
        zrt = s->zrt;
    } else {
        uint32_t rows = (uint32_t)d->scy1 + 1, fpsm = d->fpsm;
        int zneed = (d->ztest && d->ztst != 1) || d->zwrite, overlap = 0;
        if (fpsm != 0x00 && fpsm != 0x01 && fpsm != 0x02 && fpsm != 0x0A) {
            fpsm = 0x00; /* the formats inside a 32-bit pixel: drawn as 32 bits */
        }
        rt = rt_get(0, d->fbp, d->fbw, fpsm, rows);
        if (zneed) {
            zrt = rt_get(1, d->zbp, d->fbw, d->zpsm, rows);
            if (!sRt[rt].used || sRt[rt].bp != d->fbp || sRt[rt].depth) { /* the depth buffer lies over the frame */
                sGlStat.overlapZ++;
                rt_drop(zrt);
                zrt = -1;
                rt = rt_get(0, d->fbp, d->fbw, fpsm, rows);
                overlap = 1; /* (made and dropped again for each such primitive: not kept) */
            }
        }
        s->valid = !overlap;
        s->has = 0;
        s->rtGen = sRtGen;
        s->rt = rt;
        s->zrt = zrt;
    }
    if (sCopyPend >= 0 && rt != sCopyPend) { /* the game copied its frame into the display buffer: the next frame begins */
        int t = sCopyPend;
        sCopyPend = -1;
        if (sLowLat && !sEarlyShown) {
            early_present(t);
        }
    }
    if (d->tex) {
        int self;
        if (!(s->has & SAME_TEX)) {
            s->snap = snap_source(d);
            s->selfMay = self_may(d, rt);
            haz_keys(d, &s->haz);
            tc_keys(d, &s->tc);
            s->has |= SAME_TEX;
        }
        src = s->snap;
        self = src < 0 && s->selfMay ? self_source(d, c, rt) : -1;
        if (texture_hazard(d, c, src, self, &s->haz)) {
            src = self; /* its snapshot, not a resolve (issue 12) */
        }
        if (d->tbits <= 8) {
            if ((s->has & SAME_PAL) && s->palSet == sPalKeySet && sPalKey.row >= 0 && sPalKey.ver == sClutHash) {
                palRow = sPalKey.row; /* pal_row's first test, on the fields of these registers */
            } else {
                palRow = pal_row(d);
                s->palSet = sPalKeySet;
                s->has |= SAME_PAL;
            }
        }
        /* Strip connectors in the sword trail have two identical screen positions at any scale. They cover
           no samples: leave the snapshot dirty for the next real triangle rather than flushing and copying. */
        if (src == rt && c->type == CMD_TRIANGLE &&
            ((v[0].x == v[1].x && v[0].y == v[1].y) || (v[1].x == v[2].x && v[1].y == v[2].y) ||
             (v[2].x == v[0].x && v[2].y == v[0].y))) {
            sRt[rt].copyOf = 0;
            if (c->path == 1) {
                sVu1Pic = sFrame;
            }
            return;
        }
        if (src >= 0) {
            sSelfSnaps += src == self;
            snap_update(src);
        }
        if (sTpSlot != NULL && src < 0) {
            repl = tp_lookup(d, palRow, &replS[0], &replS[1]);
        }
        if (sTcOn && src < 0 && repl == 0) {
            if ((s->has & SAME_TC) && s->tcClock == sGenClock && s->tcGen == sTcGen && s->tcPal == (uint32_t)palRow &&
                s->tcEpoch == sPalEpoch) {
                tc = s->tcRes; /* tc_lookup's answer again: no page changed, no entry was made or dropped */
                if (tc != 0) {
                    sTcStat.hits++;
                    sTcDrawn = s->tcSlot;
                }
            } else {
                tc = tc_lookup(d, palRow, &s->tc, rt);
                if (tc == 0 && sTcTarget >= 2) {
                    tc = tc_narrow(d, c, palRow, &s->tc, rt); /* (by the vertices: not kept) */
                    s->has &= ~SAME_TC;
                } else {
                    s->tcRes = tc;
                    s->tcSlot = sTcDrawn;
                    s->tcPal = (uint32_t)palRow;
                    s->tcEpoch = sPalEpoch;
                    s->tcClock = sGenClock;
                    s->tcGen = sTcGen;
                    s->has |= SAME_TC;
                }
            }
            sTcStat.direct += tc == 0;
        }
    }
    /* The game's flicker filter: its frame (448 lines) copied into the display buffer (224) by UV sprites, two lines
       into one. The display buffer remembers whose snapshot it holds (video.deflicker 0 shows that one instead). */
    if (src >= 0 && src != rt && c->type == CMD_SPRITE && d->fst) {
        int dy = v[1].y - v[0].y, dv = v[1].v - v[0].v;
        dy = dy < 0 ? -dy : dy;
        dv = dv < 0 ? -dv : dv;
        if (dy > 0 && dv - 2 * dy <= 16 && 2 * dy - dv <= 16) {
            sRt[rt].copyOf = src + 1;
            sRt[rt].copyGen = sRt[src].snapGen;
            if (sCopyPend != rt) { /* a copy begins: the frame is finished */
                sCopyPend = rt;
                sCopyHits = 0;
                sEarlyShown = 0;
                if (sLowLat && !sDeflicker) {
                    early_present(rt); /* the frame itself is shown: present it now */
                }
            }
            /* with the filter, the copy's last cell (two passes over the last pixel) finishes the picture */
            if ((v[0].x > (sRt[rt].w - 1) * 16 || v[1].x > (sRt[rt].w - 1) * 16) &&
                (v[0].y > ((int)sRt[rt].rows - 1) * 16 || v[1].y > ((int)sRt[rt].rows - 1) * 16) && ++sCopyHits == 2) {
                present = sLowLat && !sEarlyShown;
            }
        } else {
            sRt[rt].copyOf = 0;
        }
    } else {
        sRt[rt].copyOf = 0;
    }
    /* Widescreen: what the game draws over the whole width also goes into the margins. Triangles, lines and points
       already lie there (the VU1 programs clip at the GS's coordinate range, not the screen): the scissor opens. A
       sprite at an edge goes on (untextured: clears, fades; a copy of a widescreen frame: its margins), other sprites
       (the HUD, menus' pictures) stay in the 4:3 middle. */
    if (sRt[rt].m > 0 && d->scx0 == 0 && d->scx1 >= sRt[rt].w - 1) {
        if (c->type != CMD_SPRITE) {
            wide = 1;
        } else if (!d->tex || (src >= 0 && d->fst && fresh(sRt[src].snapMgen))) {
            wide = extend_sprite(v, ext, sRt[rt].w, sRt[rt].m, d->tex);
        }
    }
    /* The wider camera: the 2D the processor draws (PATH2 / PATH3: the HUD, menus, text, effects placed on screen) comes
       back to its shape, squeezed toward the middle of a 640-wide target. Two kinds of screens:
       - a 3D scene (VU1 drew in this or the last window picture: the fights, the stage intros) fills the whole width:
         what is of the picture itself stays as it is, a copy of a target (the game's copies of its frame in strips,
         the flicker filter, the frame effects: they move the camera's picture), an untextured strip over the picture's
         height (clears and fades, drawn in 64-pixel strips) and any primitive reaching a side (full-screen shapes, a
         stage's sky picture);
       - a 2D screen (no VU1: the title, the menus, the selects, the loading, theater and option screens) shows as at
         4:3: what reaches a side (pictures over the whole width, bars) and its pictures in tall strips go to the middle
         too, and the display blacks out the picture's sides (also cutting what the processor's 3D draws beyond them, the arcade select's fighters).
       3D has the camera's shape already: VU1's (PATH1), and whatever the processor draws as 3D, with STQ coordinates
       (PRIM's FST bit clear) whether textured or not: its own 3D (the arcade select's fighters), the sprites it places
       in the world with the camera (smoke, lamps' glows, sparks) and the flat triangles of the sword's glow, laid at the
       projected blade (src/scene3d_c.c func_00350C40; squeezed, they stood off the blade toward the middle, issue 26).
       The 2D (the HUD, the menus, their bars and boxes) is drawn with UV coordinates (FST set), textured or not. */
    if (c->path == 1) {
        sVu1Pic = sFrame;
    }
    if (sSqueeze != 65536 && c->path != 1 && src < 0 && d->fst && sRt[rt].w == 640 && d->scx0 == 0 && d->scx1 >= 639) {
        int side = 0, tall, i;
        for (i = 0; i < nv; i++) {
            side |= v[i].x <= 0 || v[i].x >= 639 * 16;
        }
        tall = v[nv - 1].y - v[0].y >= 224 * 16 || v[0].y - v[nv - 1].y >= 224 * 16;
        if (c->type == CMD_SPRITE && !d->tex && tall) {
            side = 1;
        } else if (side && sVu1Pic + 1 < sFrame) {
            side = 0; /* what reaches a side of a 2D screen (no VU1 3D in this or the last window picture: the title, the
                         menus, the selects, the loading and theater screens; not a stage's sky) shows in the middle, as at
                         4:3: pictures over the whole width, the menus' bars with their faded ends; the picture's sides are
                         black (display: what the processor's 3D draws beyond it, the arcade select's fighters, is cut
                         there as the 4:3 screen's edge cut it) */
            sPillarPic = sFrame;
        }
        if (!side && c->type == CMD_SPRITE && d->tex && tall && sVu1Pic + 1 < sFrame) {
            sPillarPic = sFrame; /* (a 2D screen's picture in tall strips, the loading screens': black sides too) */
        }
        if (!side) {
            for (i = 0; i < nv; i++) {
                sq[i] = v[i];
                sq[i].x = 320 * 16 + (int32_t)(((int64_t)v[i].x - 320 * 16) * sSqueeze / 65536);
            }
            v = sq;
        }
    }
    if (c->type == CMD_SPRITE && (wide || sScale > 1)) {
        if (!wide) {
            ext[0] = v[0];
            ext[1] = v[1];
        }
        if (sScale > 1) {
            align_axis(&ext[0].x, &ext[1].x, &ext[0].u, &ext[1].u, d->tex && d->fst);
            align_axis(&ext[0].y, &ext[1].y, &ext[0].v, &ext[1].v, d->tex && d->fst);
        }
        v = ext;
    }
    if (wide) { /* drawn into the margins: they are shown with this picture */
        int i;
        for (i = 0; i < nv; i++) {
            if (v[i].x < 0 || v[i].x > sRt[rt].w * 16) {
                sRt[rt].mgen = sFrame;
                break;
            }
        }
    }
    if (d->atest || d->blend) {
        alpha_range(d, v, c->type, palRow, &alo, &ahi);
    }
    if (d->atest) {
        outcome = alpha_outcome(d->atst, d->aref, alo, ahi);
        if (!outcome && tc && sTcDrawn->alpha128 && decal_ge128(d)) {
            outcome = 1;
            proven = 1;
        }
        if (repl != 0 && d->tcc) {
            outcome = 0; /* the replacement's alpha is not known here: tested per pixel */
        }
    }
    if ((s->has & SAME_KEY) && s->kind == kind && s->outcome == outcome) {
        k = s->k;
        if (s->kStatAny) {
            sGlStat.ad += s->kStat[0];
            sGlStat.pabe += s->kStat[1];
            sGlStat.colclamp += s->kStat[2];
            sGlStat.fbmsk += s->kStat[3];
            sGlStat.date += s->kStat[4];
        }
    } else {
        uint32_t s0 = sGlStat.ad, s1 = sGlStat.pabe, s2 = sGlStat.colclamp, s3 = sGlStat.fbmsk, s4 = sGlStat.date;
        key_of(d, rt, zrt, kind, outcome, &k);
        s->kStat[0] = sGlStat.ad - s0;
        s->kStat[1] = sGlStat.pabe - s1;
        s->kStat[2] = sGlStat.colclamp - s2;
        s->kStat[3] = sGlStat.fbmsk - s3;
        s->kStat[4] = sGlStat.date - s4;
        s->kStatAny = (s->kStat[0] | s->kStat[1] | s->kStat[2] | s->kStat[3] | s->kStat[4]) != 0;
        s->k = k;
        s->kind = kind;
        s->outcome = outcome;
        s->has |= SAME_KEY;
    }
    k.src = src;
    k.repl = repl;
    k.prog = !d->tex || tc != 0 ? PROG_CACHED : src >= 0 ? PROG_SNAP : 0;
    if (!d->blend) {
        k.blend = 0; /* weights 1 and 0: the same as no blending */
        k.prog |= PROG_SINGLE;
    } else if (k.blend != 4) {
        int w = dst_weight(d, repl != 0 && d->tcc ? 255 : ahi); /* a replacement's alpha is not known here */
        if (w != 0) {
            k.blend |= w << 4;
            k.prog |= PROG_SINGLE;
        }
    }
    if (k.cmask == 0 && !k.dwrite) {
        return; /* writes nothing (every pixel fails, KEEP) */
    }
    if (sNv + sClippedVerts + (uint32_t)need > MAX_VERTS || sNs >= MAX_STATES || sNb >= MAX_BATCHES) {
        flush(FL_FULL);
    }
    if (tc != 0) {
        sTcDrawn->flushes = sFlushes; /* after the last flush: the primitive waits in this window */
    }
    same_depth(d, c, &k);
    /* The state record, made again only when one of its inputs changed (with a replacement always); the newest one
       already is it when the last primitive with these inputs left it newest (stAt: sStPushes then), else compared. */
    if ((s->has & SAME_ST) && s->stRow == (int)pal_key(palRow) && s->stOut == (outcome != 0) && s->stWide == wide &&
        s->stSrc == src && s->stTc == tc && repl == 0) {
        newState = sNs == 0 || s->stAt != sStPushes ? state_new(s->st) : 0;
    } else {
        uint32_t *st = s->st;
        state_of(d, (int)pal_key(palRow), st);
        if (outcome != 0) {
            st[0] &= ~(1u << 10); /* no test in the shader */
        }
        { /* the scissor in the target's pixels, margin included */
            int m = sRt[rt].m, x0 = wide ? -m : d->scx0, x1 = wide ? sRt[rt].w - 1 + m : d->scx1;
            st[6] = (uint32_t)(x0 + m) | (uint32_t)(x1 + m) << 16;
        }
        if (src >= 0) {
            st[0] |= 1u << 31; /* from the snapshot of target src */
            st[9] = (uint32_t)sRt[src].m;
        } else if (tc != 0) {
            st[9] = tc; /* from the texture cache */
        }
        s->has |= SAME_ST;
        if (repl != 0) {
            st[10] = replS[0]; /* from the replacement (uRepl) */
            st[11] = replS[1];
            sTpStat.replaced++;
            s->has &= ~SAME_ST;
        }
        s->stRow = (int)pal_key(palRow);
        s->stOut = outcome != 0;
        s->stWide = wide;
        s->stSrc = src;
        s->stTc = tc;
        newState = state_new(st);
    }
    { /* the vertices' pixels (rounded out), for the shapes of two-pass batches and the drawn rectangles */
        int i;
        bx0 = v[0].x >> 4, bx1 = (v[0].x + 15) >> 4, by0 = v[0].y >> 4, by1 = (v[0].y + 15) >> 4;
        for (i = 1; i < nv; i++) {
            bx0 = (v[i].x >> 4) < bx0 ? v[i].x >> 4 : bx0;
            bx1 = ((v[i].x + 15) >> 4) > bx1 ? (v[i].x + 15) >> 4 : bx1;
            by0 = (v[i].y >> 4) < by0 ? v[i].y >> 4 : by0;
            by1 = ((v[i].y + 15) >> 4) > by1 ? (v[i].y + 15) >> 4 : by1;
        }
    }
    { /* A two-pass batch draws all its passing pixels, then all its failing ones. A primitive with a new state record
         joins it only where it meets none of the batch's pixels, so that order changes nothing; FB_ONLY alpha-tested
         stages then draw in a few batches, not one per primitive with depth writes switched twice each. */
        int i, apart = 0;
        Batch *b = sNb > 0 ? &sB[sNb - 1] : NULL;
        int same = b != NULL && key_eq(&k, &b->k);
        Shape sh, *p = &sh; /* (made in its place in sShape when there is room) */
        if (k.pass == 2) {
            if (!same) {
                p = &sShape[0]; /* a new batch's first */
            } else if (b->disjoint && sShapes < MAX_SHAPES) {
                p = &sShape[sShapes];
            }
            p->tri = c->type == CMD_TRIANGLE;
            for (i = 0; i < nv; i++) {
                p->x[i] = v[i].x, p->y[i] = v[i].y;
            }
            p->bx0 = bx0 - 1, p->bx1 = bx1 + 1, p->by0 = by0 - 1, p->by1 = by1 + 1;
            if (same && b->disjoint && sShapes < MAX_SHAPES) {
                for (apart = 1, i = 0; i < sShapes && apart; i++) {
                    apart = shapes_apart(p, &sShape[i]);
                }
            }
        }
        if (!same || (k.pass == 2 && newState && !apart)) {
            sSplitBy[b == NULL ? 0 : key_diff(&k, &b->k)]++;
            b = &sB[sNb++];
            b->k = k;
            b->first = sNv;
            b->count = 0;
            b->disjoint = 1;
            b->keepBlend = 0;
            sShapes = 0;
            apart = 1;
        }
        if (k.pass == 2) {
            b->disjoint &= apart;
            if (b->disjoint) {
                if (p != &sShape[sShapes]) {
                    sShape[sShapes] = *p;
                }
                sShapes++;
            }
        }
        b->keepBlend |= proven;
    }
    if (newState) {
        memcpy(sS[sNs++], s->st, sizeof s->st);
        sStPushes++;
    }
    s->stAt = sStPushes;
    {
        int m = sRt[rt].m, sx0 = wide ? -m : d->scx0, sx1 = wide ? sRt[rt].w - 1 + m : d->scx1;
        int x0 = bx0, x1 = bx1, y0 = by0, y1 = by1;
        /* one pixel more each side (lines, points and edges at scale), within the scissor */
        x0 = x0 - 1 < sx0 ? sx0 : x0 - 1;
        x1 = x1 + 1 > sx1 ? sx1 : x1 + 1;
        y0 = y0 < d->scy0 ? d->scy0 : y0;
        y1 = y1 > d->scy1 ? d->scy1 : y1;
        y1 = y1 >= (int)sRt[rt].rows ? (int)sRt[rt].rows - 1 : y1;
        if (y0 <= y1) {
            mark(rt, x0, x1, y0, y1);
            if (zrt >= 0 && d->zwrite) {
                mark(zrt, x0, x1, y0, y1);
            }
        }
        /* Outside the fragment shader's scissor even after widening and rounding out. Cull only the
           vertices: a state change can still separate overlapping two-pass draws, and dirty rows matter. */
        if (c->type == CMD_TRIANGLE && (bx1 < sx0 || bx0 > sx1 || y0 > y1)) {
            sClippedVerts += 3;
            return;
        }
    }
    sB[sNb - 1].count += (uint32_t)need;
    { /* the vertices, written through locals (stores into sV may alias the statics: put() read them again for each) */
        GpuVtx *o = &sV[sNv];
        uint32_t state = sStBase + sNs - 1;
        int fst = d->fst;
        switch (c->type) {
        case CMD_TRIANGLE: {
            /* flat shading: every vertex carries the last one's colour and fog, which the GS uses, so that an API taking
               flat values from the first vertex (Vulkan) draws as one taking them from the last (GL) */
            int i, f = d->gouraud ? 0 : 2;
            for (i = 0; i < 3; i++) {
                int k = f ? f : i;
                vtx_set(&o[i], v[i].x, v[i].y, v[i].z, v[k].rgba, fst ? (uint32_t)v[i].u : v[i].s, fst ? (uint32_t)v[i].v : v[i].t,
                        fst ? 0 : v[i].q, v[k].f, state);
            }
            sNv += 3;
            break;
        }
        case CMD_SPRITE: { /* two triangles; colour, Z, fog and Q of the second vertex */
            const Vtx *a = &v[0], *b = &v[1];
            uint32_t sa = fst ? (uint32_t)a->u : a->s, ta = fst ? (uint32_t)a->v : a->t;
            uint32_t sb = fst ? (uint32_t)b->u : b->s, tb = fst ? (uint32_t)b->v : b->t, q = fst ? 0 : b->q;
            vtx_set(&o[0], a->x, a->y, b->z, b->rgba, sa, ta, q, b->f, state);
            vtx_set(&o[1], b->x, a->y, b->z, b->rgba, sb, ta, q, b->f, state);
            vtx_set(&o[2], a->x, b->y, b->z, b->rgba, sa, tb, q, b->f, state);
            o[3] = o[1];
            o[4] = o[2];
            vtx_set(&o[5], b->x, b->y, b->z, b->rgba, sb, tb, q, b->f, state);
            sNv += 6;
            break;
        }
        case CMD_LINE:
            vtx_set(&o[0], v[0].x, v[0].y, v[1].z, v[1].rgba, v[0].s, v[0].t, fst ? 0 : v[0].q, v[1].f, state);
            vtx_set(&o[1], v[1].x, v[1].y, v[1].z, v[1].rgba, v[1].s, v[1].t, fst ? 0 : v[1].q, v[1].f, state);
            sNv += 2;
            break;
        default:
            vtx_set(&o[0], v[0].x, v[0].y, v[0].z, v[0].rgba, v[0].s, v[0].t, fst ? 0 : v[0].q, v[0].f, state);
            sNv += 1;
            break;
        }
    }
    if (present) {
        early_present(rt);
    }
}

/* ------------------------------------------------------------------------------------------------ memory operations */

static void upload(const Cmd *c) {
    uint64_t bb = c->u.upload.bitbltbuf;
    uint32_t dbp = (bb >> 32) & 0x3FFF, dbw = (bb >> 48) & 0x3F, dpsm = (bb >> 56) & 0x3F, set[16] = {0}, mask = psm_bytes(dpsm);
    uint32_t touched[16], full[16], over[16] = {0}, w;
    int p, anyOver = 0;

    flush(FL_UPLOAD);
    if (c->u.upload.tw == 0 || c->u.upload.th == 0) {
        Gs_CpuUpload(c);
        return;
    }
    Gs_PagesOf(set, dbp, dbw, dpsm, c->u.upload.tx, c->u.upload.tx + c->u.upload.tw - 1, c->u.upload.ty, c->u.upload.ty + c->u.upload.th - 1);
    sCause = 2;
    drop_over(set, mask, -1);
    if (Gs_UploadPages(touched, full, dbp, dbw, dpsm, c->u.upload.tx, c->u.upload.tx + c->u.upload.tw - 1, c->u.upload.ty,
                       c->u.upload.ty + c->u.upload.th - 1)) {
        /* Issue 11: only the pages the upload writes come back, and not those it writes whole where the GPU's newer
           bytes are all the upload's: their GPU copy is stale now. Nina's and Xiaoyu's stages upload textures over
           pages drawn the same frame: before, each upload read back 6 to 12 pages (each a wait for the GPU). */
        memcpy(set, touched, sizeof set);
        for (w = 0; w < 16; w++) {
            uint32_t bits = full[w];
            while (bits != 0) {
                p = (int)(w * 32 + (uint32_t)__builtin_ctz(bits));
                bits &= bits - 1;
                if (sGpuNewer[p] != 0 && !(sGpuNewer[p] & ~mask)) {
                    sGpuNewer[p] = 0;
                    sGpuPages--;
                }
            }
        }
    }
    /* Issue 11 (T3): the pages still holding GPU bytes the upload writes are not read back either (a wait for the GPU
       each): the upload's bits go to sCpuBits and push sends only them. Xiaoyu's stage uploads 4-bit textures and 8x2
       CLUTs from block offsets into pages drawn the same frame, none of them whole. */
    for (w = 0; w < 16; w++) {
        uint32_t bits = set[w];
        while (bits != 0) {
            p = (int)(w * 32 + (uint32_t)__builtin_ctz(bits));
            bits &= bits - 1;
            if (sGpuNewer[p] & mask) {
                over[w] |= 1u << (p & 31);
                set[w] &= ~(1u << (p & 31));
                anyOver = 1;
            }
        }
    }
    if (anyOver) {
        Gs_UploadBits(c, over, sCpuBits);
        sGlStat.uploadBits++;
    }
    Gs_CpuUpload(c);
    sMemGen++;
    for (w = 0; w < 16; w++) { /* the pages in order (over and set are apart) */
        uint32_t bits = over[w] | set[w];
        while (bits != 0) {
            p = (int)(w * 32 + (uint32_t)__builtin_ctz(bits));
            bits &= bits - 1;
            if ((over[w] >> (p & 31)) & 1) {
                sBitsPushes += !sBitsPush[p];
                sBitsPush[p] = 1;
                sBitsAny[p] |= (uint8_t)mask;
            } else {
                sCpuDirty[p] |= (uint8_t)mask;
            }
            sPageGen[p] = ++sGenClock;
            sPageDrawn[p] &= (uint8_t)~mask;
        }
    }
    sTexPages.valid = 0;
}

static void copy(const Cmd *c) {
    uint64_t bb = c->u.copy.bitbltbuf, tp = c->u.copy.trxpos;
    uint32_t sbp = bb & 0x3FFF, sbw = (bb >> 16) & 0x3F, spsm = (bb >> 24) & 0x3F;
    uint32_t dbp = (bb >> 32) & 0x3FFF, dbw = (bb >> 48) & 0x3F, dpsm = (bb >> 56) & 0x3F;
    uint32_t sx = tp & 0x7FF, sy = (tp >> 16) & 0x7FF, src[16] = {0}, dst[16] = {0}, mask = psm_bytes(dpsm);
    int p;

    flush(FL_COPY);
    if (c->u.copy.tw == 0 || c->u.copy.th == 0) {
        return;
    }
    Gs_PagesOf(src, sbp, sbw, spsm, sx, sx + c->u.copy.tw - 1, sy, sy + c->u.copy.th - 1);
    Gs_PagesOf(dst, dbp, dbw, dpsm, c->u.copy.tx, c->u.copy.tx + c->u.copy.tw - 1, c->u.copy.ty, c->u.copy.ty + c->u.copy.th - 1);
    resolve_over(src, 0xF);
    readback(src, 0xF);
    drop_over(dst, mask, -1);
    readback(dst, mask);
    Gs_CpuCopy(c);
    sMemGen++;
    for (p = 0; p < 512; p++) {
        if ((dst[p >> 5] >> (p & 31)) & 1) {
            sCpuDirty[p] |= (uint8_t)mask;
            sPageGen[p] = ++sGenClock;
            sPageDrawn[p] &= (uint8_t)~mask;
        }
    }
    sTexPages.valid = 0;
}

/* The buffer's identity (equal buffers, equal hashes): a sum over its 32 blocks of 16 entries of each block's hash
   (its four 64-bit words chained through a 64-bit finaliser, seeded by the block's number), finalised again. A load
   then changes the sum by its blocks alone (clut_put); this makes it whole. */
static inline uint64_t mix64(uint64_t h) {
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    return h ^ (h >> 33);
}
static uint64_t blk_hash(uint32_t b, const uint16_t *p) {
    uint64_t w[4], h;
    memcpy(w, p, sizeof w);
    h = mix64(w[0] ^ (uint64_t)(b + 1) * 0x9E3779B97F4A7C15ull);
    h = mix64(h ^ w[1]);
    h = mix64(h ^ w[2]);
    return mix64(h ^ w[3]);
}
static uint64_t blk_sum_hash(void) {
    return mix64(sBlkSum) & 0x7FFFFFFFFFFFFFFFull; /* the top bit: a buffer the GPU holds part of */
}
static uint64_t clut_hash(void) {
    uint32_t b;
    clut_sync();
    sBlkSum = 0;
    for (b = 0; b < 32; b++) {
        sBlkH[b] = blk_hash(b, &sClut[b * 16]);
        sBlkSum += sBlkH[b];
    }
    sBlkOk = 1;
    return blk_sum_hash();
}

/* Gs_ClutKnown for a CLUT load over pages the GPU drew, kept per load (the fields it reads) while its pages `set` are
   unchanged: each of their changes (resolves, uploads, read backs, loads: everything that changes sGpuNewer or
   sCpuBits there) stamps the page newer than the answer (sPageGen). The game sends TEX0 with CLD 1 before every batch
   and the check walks every entry through GS memory's addressing: without this, 7% of the trail fight's time on an
   integrated GPU, whose texture pages stay GPU-newer for hundreds of VBlanks (issue 11, T4). */
static int clut_known(uint64_t t0, uint64_t tc, const uint32_t set[16]) {
    static struct { uint64_t key, ktc, stamp; int known, valid; } memo[8];
    static uint32_t next;
    uint64_t key = t0 & 0x00FFFFE003F00000ull, ktc = (t0 >> 55) & 1 ? tc & 0x3FFFFF : 0; /* PSM, CBP, CPSM, CSM; TEXCLUT */
    int k;
    for (k = 0; k < 8; k++) {
        if (memo[k].valid && memo[k].key == key && memo[k].ktc == ktc) {
            uint32_t w, fresh = 1;
            for (w = 0; w < 16 && fresh; w++) {
                uint32_t bits = set[w];
                while (bits != 0) {
                    if (sPageGen[w * 32 + (uint32_t)__builtin_ctz(bits)] > memo[k].stamp) {
                        fresh = 0;
                        break;
                    }
                    bits &= bits - 1;
                }
            }
            if (fresh) {
                return memo[k].known;
            }
            break;
        }
    }
    if (k == 8) {
        k = (int)(next++ & 7);
    }
    memo[k].valid = 1;
    memo[k].key = key;
    memo[k].ktc = ktc;
    memo[k].stamp = sGenClock;
    memo[k].known = Gs_ClutKnown(t0, tc, sGpuNewer, sCpuBits);
    return memo[k].known;
}

/* The blocks of 16 entries of the buffer a load writes (Gs_ClutFill), as a mask: 8 bits, all 256 entries (32-bit:
   both halves, all 32 blocks; 16-bit: the first 16); 4 bits, the 16 at CSA (32-bit: block CSA & 15 and its high half
   16 on). */
static uint32_t clut_blocks(uint64_t t0) {
    uint32_t cpsm = (t0 >> 51) & 15, csa = (t0 >> 56) & 31;
    int wide = cpsm == 0 || cpsm == 1;
    if (Gs_PsmBits((uint32_t)(t0 >> 20) & 0x3F) == 8) {
        return wide ? 0xFFFFFFFFu : 0xFFFFu;
    }
    return wide ? (1u << (csa & 15)) | (1u << ((csa & 15) + 16)) : 1u << csa;
}

/* Puts the blocks of `mask` of v (a whole buffer's layout; h: their hashes, in order) into the CLUT buffer, its
   identity following. With the blocks' hashes known (sBlkOk) a block is the same as long as its hash is (as the
   buffer is the same as long as sClutHash is: what the rest of the back end goes by). */
static void clut_put(const uint16_t *v, const uint64_t *h, uint32_t mask, uint64_t hsum) {
    int changed = 0;
    if (sBlkOk && mask == 0xFFFFFFFFu) { /* every block: the load's hashes, its entries copied in when read */
        memcpy(sBlkH, h, sizeof sBlkH);
        sBlkSum = hsum;
        sClutHash = blk_sum_hash();
        sClutSrc = v;
        return;
    }
    clut_sync();
    if (sBlkOk) {
        for (; mask != 0; mask &= mask - 1, h++) {
            uint32_t b = (uint32_t)__builtin_ctz(mask);
            if (sBlkH[b] != *h) {
                memcpy(&sClut[b * 16], &v[b * 16], 32);
                sBlkSum += *h - sBlkH[b];
                sBlkH[b] = *h;
                changed = 1;
            }
        }
        if (changed) {
            sClutHash = blk_sum_hash();
        }
        return;
    }
    for (; mask != 0; mask &= mask - 1) {
        uint32_t b = (uint32_t)__builtin_ctz(mask);
        memcpy(&sClut[b * 16], &v[b * 16], 32);
    }
    sClutHash = clut_hash(); /* (makes the blocks' hashes again) */
}

static void clut(const Cmd *c) {
    /* The pages a load reads and its entries, kept per its fields (PSM, CBP, CPSM, CSM; TEXCLUT): the game sends a load
       before every batch, alternating a few CLUTs, about 5,000 a VBlank in a fight. */
    /* gstamp, gpu: the answer below (whether the load runs on the GPU) and sGenClock when it was found: it stands
       while none of the pages changed (each change stamps the page newer, sPageGen; most loads see no change at all) */
    /* pg, np: the pages of set as a list (np 0: more than 8, set is walked instead), most loads read one or two */
    static struct { uint64_t key, ktc, gstamp; uint32_t set[16], n; int valid, gpu; uint16_t pg[8]; uint32_t np; } pages[16];
    uint64_t t0 = c->u.clut.t0, tc = c->u.clut.texclut;
    uint32_t cbp = (t0 >> 37) & 0x3FFF, cpsm = (t0 >> 51) & 15, csm = (t0 >> 55) & 1;
    uint64_t pkey = t0 & 0x00FFFFE003F00000ull, pktc = csm ? tc & 0x3FFFFF : 0;
    const uint32_t *set;
    uint32_t n, slot, w;

    {
        slot = (cbp ^ cbp >> 4 ^ (uint32_t)(pktc >> 12)) & 15;
        if (!pages[slot].valid || pages[slot].key != pkey || pages[slot].ktc != pktc) {
            memset(pages[slot].set, 0, sizeof pages[slot].set);
            if (csm) {
                Gs_PagesOf(pages[slot].set, cbp, (uint32_t)(tc & 0x3F), cpsm, 0, 0x7FF, (uint32_t)((tc >> 12) & 0x3FF), (uint32_t)((tc >> 12) & 0x3FF));
            } else {
                Gs_PagesOf(pages[slot].set, cbp, 1, cpsm, 0, 15, 0, 15);
            }
            pages[slot].n = Gs_PsmBits((uint32_t)(t0 >> 20) & 0x3F) == 8 ? 256 : 16;
            pages[slot].np = 0;
            for (w = 0; w < 16 && pages[slot].np <= 8; w++) {
                uint32_t bits = pages[slot].set[w];
                for (; bits != 0 && pages[slot].np <= 8; bits &= bits - 1) {
                    if (pages[slot].np < 8) {
                        pages[slot].pg[pages[slot].np] = (uint16_t)(w * 32 + (uint32_t)__builtin_ctz(bits));
                    }
                    pages[slot].np++;
                }
            }
            if (pages[slot].np > 8) {
                pages[slot].np = 0;
            }
            pages[slot].key = pkey;
            pages[slot].ktc = pktc;
            pages[slot].valid = 1;
            pages[slot].gstamp = 0;
        }
        set = pages[slot].set;
        n = pages[slot].n;
    }
    sCause = 1;
    resolve_over(set, 0xF);
    {
        uint32_t onGpu = 0, halves[16], fresh = pages[slot].gstamp == sGenClock, np = pages[slot].np, i;
        if (!fresh && pages[slot].gstamp != 0 && np != 0) {
            for (fresh = 1, i = 0; i < np && fresh; i++) {
                fresh = sPageGen[pages[slot].pg[i]] <= pages[slot].gstamp;
            }
        } else if (!fresh && pages[slot].gstamp != 0) {
            for (fresh = 1, w = 0; w < 16 && fresh; w++) {
                uint32_t bits = set[w];
                while (bits != 0) {
                    if (sPageGen[w * 32 + (uint32_t)__builtin_ctz(bits)] > pages[slot].gstamp) {
                        fresh = 0;
                        break;
                    }
                    bits &= bits - 1;
                }
            }
        }
        if (fresh) {
            onGpu = (uint32_t)pages[slot].gpu;
        } else {
            for (i = 0; i < np && !onGpu; i++) {
                onGpu = sGpuNewer[pages[slot].pg[i]] != 0;
            }
            for (w = 0; w < 16 && !onGpu && np == 0; w++) {
                uint32_t bits = set[w];
                while (bits != 0 && !onGpu) {
                    onGpu = sGpuNewer[w * 32 + (uint32_t)__builtin_ctz(bits)] != 0;
                    bits &= bits - 1;
                }
            }
            if (onGpu && clut_known(t0, tc, set)) {
                onGpu = 0; /* every bit it reads was uploaded since the GPU drew there (issue 11): the CPU copy has them */
            }
            pages[slot].gpu = (int)onGpu;
        }
        pages[slot].gstamp = sGenClock;
        if (onGpu) { /* pages the GPU drew: the load runs on the GPU, from the mirror, instead of reading them back */
            uint64_t key = t0 & 0xFFFFFFE003F00000ull, ktc = csm ? tc : 0;
            uint32_t r;
            clut_halves(cpsm, (uint32_t)(t0 >> 56) & 31, n, halves);
            push();
            if (sLastGpuLoad.after == sClutHash && sLastGpuLoad.key == key && sLastGpuLoad.ktc == ktc && sLastGpuLoad.mirrorGen == sMirrorGen) {
                return;
            }
            r = ++sClutSerial;
            GK_IN(GK_CLUTGPU);
            gpu->target(sClutTex[r & 1], 0);
            gpu->viewport(0, 0, 512, CLUT_ROWS);
            USE(HWP_CLUTLOAD, sClutLoadP);
            plain_state();
            clut_params(sClutLoadP.cpu, sClutLoadP.unk, &sClutLoadP.row);
            sClutLoadP.ld[0] = cbp;
            sClutLoadP.ld[1] = cpsm;
            sClutLoadP.ld[2] = n | (uint32_t)((t0 >> 56) & 31) << 16 | csm << 31;
            sClutLoadP.ld[3] = (uint32_t)(tc & 0x3FFFFF);
            rect_pass(&sClutLoadP, 0, (int)((r >> 1) % CLUT_ROWS), 512, (int)((r >> 1) % CLUT_ROWS) + 1, 512, CLUT_ROWS);
            GK_OUT();
            sClutGpu = r;
            sClutUnkAny = 1;
            for (w = 0; w < 16; w++) {
                sClutUnk[w] |= halves[w];
            }
            sClutHash = 0x8000000000000000ull | r;
            sGlStat.clutGpu++;
            sLastGpuLoad.key = key;
            sLastGpuLoad.ktc = ktc;
            sLastGpuLoad.after = sClutHash;
            sLastGpuLoad.mirrorGen = sMirrorGen;
            return;
        }
        if (sClutUnkAny) { /* a load from the CPU copy: its halves are known again */
            clut_halves(cpsm, (uint32_t)(t0 >> 56) & 31, n, halves);
            sClutUnkAny = 0;
            for (w = 0; w < 16; w++) {
                sClutUnk[w] &= ~halves[w];
                sClutUnkAny |= sClutUnk[w] != 0;
            }
            sBlkOk = 0;
            clut_sync();
            Gs_ClutFill(sClut, t0, tc);
            sClutHash = sClutUnkAny ? 0x8000000000000000ull | ++sClutSerial : clut_hash();
            return;
        }
    }
    /* The game sends TEX0 with CLD 1 before every batch, alternating a few CLUTs. A load writes the blocks of the buffer
       its fields name (clut_blocks) with entries that are a function of its fields and of GS memory: those are kept per
       its fields, with their blocks' hashes (two ways of 32 sets; the entries apart, so that a lookup reads one line a
       way), until GS memory changes (sMemGen, an upload anywhere: then read again), and put into the buffer where
       they differ (most loads find them there already). after: the buffer's identity right after the last put; while
       it still is (the same buffer), the load's blocks are in it and there is nothing to compare. */
    {
        static struct { uint64_t key, ktc, after, hsum; uint32_t gen, mask; uint8_t valid, last; uint64_t h[32]; } way[32][2];
        static uint16_t wayV[32][2][512];
        uint64_t key = t0 & 0x1FFFFFE003F00000ull, ktc = csm ? tc & 0x3FFFFF : 0; /* PSM, CBP, CPSM, CSM, CSA; TEXCLUT */
        uint32_t set5 = (uint32_t)(((key >> 20) ^ (key >> 37) * 0x9E3779B1u ^ ktc * 0x85EBCA77u) * 0x9E3779B97F4A7C15ull >> 59);
        int k;
        for (k = 0; k < 2; k++) {
            if (way[set5][k].valid && way[set5][k].key == key && way[set5][k].ktc == ktc) {
                break;
            }
        }
        if (k == 2) {
            k = way[set5][0].last ? 1 : 0; /* the way not used last */
            way[set5][k].valid = 1;
            way[set5][k].key = key;
            way[set5][k].ktc = ktc;
            way[set5][k].mask = clut_blocks(t0);
            way[set5][k].gen = sMemGen - 1;
        }
        way[set5][0].last = k == 0;
        if (way[set5][k].gen == sMemGen && way[set5][k].after == sClutHash) {
            return;
        }
        if (way[set5][k].gen != sMemGen) {
            uint32_t m, i = 0;
            if (sClutSrc == wayV[set5][k]) {
                clut_sync(); /* (the buffer's entries, before they change here) */
            }
            Gs_ClutFill(wayV[set5][k], t0, tc);
            way[set5][k].hsum = 0;
            for (m = way[set5][k].mask; m != 0; m &= m - 1) {
                uint32_t b = (uint32_t)__builtin_ctz(m);
                way[set5][k].h[i] = blk_hash(b, &wayV[set5][k][b * 16]);
                way[set5][k].hsum += way[set5][k].h[i++];
            }
            way[set5][k].gen = sMemGen;
        }
        clut_put(wayV[set5][k], way[set5][k].h, way[set5][k].mask, way[set5][k].hsum);
        way[set5][k].after = sClutHash;
    }
}

/* ------------------------------------------------------------------------------------------------ display */

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* One more event at host time t for a pacing histogram: the interval since the last one. */
static void pace_add(Pace *p, uint64_t t) {
    if (p->last != 0 && t > p->last) {
        uint64_t d = t - p->last;
        p->n++;
        p->sum += d;
        p->max = d > p->max ? d : p->max;
        p->late += d * 2 > (uint64_t)VBLANK_NS * 3; /* more than 1.5 VBlanks */
        if (d / PACE_BIN_NS < PACE_BINS) {
            p->bins[d / PACE_BIN_NS]++;
        } else {
            p->over++;
        }
    }
    p->last = t;
}

/* The interval at percentile q of a pacing histogram (the middle of its bin; the max beyond the bins), in ns. */
static uint64_t pace_pct(const Pace *p, unsigned q) {
    uint32_t want = (uint32_t)(((uint64_t)p->n * q + 99) / 100), seen = 0, i;
    for (i = 0; i < PACE_BINS && want > 0; i++) {
        seen += p->bins[i];
        if (seen >= want) {
            return (uint64_t)i * PACE_BIN_NS + PACE_BIN_NS / 2;
        }
    }
    return p->max;
}

/* The display picture (sDispFbo, w x h) letterboxed into the window's back buffer, then presented (with the overlay,
   plat_window.c); low latency waits until the GPU is done (the driver queues no frame). `since`: the queue time of the
   VBlank after which the shown frame was complete (0: unknown), for the report's latency. */
static int sShownW, sShownH; /* the last picture shown in the window */
void Hw_WindowFit(int ww, int wh, int w, int h, int stretch, int r[4]) {
    if (stretch) {
        r[2] = ww;
        r[3] = wh;
    } else if ((int64_t)ww * h > (int64_t)wh * w) {
        r[3] = wh;
        r[2] = (int)((int64_t)wh * w / h);
    } else {
        r[2] = ww;
        r[3] = (int)((int64_t)ww * h / w);
    }
    r[0] = (ww - r[2]) / 2;
    r[1] = (wh - r[3]) / 2;
}

static void window_blit(int w, int h, uint64_t since) {
    int ww = 0, wh = 0, r[4];
    Port_WindowDrawableSize(&ww, &wh);
    if (ww <= 0 || wh <= 0) {
        return;
    }
    Hw_WindowFit(ww, wh, (int)((int64_t)w * (640 + 2 * sPicMarg) / 640), h, sStretch, r); /* (the aspect's shape) */
    {
        GK_IN(GK_WINDOW); /* (the swap after it: not GPU work of ours) */
        if (sGk) {
            gk_go();
        }
        gpu->present(sDispTex, w, h, ww, wh, r, sSmooth);
        GK_OUT();
    }
    {
        uint64_t t0 = now_ns(), t1;
        Port_WindowSwap();
        if (sLowLat) {
            gpu->finish();
        }
        t1 = now_ns();
        sBlitNs = t1;
        if (sPaceOn && since != 0) {
            pace_add(&sPacePres, t1);
            sSwapSum += t1 - t0;
            sSwapMax = t1 - t0 > sSwapMax ? t1 - t0 : sSwapMax;
        }
    }
    sPres.presents += since != 0;
    if (since != 0 && sFrame > 600) { /* from the first fight's VBlanks on (not the boot's loading) */
        uint64_t t = now_ns(), lat = t > since ? t - since : 0;
        int e = sEarlyShown == 2;
        sPres.n[e]++;
        sPres.latSum[e] += lat;
        sPres.latMax[e] = lat > sPres.latMax[e] ? lat : sPres.latMax[e];
    }
}

/* The last picture again (window thread, between GS commands): the overlay is open while the game shows nothing new
   (paused). 0 when there is no picture yet. */
int Hw_Redisplay(void) {
    if (sShownW <= 0 || sShownH <= 0) {
        return 0;
    }
    window_blit(sShownW, sShownH, 0);
    return 1;
}

/* The colour target a read circuit shows (its buffer's address, width and format), or -1. */
static int disp_rt(const Circuit *c) {
    int i;
    for (i = 0; i < MAX_RT; i++) {
        if (sRt[i].used && !sRt[i].depth && sRt[i].bp == c->fbp && sRt[i].bw == (c->fbw != 0 ? c->fbw : 1) && sRt[i].psm == c->psm) {
            return i;
        }
    }
    return -1;
}

/* Draws the picture of these display registers into sDispFbo: (width + 2 margins) x lines GS pixels, sScale GL pixels
   each (*pw x *ph). Scaled or widescreen, a circuit that shows a target reads the target (or, without the flicker
   filter, the snapshot of the frame the display buffer is a copy of); otherwise GS memory as the GS would. */
static void display(const DispRegs *regs, int *pw, int *ph) {
    uint64_t pmode = regs->pmode;
    int en1 = (int)(pmode & 1), en2 = (int)(pmode >> 1) & 1, k;
    Circuit ci[2];
    const Circuit *main;
    uint32_t *ca = sDispP.ca;
    int32_t *cb = sDispP.cb, *ut = sDispP.tex;
    int w, h, W, H, z = (regs->smode2 & 3) == 3 ? 2 : 1;

    flush(FL_DISPLAY);
    Gs_Circuit(regs, 0, &ci[0]);
    Gs_Circuit(regs, 1, &ci[1]);
    main = !en1 && en2 ? &ci[1] : &ci[0];
    w = (int)main->width;
    h = (int)main->lines;
    for (k = 0; k < 2; k++) {
        uint32_t set[16] = {0};
        if (k == 0 ? !en1 : !en2) {
            continue;
        }
        /* The last raster line is lines - 1. One row past the display buffer can resolve the whole depth buffer. */
        Gs_PagesOf(set, ci[k].fbp, ci[k].fbw, ci[k].psm, ci[k].dbx, ci[k].dbx + ci[k].width - 1, ci[k].dby,
                   ci[k].dby + (ci[k].lines - 1) / (uint32_t)z);
        sCause = 3;
        resolve_over(set, 0xF);
    }
    push();
    GK_IN(GK_PICTURE);
    memset(ut, 0, 8 * sizeof *ut); /* per circuit: from GS memory unless a target below */
    ut[3] = ut[7] = 1;
    for (k = 0; k < 2; k++) {
        int t = snapping() ? disp_rt(&ci[k]) : -1;
        ca[k * 4 + 0] = ci[k].fbp;
        ca[k * 4 + 1] = ci[k].fbw;
        ca[k * 4 + 2] = ci[k].psm;
        ca[k * 4 + 3] = ci[k].dbx | ci[k].dby << 16;
        cb[k * 4 + 0] = (int32_t)ci[k].x0;
        cb[k * 4 + 1] = (int32_t)ci[k].y0;
        cb[k * 4 + 2] = (int32_t)ci[k].width;
        cb[k * 4 + 3] = (int32_t)ci[k].lines;
        ut[k * 4 + 3] = z;
        if (t >= 0) {
            const Rt *r = &sRt[t], *f = r->copyOf > 0 ? &sRt[r->copyOf - 1] : NULL;
            GpuTex tex = r->tex;
            int whole = ci[k].dbx == 0 && (int)ci[k].width == r->w;
            ut[k * 4 + 0] = 1;
            ut[k * 4 + 1] = r->m;
            ut[k * 4 + 2] = whole && fresh(r->mgen);
            if (!sDeflicker && f != NULL && f->snap != 0 && f->snapGen == r->copyGen && z == 2 && ci[k].dby == 0) {
                tex = f->snap; /* the frame before the game's filter: its lines one to one */
                ca[k * 4 + 2] = f->psm;
                ut[k * 4 + 1] = f->m;
                ut[k * 4 + 2] = whole && fresh(f->snapMgen);
                ut[k * 4 + 3] = 1;
            }
            gpu->bindTex(U_DSP0 + k, tex);
        }
        if (ut[k * 4 + 3] == z) { /* an odd field's buffer: one raster line lower (gs_core.c, Gs_FieldSprite) */
            cb[k * 4 + 1] += (int32_t)Gs_FieldShift(regs, &ci[k]);
        }
    }
    W = (w + 2 * sMarg) * sScale;
    H = h * sScale;
    if (W > sDispW || H > sDispH) { /* the picture grew (scale, aspect): a texture for it */
        gpu->texDestroy(sDispTex);
        sDispW = W > sDispW ? W : sDispW;
        sDispH = H > sDispH ? H : sDispH;
        sDispTex = gpu->texCreate(GPU_RGBA8, sDispW, sDispH, NULL);
    }
    gpu->target(sDispTex, 0);
    gpu->viewport(0, 0, sDispW, sDispH);
    USE(HWP_DISPLAY, sDispP);
    plain_state();
    sDispP.out[0] = sScale;
    sDispP.out[1] = sMarg;
    sDispP.mode[0] = (uint32_t)pmode;
    sDispP.mode[1] = (uint32_t)regs->bgcolor & 0xFFFFFF;
    sDispP.mode[2] = (uint32_t)z;
    sDispP.mode[3] = 0;
    sDispP.main[0] = (int32_t)main->x0;
    sDispP.main[1] = (int32_t)main->y0;
    sDispP.main[2] = w;
    sDispP.main[3] = 0;
    rect_pass(&sDispP, 0, 0, W, H, sDispW, sDispH);
    if (sSqueeze != 65536 && sPillarPic > sVu1Pic) {
        /* a 2D screen put in the middle (prim), up to the next VU1 3D (a screen the game draws once and shows on, the
           loading screens): the sides black, as the 4:3 screen's surroundings */
        static const uint32_t black[4] = {0, 0, 0, 0x3F800000u}; /* (float bits: 0, 0, 0, 1) */
        int half = (int)((int64_t)320 * sSqueeze / 65536) * sScale, c0 = 320 * sScale - half, c1 = 320 * sScale + half;
        gpu->scissor(1, 0, 0, c0, H);
        gpu->clear(black);
        gpu->scissor(1, c1, 0, W - c1, H);
        gpu->clear(black);
        gpu->scissor(0, 0, 0, 0, 0);
    }
    GK_OUT();
    sGlStat.shows++;
    *pw = W;
    *ph = H;
}

/* The video settings (plat_settings.c, the overlay's Video page), read at each window picture. A new scale or aspect
   writes every target back into GS memory and drops it: the next draws make them again at the new size. */
static void apply_settings(void) {
    char a[16];
    int scale = Settings_GetInt("video.resolution"), marg, i;
    Settings_GetStr("video.aspect", a, sizeof a);
    sPicMarg = Hw_AspectMargin(a);
    sSqueeze = Hw_AspectSqueezeQ16(a);
    marg = 0; /* (the targets stay 640 wide: the wider camera fills them) */
    sDeflicker = Settings_GetInt("video.deflicker");
    sSmooth = Settings_GetInt("video.smooth");
    sStretch = Settings_GetInt("video.stretch");
    sLowLat = Settings_GetInt("video.low_latency");
    { /* T39: texture packs; a change names every texture again */
        int dump = Settings_GetInt("video.texture_dump"), repl = Settings_GetInt("video.texture_replace");
        repl = repl ? 1 : Mods_TexturesActive() ? 2 : 0; /* T49: the mods' textures/ folders, even without a pack */
        if (dump != sTpDump || repl != sTpRepl || (sTpSlot == NULL && (dump || repl))) {
            Tp_Settings(dump, repl);
            sTpDump = dump;
            sTpRepl = repl;
            if (sTpSlot == NULL && (dump || repl)) {
                sTpSlot = calloc(TP_SLOTS, sizeof *sTpSlot);
            } else if (sTpSlot != NULL && !dump && !repl) {
                free(sTpSlot);
                sTpSlot = NULL;
            } else if (sTpSlot != NULL) {
                memset(sTpSlot, 0, TP_SLOTS * sizeof *sTpSlot);
            }
        }
    }
    if (scale != sScale || marg != sMarg) {
        for (i = 0; i < MAX_RT; i++) {
            rt_drop(i);
        }
        sScale = scale;
        sMarg = marg;
    }
}

/* Low latency: the game copied its finished frame into the display buffer (target t) and goes on with the next one:
   present it now instead of at the next VBlank (the display registers of the last one). */
static void early_present(int t) {
    Circuit c0;
    DispRegs r;
    int w, h;
    if (!sLastRegsValid || gGsGlSkip) {
        return;
    }
    Gs_Circuit(&sLastRegs, 0, &c0);
    if (disp_rt(&c0) != t) {
        return;
    }
    r = sLastRegs;
    Gs_FieldRegs(&sField, &r, 0); /* the field of the frame just copied, not the last VBlank's */
    display(&r, &w, &h);
    sShownW = w;
    sShownH = h;
    sEarlyShown = 2;
    window_blit(w, h, sShowNs[0]);
    sEarlyShown = 1;
    sPres.early++;
}

/* TTT_GL_TIMER=1: the GPU time of each VBlank picture's work (from one window picture to the next), one GL_TIME_ELAPSED
   query each in a ring of 4, read once available and never waited for (a picture whose query is still unread is not
   measured: dropped). */
static struct {
    int on, running, next, busy[4];
    int pool; /* the device's 4 timer queries */
    uint32_t n, dropped, over;
    uint64_t sum, max;
    uint32_t seq[4], stamps, lastSeq; /* TTT_GL_TIMER=2 (gpu_stamp): each slot's stamp number, stamps taken, the last read */
    uint64_t last;                    /* the last stamp read (GPU ns) */
} sGpu;

static void gpu_add(uint64_t ns) {
    sGpu.n++;
    sGpu.sum += ns;
    sGpu.max = ns > sGpu.max ? ns : sGpu.max;
    sGpu.over += ns > 16700000;
}

/* TTT_GL_TIMER=2: the spans read so far (gk_go), oldest first, stopping at the first not available yet; a picture's
   times are counted once a span of a later picture is read (whole pictures only). Then the next picture begins. */
static void gk_poll(void) {
    int k;
    if (sGkS->open == 1) {
        gpu->queryEnd(sGkS->pool, 0); /* (the kind goes on in a new span at its next command) */
    }
    sGkS->open = 0;
    while (sGkS->tail != sGkS->head) {
        uint32_t i = sGkS->tail % GK_RING;
        uint64_t ns = 0;
        if (!gpu->queryResult(sGkS->pool, (int)i, &ns)) {
            break;
        }
        if (sGkS->qpic[i] != sGkS->readPic) {
            for (k = 0; k < GK_N; k++) {
                sGkS->ns[k] += sGkS->pend[k];
                sGkS->pend[k] = 0;
            }
            sGkS->pictures += sGkS->qpic[i] - sGkS->readPic;
            sGkS->readPic = sGkS->qpic[i];
        }
        sGkS->pend[sGkS->kind[i]] += ns;
        sGkS->tail++;
    }
    sGkS->pic += sPaceOn;
    if (sPaceOn) { /* the empty span of the picture beginning */
        int was = gk_set(GK_EMPTY);
        gk_go();
        gk_set(was);
    }
}

/* TTT_GL_TIMER=2: the spans hold the one GL_TIME_ELAPSED query GL runs at a time, so the picture's whole GPU time is
   the difference of GL_TIMESTAMP stamps taken at consecutive pictures instead (the same ring of 4, read in order; a
   stamp that finds its slot unread is not taken: dropped, and the pictures on both sides of it are not measured). */
static void gpu_stamp(void) {
    int n, i;
    if (!gpu->limit(GPU_HAS_TIMER)) {
        return;
    }
    for (n = 0; n < 4; n++) {
        uint64_t ts = 0;
        i = (sGpu.next + n) & 3;
        if (!sGpu.busy[i]) {
            continue;
        }
        if (!gpu->queryResult(sGpu.pool, i, &ts)) {
            break;
        }
        sGpu.busy[i] = 0;
        if (sGpu.lastSeq != 0 && sGpu.seq[i] == sGpu.lastSeq + 1 && ts > sGpu.last && ts - sGpu.last < 1000000000ull) {
            gpu_add(ts - sGpu.last); /* (a counter that wrapped gives no picture) */
        }
        sGpu.last = ts;
        sGpu.lastSeq = sGpu.seq[i];
    }
    if (!sPaceOn) {
        return;
    }
    sGpu.stamps++;
    i = sGpu.next;
    if (sGpu.busy[i]) {
        sGpu.dropped++;
        return;
    }
    gpu->queryStamp(sGpu.pool, i);
    sGpu.busy[i] = 1;
    sGpu.seq[i] = sGpu.stamps;
    sGpu.next = (i + 1) & 3;
}

static void gpu_tick(void) {
    int i;
    if (!sGpu.on) {
        return;
    }
    if (sGk) {
        gk_poll();
        gpu_stamp();
        return;
    }
    if (sGpu.running) {
        gpu->queryEnd(sGpu.pool, 0);
        sGpu.running = 0;
    }
    for (i = 0; i < 4; i++) {
        uint64_t ns = 0;
        if (!sGpu.busy[i]) {
            continue;
        }
        if (gpu->queryResult(sGpu.pool, i, &ns)) {
            sGpu.busy[i] = 0;
            gpu_add(ns);
        }
    }
    if (!sPaceOn) {
        return;
    }
    i = sGpu.next;
    if (sGpu.busy[i]) {
        sGpu.dropped++;
        return;
    }
    gpu->queryBegin(sGpu.pool, i);
    sGpu.busy[i] = 1;
    sGpu.running = 1;
    sGpu.next = (i + 1) & 3;
}

static void show(const Cmd *c) {
    const DispRegs *regs = &c->u.show.regs;
    int w, h;

    sField.fresh = 1; /* the next copy's field starts afresh, as the front end's at each VBlank */
    if (c->u.show.window) {
        /* A newer picture queued: this one is drawn but not shown, so a window thread behind catches up. Not when
           the window got nothing for 1.5 VBlanks: a window thread always behind (a weak PC once the VU1 programs ran
           as C) skipped every picture and the screen stood still. */
        int skip = gGsGlSkip && sBlitNs != 0 && now_ns() - sBlitNs < 25000000ull;
        if (sFs.on > 0 && fs_picture(c->u.show.vblank)) {
            skip = 1; /* it holds primitives left out (frame skip) */
        }
        apply_settings();
        if (sPaceFrom == 0) {
            const char *e = getenv("TTT_PACE_FROM");
            sPaceFrom = e != NULL && strtoul(e, NULL, 0) != 0 ? (uint32_t)strtoul(e, NULL, 0) : 600;
        }
        if (!sPaceOn && c->u.show.vblank >= sPaceFrom) {
            sPaceOn = 1;
            sGlCpu0 = Gs_GlCpuMs();
            sGlWait0 = Gs_GlWaitNs();
            sStamp0 = stamp();
            sStampNs0 = now_ns();
        }
        gpu_tick();
        if (sPaceOn) {
            uint16_t f = gGsFrameAtVb[c->u.show.vblank & 255];
            pace_add(&sPaceQueue, c->u.show.ns);
            sPaceDropped += skip;
            sPaceRepeats += sPaceShows != 0 && f == sPaceLastFrame;
            sPaceLastFrame = f;
            sPaceShows++;
        }
        if (sEarlyShown && sLastRegsValid && memcmp(regs, &sLastRegs, offsetof(DispRegs, fieldFbp)) == 0) {
            /* low latency: this picture went out when the game copied it */
            sEarlyShown = 0;
            sPres.skipped++;
            sShowNs[1] = sShowNs[0];
            sShowNs[0] = c->u.show.ns;
            sFrame++;
            return;
        }
        sEarlyShown = 0;
        display(regs, &w, &h);
        sLastRegs = *regs;
        sLastRegsValid = 1;
        sShowNs[1] = sShowNs[0];
        sShowNs[0] = c->u.show.ns;
        sFrame++;
        if (skip) {
            return;
        }
        sShownW = w;
        sShownH = h;
        window_blit(w, h, sShowNs[1]);
        return;
    }
    display(regs, &w, &h);
    if (Gs_DumpDir() != NULL) {
        uint8_t *rgba = malloc((size_t)w * (size_t)h * 4), *rgb = malloc((size_t)w * (size_t)h * 3);
        char name[4096];
        size_t i;
        if (rgba != NULL && rgb != NULL) {
            gpu->read(sDispTex, 0, 0, w, h, rgba);
            for (i = 0; i < (size_t)w * (size_t)h; i++) {
                rgb[i * 3] = rgba[i * 4];
                rgb[i * 3 + 1] = rgba[i * 4 + 1];
                rgb[i * 3 + 2] = rgba[i * 4 + 2];
            }
            snprintf(name, sizeof name, "%s/frame_%05u.png", Gs_DumpDir(), (unsigned)c->u.show.vblank);
            if (!Gs_WritePng(name, (uint32_t)w, (uint32_t)h, rgb)) {
                fprintf(stderr, "ttt: cannot write %s\n", name);
            }
        }
        free(rgba);
        free(rgb);
    }
}

/* ------------------------------------------------------------------------------------------------ the state */

/* F07 (plat_state.c, docs/port/determinism.md). A state holds gs_core.c's CPU copy of GS memory and the CLUT buffer;
   here part of both may be on the GPU only. A save makes them whole on the CPU (every target written back into the
   mirror and dropped, the pages the GPU wrote read back, the CLUT halves only the GPU had read back) and a load drops
   the targets unwritten and pushes the loaded memory again. Both end in the same place (state_reset): no target, the
   mirror equal to the CPU copy, the CLUT buffer known on the CPU, no cached GPU work, so a run that saved and a run
   that loaded that state go on with the same commands on the same GPU state and draw the same. (A target dropped at
   a save loses what GS memory does not keep: its resolution above 1x, values above 255 or the low bits of a 16-bit
   frame; the next frames redraw them.) */
static uint32_t sStates[2]; /* saves, loads */

static void state_reset(void) {
    int p;
    memset(sGpuNewer, 0, sizeof sGpuNewer);
    sGpuPages = 0;
    memset(sPageDrawn, 0, sizeof sPageDrawn);
    for (p = 0; p < 512; p++) {
        sPageGen[p] = ++sGenClock;
        if (sBitsAny[p]) { /* (a load pushes whole pages: the uploads' bits are in them) */
            memset(sCpuBits + p * 2048, 0, 2048 * 4);
            sBitsAny[p] = 0;
        }
    }
    memset(sBitsPush, 0, sizeof sBitsPush);
    sBitsPushes = 0;
    sMemGen++;
    sMirrorGen++;
    memset(sClutUnk, 0, sizeof sClutUnk);
    sClutUnkAny = 0;
    sClutHash = clut_hash();
    memset(&sLastGpuLoad, 0, sizeof sLastGpuLoad);
    sPalKey.row = -1;
    sPalKeySet++;
    sTexPages.valid = 0;
    sLastZ.valid = 0;
}

static void state_cmd(const Cmd *c) {
    int i;
    flush(FL_STATE);
    clut_sync();
    if (c->u.state.load) {
        for (i = 0; i < MAX_RT; i++) {
            sRt[i].dirty = 0; /* (not written back: the loaded memory replaces it) */
            rt_drop(i);
        }
        memcpy(sClut, c->u.state.clut, sizeof sClut); /* (state_reset hashes it) */
        memset(sCpuDirty, 0xF, sizeof sCpuDirty);
        sStates[1]++;
    } else {
        uint32_t all[16];
        sCause = 4;
        for (i = 0; i < MAX_RT; i++) {
            rt_drop(i);
        }
        memset(all, 0xFF, sizeof all);
        readback(all, 0xF);
        push();
        if (sClutUnkAny) { /* the halves only the GPU has, from its current CLUT row */
            uint16_t row[512];
            uint32_t h;
            gpu->read(sClutTex[sClutGpu & 1], 0, (int)((sClutGpu >> 1) % CLUT_ROWS), 512, 1, row);
            for (h = 0; h < 512; h++) {
                if ((sClutUnk[h >> 5] >> (h & 31)) & 1) {
                    sClut[h] = row[h];
                }
            }
        }
        memcpy(c->u.state.clut, sClut, sizeof sClut);
        sStates[0]++;
    }
    state_reset();
}

/* ------------------------------------------------------------------------------------------------ entry points */

/* The commands other than primitives, apart from Hw_Exec: inlined, their locals (over 4 KB) made Hw_Exec's frame large
   enough that on Windows every primitive's call probed the stack (___chkstk_ms) and saved eight registers on the way
   to prim. */
static void __attribute__((noinline)) exec_other(const Cmd *c) {
    if (c->type != CMD_CLUT) { /* the registers' outcomes are not followed through other commands (a CLUT load
                                  changes only the CLUT row, which prim looks up again) */
        int w;
        for (w = 0; w < SAME_WAYS; w++) {
            sSameW[w].valid = 0;
        }
    }
    switch (c->type) {
    case CMD_UPLOAD: TIMED(T_UPLOAD, upload(c)); break;
    case CMD_COPY: TIMED(T_COPY, copy(c)); break;
    case CMD_CLUT: TIMED(T_CLUT, clut(c)); break;
    case CMD_SHOW: TIMED(T_SHOW, show(c)); break;
    case CMD_STATE: state_cmd(c); break;
    default: break;
    }
}

void Hw_Exec(const Cmd *c) {
    if (c->type <= CMD_SPRITE) {
        prim(c);
        return;
    }
    exec_other(c);
}

/* First-run hints from the menus, stage effects and fights (including feedback). Keep them in GPU terms:
   the device decides which states are dynamic and which draws share a pipeline. DRAW takes a depth
   function (-1 for no depth attachment), a depth write flag and optional blend settings. */
/* clang-format off */
#define RECT(p, colour, depth, ...) {p, GPU_TRIANGLE_STRIP, colour, depth, {__VA_ARGS__}}
#define DRAW(p, z, write, ...) {p, GPU_TRIANGLES, GPU_RGBA16F, (z) >= 0 ? GPU_DEPTH32F : -1, \
    {.cmask = 15, .ztest = (z) >= 0, .zfunc = (z) >= 0 ? (z) : 0, .zwrite = write, __VA_ARGS__}}
#define ADD(dest) .blend = 1, .src = GPU_F_ONE, .dst = dest, .srcA = GPU_F_ONE
static const GpuPipeline kCommon[] = {
    RECT(HWP_DISPLAY, GPU_RGBA8, -1, .cmask = 15),
    RECT(HWP_LOAD, GPU_RGBA16F, -1, .cmask = 15),
    RECT(HWP_LOAD, -1, GPU_DEPTH32F, .cmask = 15, .ztest = 1, .zfunc = GPU_Z_ALWAYS, .zwrite = 1),
    RECT(HWP_RESOLVE, GPU_RGBA8UI, -1, .cmask = 7),
    RECT(HWP_RESOLVE, GPU_RGBA8UI, -1, .cmask = 15),
    RECT(HWP_TEXDECODE, GPU_RGBA8UI, -1, .cmask = 15),
    RECT(HWP_BITS, GPU_RGBA8UI, -1, .cmask = 15, .logic = GPU_LOGIC_AND),
    RECT(HWP_BITS, GPU_RGBA8UI, -1, .cmask = 15, .logic = GPU_LOGIC_OR),
    RECT(HWP_CLUTLOAD, GPU_R16UI, -1, .cmask = 15),
    DRAW(HWP_DRAW0, -1, 0, ADD(GPU_F_SRC1_ALPHA)),
    DRAW(HWP_DRAW0, GPU_Z_GEQUAL, 1, ADD(GPU_F_SRC1_ALPHA)),
    DRAW(HWP_DRAW1, -1, 0, ADD(GPU_F_SRC1_ALPHA)),
    DRAW(HWP_DRAW1, GPU_Z_GEQUAL, 0, ADD(GPU_F_SRC1_ALPHA)),
    DRAW(HWP_DRAW1, GPU_Z_GEQUAL, 1, ADD(GPU_F_SRC1_ALPHA)),
    DRAW(HWP_DRAW1, GPU_Z_GREATER, 1, ADD(GPU_F_SRC1_ALPHA)),
    DRAW(HWP_DRAW2, -1, 0, ADD(GPU_F_SRC1_ALPHA)),
    DRAW(HWP_DRAW4, GPU_Z_GEQUAL, 1),
    DRAW(HWP_DRAW4, GPU_Z_GEQUAL, 1, ADD(GPU_F_ZERO)),
    DRAW(HWP_DRAW4, GPU_Z_GREATER, 0, ADD(GPU_F_ONE)),
    DRAW(HWP_DRAW4, GPU_Z_GEQUAL, 1, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    DRAW(HWP_DRAW5, -1, 0),
    DRAW(HWP_DRAW5, -1, 0, ADD(GPU_F_ZERO)),
    {HWP_DRAW5, GPU_TRIANGLES, GPU_RGBA16F, GPU_DEPTH32F, {.ztest = 1, .zfunc = GPU_Z_ALWAYS, .zwrite = 1}},
    DRAW(HWP_DRAW5, GPU_Z_ALWAYS, 1),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 0),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 1),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 0, ADD(GPU_F_ONE)),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 1, ADD(GPU_F_ONE)),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 0, ADD(GPU_F_SRC_ALPHA)),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 1, ADD(GPU_F_SRC_ALPHA)),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 0, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 1, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    DRAW(HWP_DRAW5, GPU_Z_GREATER, 0, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    DRAW(HWP_DRAW5, GPU_Z_GREATER, 1, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 0, ADD(GPU_F_ONE), .eq = GPU_EQ_REV_SUB),
    DRAW(HWP_DRAW5, GPU_Z_GEQUAL, 1, ADD(GPU_F_ONE), .eq = GPU_EQ_REV_SUB),
    DRAW(HWP_DRAW6, GPU_Z_GEQUAL, 0, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    DRAW(HWP_DRAW6, GPU_Z_GREATER, 0, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    DRAW(HWP_DRAW6, GPU_Z_GREATER, 1, ADD(GPU_F_ONE_MINUS_SRC_ALPHA)),
    {HWP_UI, GPU_TRIANGLES, -1, -1, {1, GPU_EQ_ADD, GPU_F_SRC_ALPHA, GPU_F_ONE_MINUS_SRC_ALPHA, GPU_F_ONE,
                                     GPU_F_ONE_MINUS_SRC_ALPHA, 15}},
};
#undef ADD
#undef DRAW
#undef RECT
/* clang-format on */

/* The GS on device `dev` (window thread, with the API's context): the device made ready with the programs, then GS
   memory's mirror, the page tables, the CLUT rows and buffers, the rings. 1: ready; 0 with the reason in why (the
   caller destroys the context and every object in it before trying again). */
int Hw_Init(const GpuOps *dev, const GpuInit *base, char *why, int whylen) {
    GpuInit in = *base;
    uint16_t *tab = NULL, *inv = NULL;
    int k;

    gpu = dev;
    in.programs = kHwPrograms;
    in.nprograms = HWP_N;
    in.common = kCommon;
    in.ncommon = sizeof kCommon / sizeof kCommon[0];
    in.slotNames = kHwSlotNames;
    in.slotKinds = kHwSlotKinds;
    in.nslots = U_N;
    if (!gpu->init(&in, why, whylen)) {
        return 0;
    }
    memset(sDrawP, 0, sizeof sDrawP);
    memset(&sResolveP, 0, sizeof sResolveP);
    memset(&sLoadP, 0, sizeof sLoadP);
    memset(&sStageP, 0, sizeof sStageP);
    memset(&sDispP, 0, sizeof sDispP);
    memset(&sTexDecodeP, 0, sizeof sTexDecodeP);
    memset(&sBitsP, 0, sizeof sBitsP);
    memset(&sClutLoadP, 0, sizeof sClutLoadP);
    memset(&sClutExpandP, 0, sizeof sClutExpandP);
    plain_state();

    /* the page tables, forward (128 wide: 32 / 16 / 16S / 8 / 4 bits at rows 0 / 32 / 96 / 160 / 224) and inverse
       (64 wide: the pixel x | y << 8 of each word of a 32-bit page at rows 0..31, of each half word of a 16 / 16S
       page at rows 32..95 / 96..159) */
    tab = calloc(128 * 352, 2);
    inv = calloc(64 * 160, 2);
    sPal = calloc(PAL_ROWS, sizeof *sPal);
    sV = malloc((size_t)MAX_VERTS * sizeof *sV);
    sS = malloc((size_t)MAX_STATES * sizeof *sS);
    sB = malloc((size_t)MAX_BATCHES * sizeof *sB);
    sTcSlot = calloc(TC_SLOTS, sizeof *sTcSlot);
    if (tab == NULL || inv == NULL || sPal == NULL || sV == NULL || sS == NULL || sB == NULL || sTcSlot == NULL) {
        snprintf(why, (size_t)whylen, "out of memory");
        goto fail;
    }
    {
        static const int kW[5] = {64, 64, 64, 128, 128}, kH[5] = {32, 64, 64, 64, 128}, kRow[5] = {0, 32, 96, 160, 224};
        for (k = 0; k < 5; k++) {
            const uint16_t *t = Gs_PageTable(k);
            int x, y;
            for (y = 0; y < kH[k]; y++) {
                for (x = 0; x < kW[k]; x++) {
                    uint16_t o = t[y * kW[k] + x];
                    tab[(kRow[k] + y) * 128 + x] = o;
                    if (k == 0) {
                        inv[o] = (uint16_t)(x | y << 8);
                    } else if (k <= 2) {
                        inv[(k == 1 ? 32 : 96) * 64 + o] = (uint16_t)(x | y << 8);
                    }
                }
            }
        }
    }
    sTabTex = gpu->texCreate(GPU_R16UI, 128, 352, tab);
    sInvTex = gpu->texCreate(GPU_R16UI, 64, 160, inv);
    free(tab);
    free(inv);
    tab = inv = NULL;
    sPalTex = gpu->texCreate(GPU_RGBA8UI, 256, PAL_ROWS, NULL);
    for (k = 0; k < 2; k++) {
        sClutTex[k] = gpu->texCreate(GPU_R16UI, 512, CLUT_ROWS, NULL);
    }
    sStageTex = gpu->texCreate(GPU_RGBA8UI, 1024, 1024, NULL);
    sBitsTex = gpu->texCreate(GPU_RGBA8UI, 1024, 1024, NULL);
    {
        int maxTexels = gpu->limit(GPU_MAX_TEXEL_BUFFER);
        sStRing = ST_RING;
        while (sStRing > MAX_STATES && (int64_t)sStRing * 3 > (int64_t)maxTexels) {
            sStRing >>= 1;
        }
    }
    sStateBuf = gpu->bufCreate((size_t)sStRing * 48, GPU_BUF_TEXEL);
    {
        const char *e = getenv("TTT_GS_PALBUF");
        sPalBufOn = !(e != NULL && strcmp(e, "0") == 0) && gpu->limit(GPU_UPLOAD_ENDS_PASS) &&
                    gpu->limit(GPU_MAX_TEXEL_BUFFER) >= PAL_ROWS * 64;
        sPalBuf = sPalBufOn ? gpu->bufCreate((size_t)PAL_ROWS * 1024, GPU_BUF_TEXEL) : 0;
        sPalBufOn = sPalBuf != 0;
        sPalBufEpoch = (uint32_t)-1;
    }
    sDispTex = gpu->texCreate(GPU_RGBA8, 1024, 1024, NULL);
    sDispW = sDispH = 1024;
    sVramTex = gpu->texCreate(GPU_RGBA8UI, 1024, 1024, Gs_Vram());
    { /* the texture cache: TTT_GS_TEXCACHE=0 turns it off, TTT_GS_TEXCHECK=1 counts the pixels it changes */
        const char *e = getenv("TTT_GS_TEXCACHE");
        int max = gpu->limit(GPU_MAX_TEXTURE_SIZE);
        sTcW = sTcH = max >= 4096 ? 4096 : 2048;
        sTcOn = (e == NULL || strcmp(e, "0") != 0) && max >= 2048;
        e = getenv("TTT_GS_TEXCHECK");
        sTcCheck = sTcOn && e != NULL && atoi(e) > 0 && gpu->limit(GPU_HAS_SAMPLES_QUERY);
        e = getenv("TTT_GS_PALCHECK");
        sPalCheck = e != NULL && atoi(e) > 0;
        e = getenv("TTT_GS_TEXTARGET"); /* textures in targets' pages: 0 GS memory, 1 cached while no target draws them
                                           (default), 2 also a finished target's rectangle read while another is drawn */
        sTcTarget = e == NULL || *e == 0 ? 1 : atoi(e) < 0 ? 0 : atoi(e) > 2 ? 2 : atoi(e);
        memset(&sTcStat, 0, sizeof sTcStat);
        memset(sTcSlot, 0, TC_SLOTS * sizeof *sTcSlot);
        for (k = 0; k < 11; k++) {
            sTcShelf[k].y = -1;
        }
        sTcNextY = 0;
        sTcLast.slot = -1;
        sTcGen++;
        if (sTcOn) {
            sTcTex = gpu->texCreate(GPU_RGBA8UI, sTcW, sTcH, NULL);
        }
    }
    {
        const char *e = getenv("TTT_GL_TIMER");
        memset(&sGpu, 0, sizeof sGpu);
        sGpu.on = e != NULL && atoi(e) > 0 && (sGpu.pool = gpu->queryPool(4)) != 0;
        sGk = sGpu.on && atoi(e) == 2 && (sGkS != NULL || (sGkS = malloc(sizeof *sGkS)) != NULL);
        if (sGk) { /* by kind of work: the spans' queries, the pictures' stamps */
            memset(sGkS, 0, sizeof *sGkS);
            sGkS->want = -1;
            sGkS->readPic = 1; /* (the first picture's spans are numbered 1: gk_poll counts from the pacing VBlank's) */
            sGkS->pool = gpu->queryPool(GK_RING);
            sGk = sGkS->pool != 0;
        }
    }
    sVbo = gpu->bufCreate((size_t)VB_RING * sizeof(GpuVtx), GPU_BUF_VERTEX);
    if (sTabTex == 0 || sInvTex == 0 || sPalTex == 0 || sClutTex[0] == 0 || sClutTex[1] == 0 || sStageTex == 0 ||
        sBitsTex == 0 || sStateBuf == 0 || sDispTex == 0 || sVramTex == 0 || (sTcOn && sTcTex == 0) || sVbo == 0) {
        snprintf(why, (size_t)whylen, "the GPU's textures or buffers could not be made");
        goto fail;
    }
    gpu->bindVertices(sVbo, GPU_LAYOUT_GS);
    /* the slots that keep their texture (the passes bind U_SRC, U_SNAP, U_REPL, U_DSP0 / 1 and U_CLUT themselves) */
    gpu->bindTex(U_VRAM, sVramTex);
    gpu->bindTex(U_TAB, sTabTex);
    gpu->bindTex(U_INV, sInvTex);
    gpu->bindTex(U_PAL, sPalTex);
    gpu->bindTex(U_CLUT, sClutTex[0]);
    gpu->bindTex(U_STAGE, sStageTex);
    gpu->bindTex(U_BITS, sBitsTex);
    gpu->bindTex(U_TCACHE, sTcTex);
    gpu->bindTexelBuf(U_STATES, sStateBuf);
    gpu->bindTexelBuf(U_PALBUF, sPalBufOn ? sPalBuf : sStateBuf); /* (unread without sPalBuf: every row has 0x8000) */
    printf("ttt: %s: %s\n", gpu->name, gpu->describe());
    fflush(stdout);
    snprintf(gPortGpuInfo, sizeof gPortGpuInfo, "%s", gpu->gpuInfo());
    sReady = 1;
    return 1;

fail:
    free(tab);
    free(inv);
    free(sPal);
    free(sV);
    free(sS);
    free(sB);
    free(sTcSlot);
    sPal = NULL;
    sV = NULL;
    sS = NULL;
    sB = NULL;
    sTcSlot = NULL;
    gpu->shutdown(); /* (its memory; the caller destroys the context and every object in it before retrying) */
    return 0;
}

static unsigned tenths(uint64_t ns) { return (unsigned)(ns / 100000); } /* in tenths of a millisecond */

static unsigned hundredths(uint64_t ns) { return (unsigned)(ns / 10000); } /* in hundredths of a millisecond */

/* TTT_GL_TIMER=2: "<sep><name> <ms> ms <share>%" of a mean GPU time per picture (ns) and its whole. */
static void gk_entry(const char *sep, const char *name, uint64_t ns, uint64_t whole) {
    unsigned share = whole ? (unsigned)(ns * 1000 / whole) : 0;
    printf("%s%s %u.%02u ms %u.%u%%", sep, name, hundredths(ns) / 100, hundredths(ns) % 100, share / 10, share % 10);
}

/* TTT_GL_TIMER=2: the GPU time per VBlank picture by kind of work (shares of the time measured), and the draw calls' by
   class: each value of a class's field over the other fields (each field's split adds up to the draw calls' time),
   with its GL primitives and the GS pixels they cover per picture, then the costliest classes whole. */
static void gk_report(void) {
    static const char *const kKind[GK_EMPTY - GK_DRAWS + 1] = {"draw calls", "GS memory uploads", "CLUT rows", "CLUT on the GPU",
                                                           "resolves", "target loads", "snapshots", "texture decodes",
                                                           "read backs", "pictures", "window"};
    static const char *const kField[4][GK_TEXS] = {{"opaque", "blended", "two-output blended"},
                                                   {"off", "test", "test and write"},
                                                   {"none", "texture cache", "CLUT from GS memory", "colour from GS memory",
                                                    "snapshot", "replacement", "mixed"},
                                                   {"no test", "discard", "two passes"}};
    static const char *const kFieldName[4] = {"blending", "depth", "texture", "alpha test"};
    static const int kFieldN[4] = {GK_BLENDS, GK_DEPTHS, GK_TEXS, GK_PASSES};
    static const int kFieldDiv[4] = {GK_DEPTHS * GK_TEXS * GK_PASSES, GK_TEXS * GK_PASSES, GK_PASSES, 1};
    uint64_t pics = sGkS->pictures ? sGkS->pictures : 1, shows = sPaceShows ? sPaceShows : 1, kind[GK_EMPTY - GK_DRAWS + 1];
    uint64_t all = 0, ns[GK_DRAWS], empty = sGkS->ns[GK_EMPTY] / pics; /* (one empty span per picture) */
    uint32_t spans[GK_EMPTY - GK_DRAWS + 1] = {0};
    int f, v, c, n, chosen[GK_DRAWS] = {0};

    kind[0] = 0;
    for (c = 0; c < GK_DRAWS; c++) {
        ns[c] = sGkS->ns[c] / pics;
        kind[0] += ns[c];
        spans[0] += sGkS->nspan[c];
    }
    for (c = GK_DRAWS; c < GK_EMPTY; c++) {
        kind[1 + c - GK_DRAWS] = sGkS->ns[c] / pics;
        spans[1 + c - GK_DRAWS] = sGkS->nspan[c];
    }
    for (c = 0; c <= GK_EMPTY - GK_DRAWS; c++) {
        all += kind[c];
    }
    /* (spans per picture: a span's own cost, as the empty one's, is in its kind's time; many short spans weigh more) */
    printf("ttt: gl: GPU time per VBlank picture by kind from VBlank %u: %u pictures, %u spans (%u dropped, an empty one %u.%03u ms), "
           "%u.%02u ms measured;", (unsigned)sPaceFrom, sGkS->pictures, sGkS->spans, sGkS->dropped, (unsigned)(empty / 1000000),
           (unsigned)(empty / 1000 % 1000), hundredths(all) / 100, hundredths(all) % 100);
    for (c = 0; c <= GK_EMPTY - GK_DRAWS; c++) {
        gk_entry(c ? ", " : " ", kKind[c], kind[c], all);
        printf(" %u spans", (unsigned)(spans[c] / shows));
    }
    printf("\nttt: gl: GPU time per VBlank picture of draw calls by class from VBlank %u (ms, share of the draw calls, GL primitives, "
           "GS pixels covered):", (unsigned)sPaceFrom);
    for (f = 0; f < 4; f++) {
        printf("%s %s:", f ? ";" : "", kFieldName[f]);
        for (v = 0; v < kFieldN[f]; v++) {
            uint64_t t = 0, prims = 0, px = 0;
            for (c = 0; c < GK_DRAWS; c++) {
                if (c / kFieldDiv[f] % kFieldN[f] == v) {
                    t += ns[c];
                    prims += sGkS->prims[c];
                    px += sGkS->px[c];
                }
            }
            gk_entry(v ? ", " : " ", kField[f][v], t, kind[0]);
            printf(" %llu prims %llu px", (unsigned long long)(prims / shows), (unsigned long long)(px / shows));
        }
    }
    printf("; top:");
    for (n = 0; n < 5; n++) {
        char name[128];
        int best = -1;
        for (c = 0; c < GK_DRAWS; c++) {
            if (!chosen[c] && ns[c] != 0 && (best < 0 || ns[c] > ns[best])) {
                best = c;
            }
        }
        if (best < 0) {
            printf("%s", n ? "" : " none");
            break;
        }
        chosen[best] = 1;
        snprintf(name, sizeof name, "%s/%s/%s/%s", kField[0][best / kFieldDiv[0] % GK_BLENDS], kField[1][best / kFieldDiv[1] % GK_DEPTHS],
                 kField[2][best / kFieldDiv[2] % GK_TEXS], kField[3][best % GK_PASSES]);
        gk_entry(n ? ", " : " ", name, ns[best], kind[0]);
    }
    printf("\n");
}

/* T38: one pacing histogram's line (ms): intervals, mean, percentiles, max, intervals over 1.5 VBlanks. */
static void pace_report(const char *what, const Pace *p) {
    uint64_t v[5];
    int i;
    v[0] = p->n ? p->sum / p->n : 0;
    v[1] = pace_pct(p, 50);
    v[2] = pace_pct(p, 95);
    v[3] = pace_pct(p, 99);
    v[4] = p->max;
    printf("ttt: gl: pacing of %s from VBlank %u: %u intervals,", what, (unsigned)sPaceFrom, p->n);
    for (i = 0; i < 5; i++) {
        static const char *const names[5] = {"mean", "p50", "p95", "p99", "max"};
        printf(" %s %u.%02u", names[i], hundredths(v[i]) / 100, hundredths(v[i]) % 100);
    }
    printf(" ms, %u over 1.5 VBlanks\n", p->late);
}

void Hw_Report(void) {
    if (sReady) {
        printf("ttt: gl: %u draw calls in %u batches, %u targets made, %u loads, %u resolves, %u pushes, %u read back, %u CLUT passes, %u pictures; "
               "approximated: %u DATE, %u C=Ad, %u FBMSK bytes, %u COLCLAMP 0, %u PABE, %u depth over frame\n",
               sGlStat.draws, sGlStat.batches, sGlStat.rts, sGlStat.loads, sGlStat.resolves, sGlStat.pushes, sGlStat.readbacks,
               sGlStat.clutGpu, sGlStat.shows, sGlStat.date, sGlStat.ad, sGlStat.fbmsk, sGlStat.colclamp, sGlStat.pabe, sGlStat.overlapZ);
        printf("ttt: gl: resolves by texture %u clut %u upload %u show %u target %u; read back by texture %u clut %u upload %u show %u target %u; "
               "uploads without read back %u (%u bit pushes)\n",
               sResBy[0], sResBy[1], sResBy[2], sResBy[3], sResBy[4], sRbBy[0], sRbBy[1], sRbBy[2], sRbBy[3], sRbBy[4],
               sGlStat.uploadBits, sGlStat.bitPushes);
        printf("ttt: gl: texture cache: %s, targets' pages %d, %u decodes (%llu texels; in targets' pages %u, %llu texels), %u hits, "
               "%u read from GS memory (pages a target draws, or too large), %u atlas resets; checked %u batches, %u differing "
               "pixels\n", sTcOn ? "on" : "off", sTcTarget, sTcStat.decodes, (unsigned long long)sTcStat.texels, sTcStat.rtDecodes,
               (unsigned long long)sTcStat.rtTexels, sTcStat.hits, sTcStat.direct, sTcStat.resets, sTcStat.checked,
               sTcStat.differing);
        printf("ttt: gl: CLUT rows: %u found by their CLUT entries; checked by their colours %u, another row %u\n", sPalByRaw,
               sPalChecked, sPalOther);
        printf("ttt: gl: snapshots: %llu copies, %llu target pixels copied; checked whole %u, differing %u; at 1x %u primitives "
               "sampled the target they draw into\n", (unsigned long long)sSnapCopies, (unsigned long long)sSnapPixels,
               sSnapChecks, sSnapMismatch, sSelfSnaps);
        if (sStates[0] + sStates[1] != 0) { /* F07 (a save's resolves and read backs count as "target" above) */
            printf("ttt: gl: state: %u saves, %u loads\n", sStates[0], sStates[1]);
        }
        /* T37: the presents, and the time from the VBlank after which each shown frame was complete (the one at which
           the game copies it into its display buffer) to its present (swap returned; with low latency glFinish too),
           at VBlank pictures and early ones (low latency), from window picture 600 on */
        printf("ttt: gl: video %dx, margin %d, flicker filter %s, low latency %s; %u presents (%u early, %u VBlanks shown already); "
               "frame to present: at VBlanks %u, mean %u.%u ms, max %u.%u ms; early %u, mean %u.%u ms, max %u.%u ms\n",
               sScale, sMarg, sDeflicker ? "on" : "off", sLowLat ? "on" : "off", sPres.presents, sPres.early, sPres.skipped,
               sPres.n[0], tenths(sPres.n[0] ? sPres.latSum[0] / sPres.n[0] : 0) / 10, tenths(sPres.n[0] ? sPres.latSum[0] / sPres.n[0] : 0) % 10,
               tenths(sPres.latMax[0]) / 10, tenths(sPres.latMax[0]) % 10,
               sPres.n[1], tenths(sPres.n[1] ? sPres.latSum[1] / sPres.n[1] : 0) / 10, tenths(sPres.n[1] ? sPres.latSum[1] / sPres.n[1] : 0) % 10,
               tenths(sPres.latMax[1]) / 10, tenths(sPres.latMax[1]) % 10);
        pace_report("presents", &sPacePres);
        pace_report("VBlank pictures queued", &sPaceQueue);
        printf("ttt: gl: frame skip %s: %u pictures (%u from VBlank %u on), %llu primitives left out\n",
               sFs.on == 2 ? "test" : sFs.on > 0 ? "on" : "off", sFs.pics, sFs.picsPaced, (unsigned)sPaceFrom,
               (unsigned long long)sFs.prims);
        printf("ttt: gl: pacing: %u VBlank pictures, %u without a new game frame, %u not shown (a newer one queued), swap mean %u.%02u ms, max %u.%02u ms\n", sPaceShows, sPaceRepeats, sPaceDropped,
               hundredths(sPacePres.n ? sSwapSum / sPacePres.n : 0) / 100, hundredths(sPacePres.n ? sSwapSum / sPacePres.n : 0) % 100,
               hundredths(sSwapMax) / 100, hundredths(sSwapMax) % 100);
        { /* what started the batches and ended the flushes, the time in flushes and on the GPU (old hardware) */
            uint32_t i, shows = sPaceShows ? sPaceShows : 1;
            printf("ttt: gl: batches started:");
            for (i = 0; i < sizeof sSplitBy / sizeof sSplitBy[0]; i++) {
                printf("%s %s %u", i ? "," : "", kSplitWhy[i], sSplitBy[i]);
            }
            printf("; %u merged (TTT_GS_MERGE %s); %u groups of %u pieces drawn key by key (%u batches fewer), %u ended by "
                   "pieces meeting (TTT_GS_GROUP %s)\n", sMerged, sMerge ? "on" : "off", sGroups, sGroupPieces, sGroupJoined, sGroupMet,
                   sGroupOn > 0 ? "on" : "off");
            printf("ttt: gl: between batches: %u program changes, %u blend changes\n", sSwitch[0], sSwitch[1]);
            {
                uint32_t up[3];
                gpu->stats(up);
                printf("ttt: gl: texture uploads: %u through a staging ring, %u from memory (ring %s; GL: "
                       "TTT_GL_PBO)\n",
                       up[1], up[0], up[2] ? "on" : "off");
            }
            {
                uint64_t done = stamp_ns(sFlushNs[0]), cpu = (uint64_t)(Gs_GlCpuMs() - sGlCpu0) * 1000000ull;
                printf("ttt: gl: window thread per VBlank picture from VBlank %u: CPU %u.%02u ms; flushes %u.%02u,", (unsigned)sPaceFrom,
                       hundredths(cpu / shows) / 100, hundredths(cpu / shows) % 100, hundredths(done / shows) / 100, hundredths(done / shows) % 100);
                for (i = 0; i < T_N; i++) {
                    static const char *const names[T_N] = {"resolves", "uploads", "copies", "CLUT loads", "pictures"};
                    uint64_t ns = stamp_ns(sPassNs[i]);
                    printf(" %s %u.%02u%s", names[i], hundredths(ns / shows) / 100, hundredths(ns / shows) % 100, i + 1 < T_N ? "," : "");
                    done += ns;
                }
                printf(" ms (swap %u.%02u); primitives and the rest %u.%02u ms; waiting for commands %u.%02u ms\n",
                       hundredths(sSwapSum / shows) / 100, hundredths(sSwapSum / shows) % 100,
                       hundredths(cpu > done ? (cpu - done) / shows : 0) / 100, hundredths(cpu > done ? (cpu - done) / shows : 0) % 100,
                       hundredths((Gs_GlWaitNs() - sGlWait0) / shows) / 100, hundredths((Gs_GlWaitNs() - sGlWait0) / shows) % 100);
            }
            printf("ttt: gl: %u flushes:", sFlushes);
            for (i = 0; i < FL_N; i++) {
                printf("%s %s %u", i ? "," : "", kFlushWhy[i], sFlushBy[i]);
            }
            printf("; from VBlank %u: %u.%02u ms in flushes per VBlank picture (%u.%02u uploading, %u.%02u of it grouping, "
                   "%u.%02u in draw calls, %u.%02u in mask changes)\n", (unsigned)sPaceFrom,
                   hundredths(stamp_ns(sFlushNs[0]) / shows) / 100, hundredths(stamp_ns(sFlushNs[0]) / shows) % 100,
                   hundredths(stamp_ns(sFlushNs[1]) / shows) / 100, hundredths(stamp_ns(sFlushNs[1]) / shows) % 100,
                   hundredths(stamp_ns(sFlushNs[4]) / shows) / 100, hundredths(stamp_ns(sFlushNs[4]) / shows) % 100,
                   hundredths(stamp_ns(sFlushNs[2]) / shows) / 100, hundredths(stamp_ns(sFlushNs[2]) / shows) % 100,
                   hundredths(stamp_ns(sFlushNs[3]) / shows) / 100, hundredths(stamp_ns(sFlushNs[3]) / shows) % 100);
            if (sGpu.on) {
                uint64_t mean = sGpu.n ? sGpu.sum / sGpu.n : 0;
                printf("ttt: gl: GPU time per VBlank picture from VBlank %u: %u measured, %u dropped, mean %u.%02u ms, max %u.%02u ms, "
                       "%u over 16.7 ms\n", (unsigned)sPaceFrom, sGpu.n, sGpu.dropped, hundredths(mean) / 100, hundredths(mean) % 100,
                       hundredths(sGpu.max) / 100, hundredths(sGpu.max) % 100, sGpu.over);
            }
            if (sGk) {
                gk_report();
            }
        }
        if (sTpSlot != NULL) {
            printf("ttt: gl: texture packs: %u namings, not named: %u in drawn pages, %u CLUT from the GPU, %u other (format, size, region)\n",
                   sTpStat.named, sTpStat.drawn, sTpStat.gpuClut, sTpStat.other);
        }
        Tp_Report(sTpStat.replaced, sTpStat.named, sTpStat.uploads);
    }
}

/* ------------------------------------------------------------------------------------------------ self-test */

/* TTT_SELFTEST=gl: the rules above on made-up primitives (no GL context): the alpha test's outcome over a primitive's
   alpha range, the depth write a repeated pass may share, the texels a UV primitive reads, the CLUT halves of a load. */
static int sGlFails;
static void gl_expect(int ok, const char *what) {
    if (!ok) {
        printf("ttt: gl self-test FAILED: %s\n", what);
        sGlFails++;
    }
}

int Hw_SelfTest(void) {
    static Cmd q, p;
    Key kq, kp;
    uint32_t lo = 0, hi = 0, a = 0, b = 0, set[16], ref[16], cpsm, csa, n, i;
    static const uint32_t kCpsm[4] = {0, 1, 2, 10};
    int k;

    gl_expect(alpha_outcome(5, 0x80, 0x80, 0x80) == 1 && alpha_outcome(5, 0x80, 0, 0x7F) == -1 && alpha_outcome(5, 0x80, 0x40, 0x80) == 0,
              "GEQUAL over a range");
    gl_expect(alpha_outcome(2, 0x80, 0, 0x7F) == 1 && alpha_outcome(2, 0x80, 0x80, 0xFF) == -1 && alpha_outcome(6, 0x80, 0x80, 0x90) == 0,
              "LESS / GREATER over a range");
    gl_expect(alpha_outcome(4, 0x80, 0x80, 0x80) == 1 && alpha_outcome(4, 0x80, 0, 0x7F) == -1 && alpha_outcome(7, 0x80, 0x80, 0x80) == -1 &&
              alpha_outcome(7, 0x80, 0x81, 0xFF) == 1 && alpha_outcome(0, 0, 0, 255) == -1 && alpha_outcome(1, 0, 0, 255) == 1,
              "EQUAL / NOTEQUAL / NEVER / ALWAYS");

    /* a 4-bit CLUT texture, DECAL, alpha from the texture: the CLUT row's alpha range */
    q.type = CMD_TRIANGLE;
    q.u.prim.d.tex = 1;
    q.u.prim.d.tcc = 1;
    q.u.prim.d.tfx = 1;
    q.u.prim.d.tbits = 4;
    for (k = 0; k < 3; k++) {
        q.u.prim.v[k].rgba = 0x10808080u;
    }
    sPalA[1][0] = sPalA[1][1] = 0x80;
    alpha_range(&q.u.prim.d, q.u.prim.v, CMD_TRIANGLE, 1, &lo, &hi);
    gl_expect(lo == 0x80 && hi == 0x80, "DECAL: the CLUT row's alpha");
    q.u.prim.d.tfx = 0; /* MODULATE: (texel * vertex) >> 7; Gouraud: one below the vertices */
    for (k = 0; k < 3; k++) {
        q.u.prim.v[k].rgba = 0x80808080u;
    }
    alpha_range(&q.u.prim.d, q.u.prim.v, CMD_TRIANGLE, 1, &lo, &hi);
    gl_expect(lo == 0x80 && hi == 0x80, "MODULATE, flat");
    q.u.prim.d.gouraud = 1;
    alpha_range(&q.u.prim.d, q.u.prim.v, CMD_TRIANGLE, 1, &lo, &hi);
    gl_expect(lo == 0x7F && hi == 0x80, "MODULATE, Gouraud");
    q.u.prim.d.tbits = 32;
    alpha_range(&q.u.prim.d, q.u.prim.v, CMD_TRIANGLE, 1, &lo, &hi);
    gl_expect(lo == 0 && hi == 0xFF, "32-bit texture: any alpha");
    q.u.prim.d.tcc = 0;
    alpha_range(&q.u.prim.d, q.u.prim.v, CMD_TRIANGLE, 1, &lo, &hi);
    gl_expect(lo == 0x7F && hi == 0x80, "TCC 0: the vertices' alpha");

    /* FB_ONLY failing everywhere: one pass, colour only */
    q.u.prim.d.gouraud = 0;
    q.u.prim.d.atest = 1;
    q.u.prim.d.afail = 1;
    q.u.prim.d.fbits = 32;
    q.u.prim.d.ztest = 1;
    q.u.prim.d.ztst = 2;
    q.u.prim.d.zwrite = 1;
    q.u.prim.d.scx1 = 639;
    q.u.prim.d.scy1 = 447;
    key_of(&q.u.prim.d, 0, 1, 0, -1, &kq);
    gl_expect(kq.cmask == 0xF && !kq.dwrite && kq.pass == 0, "FB_ONLY, every pixel fails");
    key_of(&q.u.prim.d, 0, 1, 0, 0, &kq);
    gl_expect(kq.pass == 2 && kq.fmask == 0xF && !kq.fdwrite, "FB_ONLY, it depends: two passes");

    /* the depth write of a pass on the vertices of the last full depth writer */
    for (k = 0; k < 3; k++) {
        q.u.prim.v[k].x = 100 * 16 + k * 160;
        q.u.prim.v[k].y = 50 * 16 + (k & 1) * 320;
        q.u.prim.v[k].z = 0x1000u + (uint32_t)k;
    }
    p = q;
    p.u.prim.d.zwrite = 0;
    sLastZ.valid = 0;
    key_of(&q.u.prim.d, 0, 1, 0, 1, &kq);
    same_depth(&q.u.prim.d, &q, &kq);
    key_of(&p.u.prim.d, 0, 1, 0, 1, &kp);
    gl_expect(!kp.dwrite, "no depth write of its own");
    same_depth(&p.u.prim.d, &p, &kp);
    gl_expect(kp.dwrite && memcmp(&kp, &kq, sizeof kp) == 0, "the same vertices: shares the batch's depth write");
    p.u.prim.d.scx1 = 700; /* a wider scissor: pixels Q did not write */
    key_of(&p.u.prim.d, 0, 1, 0, 1, &kp);
    same_depth(&p.u.prim.d, &p, &kp);
    gl_expect(!kp.dwrite, "a wider scissor keeps its own");
    p.u.prim.d.scx1 = 639;
    p.u.prim.v[2].z++;
    key_of(&p.u.prim.d, 0, 1, 0, 1, &kp);
    same_depth(&p.u.prim.d, &p, &kp);
    gl_expect(!kp.dwrite, "another depth keeps its own");
    sLastZ.valid = 0;

    /* the texels of one axis */
    uv_span(1, 512, 0, 0, 0, 64 * 16, 1, 0, &a, &b);
    gl_expect(a == 0 && b == 63, "nearest, the sprite's right edge left out");
    uv_span(1, 512, 0, 0, 0, 64 * 16, 0, 0, &a, &b);
    gl_expect(a == 0 && b == 64, "nearest, both edges");
    uv_span(1, 512, 0, 0, 16, 64 * 16, 0, 1, &a, &b);
    gl_expect(a == 0 && b == 64, "bilinear: half a texel down, one more up");
    uv_span(1, 512, 0, 0, 0, 64 * 16, 0, 1, &a, &b);
    gl_expect(a == 0 && b == 64, "bilinear under CLAMP: from 0");
    uv_span(0, 512, 0, 0, 0, 64 * 16, 0, 1, &a, &b);
    gl_expect(a == 0 && b == 511, "bilinear under REPEAT at 0: the whole texture");
    uv_span(2, 512, 8, 40, 0, 64 * 16, 0, 0, &a, &b);
    gl_expect(a == 8 && b == 40, "REGION_CLAMP: its range");

    /* the CLUT halves: the same as one by one */
    for (k = 0; k < 4; k++) {
        cpsm = kCpsm[k];
        for (n = 16; n <= 256; n += 240) {
            for (csa = 0; csa < 32; csa++) {
                memset(ref, 0, sizeof ref);
                for (i = 0; i < n; i++) {
                    uint32_t e = n == 256 ? i : csa * 16 + i;
                    if (cpsm <= 1) {
                        e &= 255;
                        ref[e >> 5] |= 1u << (e & 31);
                        ref[(e + 256) >> 5] |= 1u << (e & 31);
                    } else {
                        e &= 511;
                        ref[e >> 5] |= 1u << (e & 31);
                    }
                }
                clut_halves(cpsm, csa, n, set);
                if (memcmp(set, ref, sizeof set) != 0) {
                    gl_expect(0, "CLUT halves");
                    csa = 32;
                    k = 4;
                    n = 512;
                }
            }
        }
    }
    /* T37: the widescreen margins, a sprite going on into them, sprite edges on whole pixels at a finer scale */
    gl_expect(Hw_AspectMargin("4:3") == 0 && Hw_AspectMargin("16:9") == 78 && Hw_AspectMargin("21:9") == 203 && Hw_AspectMargin("x") == 0,
              "aspect margins (796 and 1046 x 448)");
    { /* issue 8: the picture letterboxed in the window, or stretched over all of it (video.stretch) */
        int r[4];
        Hw_WindowFit(1920, 1080, 640, 448, 0, r);
        gl_expect(r[0] == 189 && r[1] == 0 && r[2] == 1542 && r[3] == 1080, "letterbox: pillars each side");
        Hw_WindowFit(640, 900, 640, 448, 0, r);
        gl_expect(r[0] == 0 && r[1] == 226 && r[2] == 640 && r[3] == 448, "letterbox: bars above and below");
        Hw_WindowFit(1920, 1080, 640, 448, 1, r);
        gl_expect(r[0] == 0 && r[1] == 0 && r[2] == 1920 && r[3] == 1080, "stretch: the whole window");
        Hw_WindowFit(640, 900, 796, 448, 1, r);
        gl_expect(r[0] == 0 && r[1] == 0 && r[2] == 640 && r[3] == 900, "stretch: the whole window, 16:9 picture");
    }
    {
        Vtx sv[2], o[2];
        int32_t x0 = 0, x1 = 1016, u0 = 8, u1 = 1024;
        memset(sv, 0, sizeof sv);
        sv[0].x = 0; /* the game's copy strips: x 0 .. 63.5, U 0.5 .. 64 (one to one) */
        sv[1].x = 1016;
        sv[0].u = 8;
        sv[1].u = 1024;
        gl_expect(extend_sprite(sv, o, 640, 78, 1) && o[0].x == -78 * 16 && o[0].u == 8 - 78 * 16 && o[1].x == 1016 && o[1].u == 1024,
                  "the left strip goes on into the margin, U with it");
        sv[0].x = 576 * 16;
        sv[1].x = 640 * 16 - 8;
        gl_expect(extend_sprite(sv, o, 640, 78, 0) && o[1].x == 718 * 16 && o[1].u == 1024 && o[0].x == 576 * 16,
                  "the right strip (to 639.5) goes on; untextured: U unchanged");
        sv[0].x = 100 * 16;
        sv[1].x = 200 * 16;
        gl_expect(!extend_sprite(sv, o, 640, 78, 1), "a sprite inside the picture stays");
        align_axis(&x0, &x1, &u0, &u1, 1);
        gl_expect(x0 == 0 && x1 == 1024 && u0 == 8 && u1 == 1032, "x 0 .. 63.5 covers pixels 0 .. 63: edge at 64, U at the same rate");
        x0 = 1024 - 8;
        x1 = 2048 - 8;
        u0 = 0;
        u1 = 1024;
        align_axis(&x1, &x0, &u1, &u0, 1);
        gl_expect(x0 == 1024 && x1 == 2048 && u0 == 8 && u1 == 1032, "both edges up to whole pixels, vertices in either order");
    }
    printf(sGlFails ? "ttt: gl self-test FAILED (%d)\n" : "ttt: gl self-test OK\n", sGlFails);
    return sGlFails;
}
