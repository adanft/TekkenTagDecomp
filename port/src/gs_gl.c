/*
 * The GS's OpenGL 3.3 back end (T30 batch 3): the window's drawing on the GPU. The software rasteriser of gs_core.c
 * stays the reference (headless runs, dumps, self-tests); this back end runs on the window thread (plat_window.c,
 * which owns the GL context) when the window is open with TTT_RENDERER=gl (the default when windowed), and carries out
 * the same commands the front end queues for the raster workers, in order:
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
 * GL is loaded through SDL_GL_GetProcAddress into the table below (no link against libGL).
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

void Port_Fatal(int code, const char *msg); /* plat_crash.c: the error report the guardian shows, then the exit */

/* The port builds with -fno-builtin (the game's own string functions), so every memset / memcpy / memcmp was a call
   through plat_libc.c's wrappers into the C library, a dozen per primitive (key, state record, depth writers): the
   compiler's own copies and compares of the fixed sizes instead (the same bytes; other sizes still call). */
#define memset __builtin_memset
#define memcpy __builtin_memcpy
#define memcmp __builtin_memcmp

/* ------------------------------------------------------------------------------------------------ GL */

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef intptr_t GLintptr, GLsizeiptr;
typedef unsigned char GLboolean;
typedef char GLchar;

#define GL_POINTS 0x0000
#define GL_LINES 0x0001
#define GL_TRIANGLES 0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_NEVER 0x0200
#define GL_GREATER 0x0204
#define GL_GEQUAL 0x0206
#define GL_ALWAYS 0x0207
#define GL_ZERO 0
#define GL_ONE 1
#define GL_SRC1_ALPHA 0x8589
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_BLEND 0x0BE2
#define GL_DEPTH_TEST 0x0B71
#define GL_CULL_FACE 0x0B44
#define GL_DITHER 0x0BD0
#define GL_SCISSOR_TEST 0x0C11
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_BUFFER 0x8C2A
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_REPEAT 0x2901
#define GL_RGBA 0x1908
#define GL_RGBA8 0x8058
#define GL_RGBA16F 0x881A
#define GL_RGBA8UI 0x8D7C
#define GL_RGBA32UI 0x8D70
#define GL_R16UI 0x8234
#define GL_RGBA_INTEGER 0x8D99
#define GL_RED_INTEGER 0x8D94
#define GL_DEPTH_COMPONENT 0x1902
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_INT 0x1404
#define GL_UNSIGNED_INT 0x1405
#define GL_FLOAT 0x1406
#define GL_HALF_FLOAT 0x140B
#define GL_MAX_TEXTURE_SIZE 0x0D33
#define GL_SAMPLES_PASSED 0x8914
#define GL_QUERY_RESULT 0x8866
#define GL_QUERY_RESULT_AVAILABLE 0x8867
#define GL_TIME_ELAPSED 0x88BF
#define GL_TIMESTAMP 0x8E28
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_COLOR 0x1800
#define GL_NONE 0
#define GL_BACK 0x0405
#define GL_ARRAY_BUFFER 0x8892
#define GL_STREAM_DRAW 0x88E0
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_VERSION 0x1F02
#define GL_RENDERER 0x1F01
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_MAX_TEXTURE_BUFFER_SIZE 0x8C2B
#define GL_MAP_WRITE_BIT 0x0002
#define GL_MAP_INVALIDATE_RANGE_BIT 0x0004
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#define GL_MAP_UNSYNCHRONIZED_BIT 0x0020
#define GL_COLOR_LOGIC_OP 0x0BF2
#define GL_AND 0x1501
#define GL_OR 0x1507

/* The graphics card and its driver for the crash and error reports (plat_crash.c), set once the back end is ready. */
char gPortGpuInfo[192];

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
    void (*Uniform4i)(GLint, GLint, GLint, GLint, GLint);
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
    void (*QueryCounter)(GLuint, GLenum); /* TTT_GL_TIMER=2 only (not in kGlFuncs: loaded then, may be missing) */
} gl;

static const struct {
    const char *name;
    size_t offset;
} kGlFuncs[] = {
#define F(n) {"gl" #n, offsetof(__typeof__(gl), n)}
    F(GetError), F(GetString), F(Enable), F(Disable), F(Viewport), F(Scissor), F(ColorMask), F(LogicOp), F(DepthMask), F(DepthFunc),
    F(BlendFuncSeparate), F(BlendEquationSeparate), F(ClearBufferfv), F(GenTextures), F(DeleteTextures), F(BindTexture),
    F(ActiveTexture), F(TexImage2D), F(TexSubImage2D), F(TexParameteri), F(TexBuffer), F(PixelStorei), F(GenFramebuffers),
    F(DeleteFramebuffers), F(BindFramebuffer), F(FramebufferTexture2D), F(CheckFramebufferStatus), F(DrawBuffer),
    F(ReadBuffer), F(BlitFramebuffer), F(ReadPixels), F(GenBuffers), F(BindBuffer), F(BufferData), F(BufferSubData),
    F(GenVertexArrays), F(BindVertexArray), F(EnableVertexAttribArray), F(VertexAttribIPointer), F(CreateShader),
    F(ShaderSource), F(CompileShader), F(GetShaderiv), F(GetShaderInfoLog), F(CreateProgram), F(AttachShader),
    F(LinkProgram), F(GetProgramiv), F(GetProgramInfoLog), F(UseProgram), F(GetUniformLocation), F(Uniform1i),
    F(Uniform2i), F(Uniform4i), F(Uniform1ui), F(Uniform4iv), F(Uniform4uiv), F(DrawArrays), F(Finish),
    F(MapBufferRange), F(UnmapBuffer), F(GetIntegerv), F(GenerateMipmap), F(GenQueries), F(BeginQuery), F(EndQuery),
    F(GetQueryObjectuiv), F(GetQueryObjectui64v),
#undef F
};

/* ------------------------------------------------------------------------------------------------ shaders */

/* Texture units */
enum { U_VRAM, U_TAB, U_INV, U_PAL, U_STATES, U_SRC, U_STAGE, U_CLUT, U_SNAP, U_DSP0, U_DSP1, U_REPL, U_TCACHE, U_BITS };

/* GS memory in the shader: the mirror and the page tables (gs_core.c's sIn32 / sIn16 / sIn16S / sIn8 / sIn4 at rows
   0 / 32 / 96 / 160 / 224 of a 128-wide R16UI texture), gs_read() = gs_core.c's vram_loc + vloc_read. */
static const char kLib[] =
    "uniform usampler2D uVram;\n"
    "uniform usampler2D uTab;\n"
    "uint vword(uint w) {\n"
    "    uvec4 b = texelFetch(uVram, ivec2(int(w & 1023u), int((w >> 10) & 1023u)), 0);\n"
    "    return b.r | (b.g << 8) | (b.b << 16) | (b.a << 24);\n"
    "}\n"
    "uint tab(uint row, uint x, uint y) { return texelFetch(uTab, ivec2(int(x), int(row + y)), 0).r; }\n"
    "uint psm_bits(uint psm) {\n"
    "    if ((psm & 0x30u) == 0x30u) psm &= 0x0Fu;\n"
    "    if (psm == 0x01u) return 24u;\n"
    "    if (psm == 0x02u || psm == 0x0Au) return 16u;\n"
    "    if (psm == 0x13u || psm == 0x1Bu) return 8u;\n"
    "    if (psm == 0x14u || psm == 0x24u || psm == 0x2Cu) return 4u;\n"
    "    return 32u;\n"
    "}\n"
    "uint gs_read(uint bp, uint bw, uint psm, uint x, uint y) {\n"
    "    uint zx = 0u;\n"
    "    if (bw == 0u) bw = 1u;\n"
    "    if ((psm & 0x30u) == 0x30u) { zx = 0x18u; psm &= 0x0Fu; }\n"
    "    x &= 0x7FFu; y &= 0x7FFu;\n"
    "    if (psm == 0x02u || psm == 0x0Au) {\n"
    "        uint a = ((bp + (y >> 6) * 32u * bw + (x >> 6) * 32u) << 7) + (tab(psm == 0x0Au ? 96u : 32u, x & 63u, y & 63u) ^ (zx << 7));\n"
    "        return (vword((a >> 1) & 0xFFFFFu) >> ((a & 1u) * 16u)) & 0xFFFFu;\n"
    "    }\n"
    "    if (psm == 0x13u) {\n"
    "        uint a = ((bp + (y >> 6) * 32u * (bw >> 1) + (x >> 7) * 32u) << 8) + tab(160u, x & 127u, y & 63u);\n"
    "        return (vword((a >> 2) & 0xFFFFFu) >> ((a & 3u) * 8u)) & 0xFFu;\n"
    "    }\n"
    "    if (psm == 0x14u) {\n"
    "        uint a = ((bp + (y >> 7) * 32u * (bw >> 1) + (x >> 7) * 32u) << 9) + tab(224u, x & 127u, y & 127u);\n"
    "        return (vword((a >> 3) & 0xFFFFFu) >> ((a & 7u) * 4u)) & 0xFu;\n"
    "    }\n"
    "    uint w = vword((((bp + (y >> 5) * 32u * bw + (x >> 6) * 32u) << 6) + (tab(0u, x & 63u, y & 31u) ^ (zx << 6))) & 0xFFFFFu);\n"
    "    if (psm == 0x01u) return w & 0xFFFFFFu;\n"
    "    if (psm == 0x1Bu) return w >> 24;\n"
    "    if (psm == 0x24u) return (w >> 24) & 15u;\n"
    "    if (psm == 0x2Cu) return w >> 28;\n"
    "    return w;\n"
    "}\n"
    "uvec4 unpack32(uint c) { return uvec4(c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, c >> 24); }\n"
    /* gs_core.c's expand(): a stored colour of 32, 24 or 16 bits with TEXA's alpha */
    "uvec4 expandc(uint c, uint bits, uint ta0, uint ta1, bool aem) {\n"
    "    if (bits == 32u) return unpack32(c);\n"
    "    if (bits == 24u) { c &= 0xFFFFFFu; return uvec4(unpack32(c).rgb, (aem && c == 0u) ? 0u : ta0); }\n"
    "    uint a = (c & 0x8000u) != 0u ? ta1 : ((aem && (c & 0x7FFFu) == 0u) ? 0u : ta0);\n"
    "    return uvec4((c & 31u) << 3, ((c >> 5) & 31u) << 3, ((c >> 10) & 31u) << 3, a);\n"
    "}\n";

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
static const char kDrawVs[] =
    "#version 330 core\n"
    "layout(location = 0) in ivec2 aXY;\n"
    "layout(location = 1) in uint aZ;\n"
    "layout(location = 2) in uint aCol;\n"
    "layout(location = 3) in uvec3 aSTQ;\n"
    "layout(location = 4) in uint aFog;\n"
    "layout(location = 5) in uint aState;\n"
    "uniform usamplerBuffer uStates;\n"
    "uniform ivec2 uSize;\n"  /* the target in GS pixels, margins included */
    "uniform int uScale;\n"   /* GL pixels per GS pixel (T37) */
    "uniform int uMarg;\n"    /* the target's left margin in GS pixels (widescreen, T37) */
    "uniform int uZBits;\n"
    "uniform uint uZMax;\n"
    "noperspective out vec4 vCol;\n"
    "flat out uint vColF;\n"
    "noperspective out vec3 vTex;\n"
    "noperspective out float vFog;\n"
    "flat out uint vFogF;\n"
    "flat out uint vState;\n"
    "float ee_float(uint b) {\n" /* EE floats: exponent 0 is zero, exponent 255 a number */
    "    if ((b & 0x7F800000u) == 0u) return 0.0;\n"
    "    if ((b & 0x7F800000u) == 0x7F800000u) b = (b & 0x80000000u) | 0x7F7FFFFFu;\n"
    "    return uintBitsToFloat(b);\n"
    "}\n"
    "void main() {\n"
    "    uint fl = texelFetch(uStates, int(aState) * 3).x;\n"
    /* the GS's pixel (x, y) at the centre of GL's pixel (x, y); scaled, at the centre of the first of its S x S pixels,
       so that the others sample inside it (a UV sprite never reaches the texel before its first: no seams) */
    "    vec2 p = vec2(aXY) * 0.0625 + vec2(float(uMarg), 0.0) + 0.5 / float(uScale);\n"
    "    float z = uZBits > 0 ? float(min(aZ, uZMax)) * exp2(float(1 - uZBits)) - 1.0 : 0.0;\n"
    "    gl_Position = vec4(p * 2.0 / vec2(uSize) - 1.0, z, 1.0);\n"
    "    vCol = vec4(float(aCol & 255u), float((aCol >> 8) & 255u), float((aCol >> 16) & 255u), float(aCol >> 24));\n"
    "    vColF = aCol;\n"
    "    vTex = (fl & 2u) != 0u ? vec3(float(int(aSTQ.x)), float(int(aSTQ.y)), 1.0) : vec3(ee_float(aSTQ.x), ee_float(aSTQ.y), ee_float(aSTQ.z));\n"
    "    vFog = float(aFog);\n"
    "    vFogF = aFog;\n"
    "    vState = aState;\n"
    "}\n";

static const char kDrawFs[] =
    "uniform usamplerBuffer uStates;\n"
    "uniform usampler2D uPal;\n"
    "uniform sampler2D uSnap;\n" /* the snapshot of the target the texture is (scaled / widescreen, T37) */
    "uniform sampler2D uRepl;\n" /* a texture pack's replacement of the texture (T39, docs/port/textures.md) */
    "uniform usampler2D uTCache;\n" /* the texture cache: textures decoded once (tc_lookup) */
    "uniform int uScale;\n"
    "uniform int uPass;\n"     /* 3: the texture cache's check (TTT_GS_TEXCHECK): only pixels where it differs pass */
    "noperspective in vec4 vCol;\n"
    "flat in uint vColF;\n"
    "noperspective in vec3 vTex;\n"
    "noperspective in float vFog;\n"
    "flat in uint vFogF;\n"
    "flat in uint vState;\n"
    "#ifdef SINGLE\n"
    "layout(location = 0) out vec4 oCol;\n"
    "#else\n"
    "layout(location = 0, index = 0) out vec4 oCol;\n"
    "layout(location = 0, index = 1) out vec4 oFac;\n"
    "#endif\n"
    "uvec4 s0, s1, s2;\n"
    "bool gDirect = false;\n" /* the check: texels from GS memory even when cached */
    "int wrapc(int u, uint wm, int size, int mn, int mx) {\n"
    "    if (wm == 0u) return u & (size - 1);\n"
    "    if (wm == 1u) return u < 0 ? 0 : (u >= size ? size - 1 : u);\n"
    "    if (wm == 2u) return u < mn ? mn : (u > mx ? mx : u);\n"
    "    return (u & mn) | mx;\n"
    "}\n"
    "uvec4 texel(int u, int v) {\n"
    "    uint tpsm = (s0.y >> 20) & 63u, bits = psm_bits(tpsm), lw = (s0.y >> 26) & 15u, lh = s0.z & 15u;\n"
    "    int tw = 1 << min(lw, 10u), th = 1 << min(lh, 10u);\n"
    "    u = wrapc(u, (s0.z >> 4) & 3u, tw, int(s0.w & 1023u), int((s0.w >> 10) & 1023u));\n"
    "    v = wrapc(v, (s0.z >> 6) & 3u, th, int(s1.x & 1023u), int((s1.x >> 10) & 1023u));\n"
    "#ifdef CACHED\n"
    "    return texelFetch(uTCache, ivec2(u + int(s2.y & 8191u) - 1024, v + int((s2.y >> 13) & 8191u) - 1024), 0);\n"
    "#else\n"
    "    if (!gDirect && (s2.y & 0x80000000u) != 0u) return texelFetch(uTCache, ivec2(u + int(s2.y & 8191u) - 1024, v + int((s2.y >> 13) & 8191u) - 1024), 0);\n"
    "    uint c = gs_read(s0.y & 0x3FFFu, (s0.y >> 14) & 63u, tpsm, uint(u), uint(v));\n"
    "    if (bits <= 8u) return texelFetch(uPal, ivec2(int(c), int((s0.z >> 8) & 0xFFFFu)), 0);\n"
    "    return expandc(c, bits, s1.y & 255u, (s1.y >> 8) & 255u, (s0.x & (1u << 19)) != 0u);\n"
    "#endif\n"
    "}\n"
    /* a texel of a target's snapshot at full resolution: (hu, hv) in its GL pixels, its margin in s2.y; the wrap mode
       on the GS texel, the left margin unwrapped; stored as the GS would (16 bits: 5 per channel), then TEXA */
    "#ifndef CACHED\n"
    "int fdiv(int a, int b) { return a >= 0 ? a / b : -((b - 1 - a) / b); }\n"
    "uvec4 snap_texel(int hu, int hv) {\n"
    "    int S = uScale, m = int(s2.y), u = fdiv(hu, S), v = fdiv(hv, S), su = hu - u * S, sv = hv - v * S;\n"
    "    uint tpsm = (s0.y >> 20) & 63u, bits = psm_bits(tpsm), lw = (s0.y >> 26) & 15u, lh = s0.z & 15u;\n"
    "    int tw = 1 << min(lw, 10u), th = 1 << min(lh, 10u);\n"
    "    if (u >= 0 || u < -m) u = wrapc(u, (s0.z >> 4) & 3u, tw, int(s0.w & 1023u), int((s0.w >> 10) & 1023u));\n"
    "    v = wrapc(v, (s0.z >> 6) & 3u, th, int(s1.x & 1023u), int((s1.x >> 10) & 1023u));\n"
    "    ivec2 ts = textureSize(uSnap, 0);\n"
    "    vec4 f = texelFetch(uSnap, clamp(ivec2((u + m) * S + su, v * S + sv), ivec2(0), ts - 1), 0);\n"
    "    uvec4 b = uvec4(uvec3(clamp(f.rgb, 0.0, 1.0) * 255.0 + 0.5), uint(clamp(f.a * 128.0, 0.0, 255.0) + 0.5));\n"
    "    uint ta0 = s1.y & 255u, ta1 = (s1.y >> 8) & 255u;\n"
    "    bool aem = (s0.x & (1u << 19)) != 0u;\n"
    "    if (bits == 16u) return expandc((b.r >> 3) | ((b.g >> 3) << 5) | ((b.b >> 3) << 10) | (b.a >= 128u ? 0x8000u : 0u), 16u, ta0, ta1, aem);\n"
    "    return expandc(b.r | (b.g << 8) | (b.b << 16) | (b.a << 24), bits, ta0, ta1, aem);\n"
    "}\n"
    "#ifdef SNAP\n"
    "uvec4 tap(bool snap, int u, int v) { return snap_texel(u, v); }\n"
    "#else\n"
    "uvec4 tap(bool snap, int u, int v) { return snap ? snap_texel(u, v) : texel(u, v); }\n"
    "#endif\n"
    "#else\n"
    "uvec4 tap(bool snap, int u, int v) { return texel(u, v); }\n"
    "#endif\n"
    "uvec4 sample_tex(int u16, int v16, float q) {\n"
    "    uint fl = s0.x, filterMode = (fl >> 7) & 3u;\n"
    "#if defined(CACHED)\n"
    "    bool linear = filterMode == 1u, snap = false;\n"
    "#elif defined(SNAP)\n"
    "    bool linear = filterMode == 1u, snap = true;\n"
    "#else\n"
    "    bool linear = filterMode == 1u, snap = (fl & 0x80000000u) != 0u;\n"
    "#endif\n"
    "    if (filterMode == 2u) {\n"
    "        int lodk = int(s0.w >> 20); if (lodk >= 2048) lodk -= 4096;\n"
    "        int lod = (fl & (1u << 14)) != 0u ? lodk : (int(floor(-log2(max(abs(q), 1e-30)) * 16.0)) << ((fl >> 15) & 3u)) + lodk;\n"
    "        linear = lod <= 0 ? (fl & (1u << 17)) != 0u : (fl & (1u << 18)) != 0u;\n"
    "    }\n"
    "    if (snap) { u16 = clamp(u16, -(1 << 24), 1 << 24) * uScale; v16 = clamp(v16, -(1 << 24), 1 << 24) * uScale; }\n" /* 1/16 of its GL pixels */
    "    if (!linear) return tap(snap, u16 >> 4, v16 >> 4);\n"
    "    u16 -= 8; v16 -= 8;\n"
    "    int u0 = u16 >> 4, v0 = v16 >> 4;\n"
    "    uint fu = uint(u16 & 15), fv = uint(v16 & 15);\n"
    "    uvec4 c00 = tap(snap, u0, v0);\n"
    "    if (fu == 0u && fv == 0u) return c00;\n"
    "    uvec4 c10 = tap(snap, u0 + 1, v0), c01 = tap(snap, u0, v0 + 1), c11 = tap(snap, u0 + 1, v0 + 1);\n"
    "    return (c00 * ((16u - fu) * (16u - fv)) + c10 * (fu * (16u - fv)) + c01 * ((16u - fu) * fv) + c11 * (fu * fv)) >> 8;\n"
    "}\n"
    /* T39: the replacement instead of the texture, at its own resolution: the coordinate in texels of the GS texture
       (1/16), wrapped as CLAMP says (REPEAT by the sampler, clamps on the edge texels' centres), then the replacement's
       mip-mapped bilinear filter (TEX1 linear) or its nearest texel; its values are the GS's (alpha 0x80 = 1.0) */
    "#if !defined(CACHED) && !defined(SNAP)\n"
    "float rwrap(float x, uint wm, float size, uint mn, uint mx, float halfTexel) {\n"
    "    if (wm == 1u) return clamp(x, halfTexel, size - halfTexel);\n"
    "    if (wm == 2u) return clamp(x, float(mn) + halfTexel, float(mx) + 1.0 - halfTexel);\n"
    "    if (wm == 3u) return float((int(floor(x)) & int(mn)) | int(mx)) + fract(x);\n"
    "    return x;\n"
    "}\n"
    "uvec4 repl_sample(int u16, int v16) {\n"
    "    uint lw = (s0.y >> 26) & 15u, lh = s0.z & 15u, fl = s0.x, filterMode = (fl >> 7) & 3u;\n"
    "    vec2 ts = vec2(float(1 << min(lw, 10u)), float(1 << min(lh, 10u))), rs = vec2(textureSize(uRepl, 0));\n"
    "    vec2 o = vec2(float((s2.z >> 1) & 2047u), float(s2.w & 4095u)), sz = vec2(float((s2.z >> 12) & 4095u), float((s2.w >> 12) & 4095u));\n"
    "    vec2 p = vec2(float(u16), float(v16)) * 0.0625, h = 0.5 * sz / rs;\n"
    "    vec2 g = p / sz, gx = dFdx(g), gy = dFdy(g);\n"
    "    p.x = rwrap(p.x, (s0.z >> 4) & 3u, ts.x, s0.w & 1023u, (s0.w >> 10) & 1023u, h.x);\n"
    "    p.y = rwrap(p.y, (s0.z >> 6) & 3u, ts.y, s1.x & 1023u, (s1.x >> 10) & 1023u, h.y);\n"
    "    vec2 c = (p - o) / sz;\n"
    "    bool linear = filterMode == 1u || (filterMode == 2u && (fl & (3u << 17)) != 0u);\n"
    "    vec4 f = linear ? textureGrad(uRepl, c, gx, gy) : textureLod(uRepl, (floor(c * rs) + 0.5) / rs, 0.0);\n"
    "    return uvec4(f * 255.0 + 0.5);\n"
    "}\n"
    "#endif\n"
    "int stq(float s, float q, uint lsize) {\n"
    "    float r = trunc(s / (q == 0.0 ? 1e-30 : q) * float(16 << lsize));\n"
    "    return int(clamp(r, -1073741823.0, 1073741823.0));\n"
    "}\n"
    "void main() {\n"
    "    int st = int(vState) * 3;\n"
    "    s0 = texelFetch(uStates, st); s1 = texelFetch(uStates, st + 1); s2 = texelFetch(uStates, st + 2);\n"
    "    uint fl = s0.x;\n"
    "    ivec2 pix = ivec2(gl_FragCoord.xy) / uScale;\n" /* the GS pixel, margin included (so is the scissor) */
    "    if (pix.x < int(s1.z & 0xFFFFu) || pix.x > int(s1.z >> 16) || pix.y < int(s1.w & 0xFFFFu) || pix.y > int(s1.w >> 16)) discard;\n"
    "    bool gouraud = (fl & 32u) != 0u;\n"
    "    uvec4 c = gouraud ? uvec4(clamp(vCol, 0.0, 255.0)) : unpack32(vColF);\n"
    "    if ((fl & 1u) != 0u) {\n"
    "        int u16, v16;\n"
    "        if ((fl & 2u) != 0u) { u16 = int(floor(vTex.x)); v16 = int(floor(vTex.y)); }\n"
    "        else { u16 = stq(vTex.x, vTex.z, (s0.y >> 26) & 15u); v16 = stq(vTex.y, vTex.z, s0.z & 15u); }\n"
    "#if defined(CACHED) || defined(SNAP)\n"
    "        uvec4 tc = sample_tex(u16, v16, vTex.z);\n"
    "#else\n"
    "        if (uPass == 3) {\n"
    "            if ((fl & 0x80000000u) != 0u || (s2.z & 1u) != 0u || (s2.y & 0x80000000u) == 0u) discard;\n"
    "            uvec4 a = sample_tex(u16, v16, vTex.z);\n"
    "            gDirect = true;\n"
    "            if (all(equal(a, sample_tex(u16, v16, vTex.z)))) discard;\n"
    "            oCol = vec4(1.0);\n"
    "            return;\n"
    "        }\n"
    "        uvec4 tc = (s2.z & 1u) != 0u ? repl_sample(u16, v16) : sample_tex(u16, v16, vTex.z);\n"
    "#endif\n"
    "        uint tfx = (fl >> 2) & 3u;\n"
    "        bool tcc = (fl & 16u) != 0u;\n"
    "        uvec3 rgb = tfx == 0u ? (tc.rgb * c.rgb) >> 7 : (tfx == 1u ? tc.rgb : ((tc.rgb * c.rgb) >> 7) + c.a);\n"
    "        uint a = !tcc ? c.a : (tfx == 0u ? (tc.a * c.a) >> 7 : (tfx == 2u ? tc.a + c.a : tc.a));\n"
    "        c = min(uvec4(rgb, a), uvec4(255u));\n"
    "    }\n"
    "    if (uPass == 3) discard;\n"
    "    if ((fl & 64u) != 0u) {\n"
    "        uint f = gouraud ? uint(clamp(vFog, 0.0, 255.0)) : min(vFogF, 255u);\n"
    "        uvec3 fc = unpack32(s2.x).rgb;\n"
    "        c.rgb = (c.rgb * f + fc * (255u - f)) >> 8;\n"
    "    }\n"
    "    uint sa = c.a;\n"
    "    if ((fl & 1024u) != 0u && uPass != 0) {\n"
    "        uint atst = (fl >> 11) & 7u, aref = s0.z >> 24;\n"
    "        bool pass = atst == 1u || (atst == 2u && sa < aref) || (atst == 3u && sa <= aref) || (atst == 4u && sa == aref) ||\n"
    "                    (atst == 5u && sa >= aref) || (atst == 6u && sa > aref) || (atst == 7u && sa != aref);\n"
    "        if (pass == (uPass == 2)) discard;\n"
    "    }\n"
    "    float ks = 1.0, kd = 0.0;\n"
    "    if ((fl & (1u << 21)) != 0u && !((fl & (1u << 20)) != 0u && sa < 128u)) {\n"
    "        uint as_ = (fl >> 22) & 3u, bs = (fl >> 24) & 3u, cs = (fl >> 26) & 3u, ds = (fl >> 28) & 3u;\n"
    "        float cc = (cs == 0u ? float(sa) : (cs == 1u ? 128.0 : float((s1.x >> 20) & 255u))) / 128.0;\n"
    "        ks = abs((as_ == 0u ? cc : 0.0) - (bs == 0u ? cc : 0.0) + (ds == 0u ? 1.0 : 0.0));\n"
    "        kd = abs((as_ == 1u ? cc : 0.0) - (bs == 1u ? cc : 0.0) + (ds == 1u ? 1.0 : 0.0));\n"
    "    }\n"
    "    oCol = vec4(min(vec3(c.rgb) * ks, 255.0) / 255.0, float((fl & 512u) != 0u ? sa | 128u : sa) / 128.0);\n"
    "#ifndef SINGLE\n"
    "    oFac = vec4(0.0, 0.0, 0.0, kd);\n"
    "#endif\n"
    "}\n";

/* A rectangle of a target, for the passes below: (x0, y0)-(x1, y1) in pixels of a uTarget-sized target. */
static const char kRectVs[] =
    "#version 330 core\n"
    "uniform ivec4 uRect;\n"
    "uniform ivec2 uTarget;\n"
    "void main() {\n"
    "    int i = gl_VertexID;\n"
    "    vec2 p = vec2((i & 1) != 0 ? uRect.z : uRect.x, i >= 2 ? uRect.w : uRect.y);\n"
    "    gl_Position = vec4(p / vec2(uTarget) * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

/* Resolve: a target's pixels into their GS words (drawn over the mirror's rows of the target's pages). The inverse page
   tables give the pixel of each word (32 bits) or half word (16 bits): rows 0 / 32 / 96 of a 64-wide R16UI texture,
   x | y << 8. */
static const char kResolveFs[] =
    "#version 330 core\n"
    "uniform sampler2D uSrc;\n"
    "uniform usampler2D uInv;\n"
    "uniform uvec4 uBuf;\n" /* bp (blocks, page aligned), bw, psm, 1 = depth */
    "uniform ivec2 uSM;\n"  /* the target's scale and margin: a GS pixel is its first GL pixel (as the GS samples it) */
    "out uvec4 oWord;\n"
    "uint inv(uint row, uint e) { return texelFetch(uInv, ivec2(int(e & 63u), int(row + (e >> 6))), 0).r; }\n"
    "uint px32(ivec2 p, uint psm) {\n"
    "    p = (p + ivec2(uSM.y, 0)) * uSM.x;\n"
    "    if (uBuf.w != 0u) {\n"
    "        float d = texelFetch(uSrc, p, 0).r;\n"
    "        if (psm == 0x00u) return uint(min(d * 4294967296.0, 4294967295.0));\n"
    "        if (psm == 0x01u) return uint(min(d * 16777216.0 + 0.5, 16777215.0));\n"
    "        return uint(min(d * 65536.0 + 0.5, 65535.0));\n"
    "    }\n"
    "    vec4 f = texelFetch(uSrc, p, 0);\n"
    "    uvec4 b = uvec4(uvec3(clamp(f.rgb, 0.0, 1.0) * 255.0 + 0.5), uint(clamp(f.a * 128.0, 0.0, 255.0) + 0.5));\n"
    "    if (psm == 0x02u || psm == 0x0Au) return (b.r >> 3) | ((b.g >> 3) << 5) | ((b.b >> 3) << 10) | (b.a >= 128u ? 0x8000u : 0u);\n"
    "    return b.r | (b.g << 8) | (b.b << 16) | (b.a << 24);\n"
    "}\n"
    "void main() {\n"
    "    uint w = uint(gl_FragCoord.y) * 1024u + uint(gl_FragCoord.x);\n"
    "    uint page = (w >> 11) - (uBuf.x >> 5), bw = max(uBuf.y, 1u);\n"
    "    uint ppx = page % bw, ppy = page / bw, o = w & 2047u, psm = uBuf.z & 0x0Fu, zx = uBuf.w != 0u ? 0x18u : 0u, word;\n"
    "    if (psm == 0x02u || psm == 0x0Au) {\n"
    "        uint row = psm == 0x0Au ? 96u : 32u;\n"
    "        uint e0 = inv(row, (o * 2u) ^ (zx << 7)), e1 = inv(row, (o * 2u + 1u) ^ (zx << 7));\n"
    "        word = px32(ivec2(int(ppx * 64u + (e0 & 255u)), int(ppy * 64u + (e0 >> 8))), psm) |\n"
    "               (px32(ivec2(int(ppx * 64u + (e1 & 255u)), int(ppy * 64u + (e1 >> 8))), psm) << 16);\n"
    "    } else {\n"
    "        uint e = inv(0u, o ^ (zx << 6));\n"
    "        word = px32(ivec2(int(ppx * 64u + (e & 255u)), int(ppy * 32u + (e >> 8))), psm);\n"
    "    }\n"
    "    oWord = uvec4(word & 255u, (word >> 8) & 255u, (word >> 16) & 255u, word >> 24);\n"
    "}\n";

/* Load: a target's pixels from GS memory (the mirror). */
static const char kLoadFs[] =
    "uniform uvec4 uBuf;\n" /* bp, bw, psm, depth bits (0: colour) */
    "uniform ivec2 uSM;\n"  /* scale, margin: the margins load black (depth 0) */
    "out vec4 oCol;\n"
    "void main() {\n"
    "    ivec2 q = ivec2(gl_FragCoord.xy) / uSM.x - ivec2(uSM.y, 0);\n"
    "    if (q.x < 0 || q.x >= int(max(uBuf.y, 1u)) * 64) { oCol = vec4(0.0); gl_FragDepth = 0.0; return; }\n"
    "    uvec2 p = uvec2(q);\n"
    "    uint v = gs_read(uBuf.x, uBuf.y, uBuf.z, p.x, p.y), bits = psm_bits(uBuf.z);\n"
    "    if (uBuf.w != 0u) { gl_FragDepth = float(v) * exp2(-float(uBuf.w)); oCol = vec4(0.0); return; }\n"
    "    uvec4 c = bits == 16u ? uvec4((v & 31u) << 3, ((v >> 5) & 31u) << 3, ((v >> 10) & 31u) << 3, (v & 0x8000u) != 0u ? 128u : 0u)\n"
    "                          : unpack32(bits == 24u ? v & 0xFFFFFFu : v);\n"
    "    oCol = vec4(vec3(c.rgb) / 255.0, float(c.a) / 128.0);\n"
    "    gl_FragDepth = gl_FragCoord.z;\n"
    "}\n";

/* The texture cache (tc_lookup): a texture's texels into its rectangle of the cache, as texel() of kDrawFs reads them
   from GS memory (CLUT row or TEXA applied). */
static const char kTexDecodeFs[] =
    "uniform usampler2D uPal;\n"
    "uniform uvec4 uTd;\n" /* tbp | tbw << 14 | tpsm << 20, CLUT row, ta0 | ta1 << 8 | aem << 16, the first texel u | v << 16 */
    "uniform ivec2 uTo;\n" /* where that texel goes in the cache */
    "out uvec4 oTex;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy) - uTo;\n"
    "    uint tpsm = (uTd.x >> 20) & 63u, bits = psm_bits(tpsm);\n"
    "    uint c = gs_read(uTd.x & 0x3FFFu, (uTd.x >> 14) & 63u, tpsm, (uTd.w & 0xFFFFu) + uint(p.x), (uTd.w >> 16) + uint(p.y));\n"
    "    oTex = bits <= 8u ? texelFetch(uPal, ivec2(int(c), int(uTd.y)), 0) : expandc(c, bits, uTd.z & 255u, (uTd.z >> 8) & 255u, (uTd.z & 0x10000u) != 0u);\n"
    "}\n";

/* Staged copy into the mirror (only some bytes of the words: the colour mask). */
static const char kStageFs[] =
    "#version 330 core\n"
    "uniform usampler2D uStage;\n"
    "out uvec4 oWord;\n"
    "void main() { oWord = texelFetch(uStage, ivec2(gl_FragCoord.xy), 0); }\n";

/* Issue 11: the bits uploads wrote into pages the GPU drew, into the mirror with logic operations (push): pass 0 under
   AND clears those bits, pass 1 under OR sets the CPU copy's there. The mirror's other bits stay the GPU's. */
static const char kBitsFs[] =
    "#version 330 core\n"
    "uniform usampler2D uStage;\n"
    "uniform usampler2D uBits;\n"
    "uniform int uPass;\n"
    "out uvec4 oWord;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    uvec4 m = texelFetch(uBits, p, 0);\n"
    "    oWord = uPass == 0 ? ~m & 255u : texelFetch(uStage, p, 0) & m;\n"
    "}\n";

/* The CLUT buffer on the GPU, for CLUT loads from pages the GPU drew (T30 batch 4: no read back). A row of a 512-wide
   R16UI texture holds the whole buffer (gs_core.c's clut[512] halves); the halves the CPU copy knows come as uniforms,
   the others from the previous GPU row. */
static const char kClutLib[] =
    "uniform usampler2D uClut;\n"
    "uniform int uRow;\n"       /* the GPU row with the halves the CPU copy lacks (-1: none) */
    "uniform uvec4 uCpu[64];\n" /* the CPU copy: two halves per word */
    "uniform uvec4 uUnk[4];\n"  /* bit h: half h only on the GPU */
    "uint half_(uint h) {\n"
    "    if (uRow >= 0 && ((uUnk[h >> 7][(h >> 5) & 3u] >> (h & 31u)) & 1u) != 0u) return texelFetch(uClut, ivec2(int(h), uRow), 0).r;\n"
    "    uint w = uCpu[h >> 3][(h >> 1) & 3u];\n"
    "    return (h & 1u) != 0u ? w >> 16 : w & 0xFFFFu;\n"
    "}\n";

/* A CLUT load (gs_core.c's clut_fill) into a new row: the halves it writes from the mirror, the others kept. */
static const char kClutLoadFs[] =
    "uniform uvec4 uLd;\n" /* cbp, cpsm, entries | csa << 16 | csm << 31, TEXCLUT: cbw | cou << 6 | cov << 12 */
    "out uvec4 oHalf;\n"
    "void main() {\n"
    "    uint h = uint(gl_FragCoord.x), cpsm = uLd.y, n = uLd.z & 0xFFFFu, csa = (uLd.z >> 16) & 31u, i = 512u;\n"
    "    bool c32 = cpsm == 0u || cpsm == 1u;\n"
    "    uint base = n == 256u ? 0u : (c32 ? (csa * 16u) & 255u : csa * 16u), e = c32 ? h & 255u : h;\n"
    "    if (e >= base && e < base + n) i = e - base;\n"
    "    if (i == 512u) { oHalf = uvec4(half_(h), 0u, 0u, 0u); return; }\n"
    "    uint x, y, bw = 1u;\n"
    "    if ((uLd.z >> 31) != 0u) { bw = uLd.w & 63u; x = ((uLd.w >> 6) & 63u) * 16u + i; y = (uLd.w >> 12) & 1023u; }\n"
    "    else if (n == 256u) { uint k = (i & 0xE7u) | ((i & 8u) << 1) | ((i & 0x10u) >> 1); x = k & 15u; y = k >> 4; }\n"
    "    else { x = i & 7u; y = i >> 3; }\n"
    "    uint c = gs_read(uLd.x, bw, c32 ? 0u : cpsm, x, y);\n"
    "    oHalf = uvec4(c32 && h >= 256u ? c >> 16 : c & 0xFFFFu, 0u, 0u, 0u);\n"
    "}\n";

/* A CLUT row for the draws (pal_row) from the buffer: gs_core.c's clut_read through TEXA. */
static const char kClutExpandFs[] =
    "uniform uvec4 uEx;\n" /* cpsm, csa, entries, TEXA: ta0 | ta1 << 8 | aem << 16 */
    "out uvec4 oCol;\n"
    "void main() {\n"
    "    uint i = uint(gl_FragCoord.x), cpsm = uEx.x, e = uEx.z == 256u ? i : uEx.y * 16u + i;\n"
    "    if (i >= uEx.z) { oCol = uvec4(0u); return; }\n"
    "    if (cpsm == 0u || cpsm == 1u) { e &= 255u; oCol = unpack32(half_(e) | (half_(e + 256u) << 16)); return; }\n"
    "    oCol = expandc(half_(e & 511u), 16u, uEx.w & 255u, (uEx.w >> 8) & 255u, ((uEx.w >> 16) & 1u) != 0u);\n"
    "}\n";

/* The display: gs_core.c's display_into() on the mirror, or (T37) on a target or a target's snapshot at full resolution.
   The picture is (width + 2 margins) x lines GS pixels, uOut.x GL pixels each; the margins are black unless a circuit
   reads a target whose margins were drawn (widescreen). */
static const char kDisplayFs[] =
    "uniform uvec4 uCa[2];\n" /* per circuit: fbp, fbw, psm, dbx | dby << 16 */
    "uniform ivec4 uCb[2];\n" /* per circuit: x0, y0, width, lines */
    "uniform uvec4 uMode;\n"  /* PMODE, BGCOLOR, lines per buffer line, 0 */
    "uniform ivec4 uMain;\n"  /* the main circuit's x0, y0, width */
    "uniform ivec4 uTex[2];\n" /* per circuit: 1 = from uDsp0 / uDsp1 (a target), its margin, margins drawn, lines per buffer line */
    "uniform ivec2 uOut;\n"   /* scale, the picture's margin */
    "uniform sampler2D uDsp0;\n"
    "uniform sampler2D uDsp1;\n"
    "out vec4 oCol;\n"
    "uvec4 cpix(int k, int x, int r, ivec2 f, out bool inn) {\n"
    "    int m = uTex[k].x != 0 && uTex[k].z != 0 ? uTex[k].y : 0;\n"
    "    uint bits = psm_bits(uCa[k].z);\n"
    "    inn = !(x < -m || r < 0 || x >= uCb[k].z + m || r >= uCb[k].w);\n"
    "    if (!inn) return uvec4(0u);\n"
    "    if (uTex[k].x != 0) {\n"
    "        ivec2 p = ivec2((int(uCa[k].w & 0xFFFFu) + x + uTex[k].y) * uOut.x + f.x,\n"
    "                        int(uCa[k].w >> 16) * uOut.x + (r * uOut.x + f.y) / uTex[k].w);\n"
    "        vec4 f = k == 0 ? texelFetch(uDsp0, p, 0) : texelFetch(uDsp1, p, 0);\n"
    "        uvec4 b = uvec4(uvec3(clamp(f.rgb, 0.0, 1.0) * 255.0 + 0.5), uint(clamp(f.a * 128.0, 0.0, 255.0) + 0.5));\n"
    "        if (bits == 16u) return uvec4(b.rgb & 0xF8u, b.a >= 128u ? 128u : 0u);\n"
    "        return bits == 24u ? uvec4(b.rgb, 128u) : b;\n"
    "    }\n"
    "    uint v = gs_read(uCa[k].x, uCa[k].y, uCa[k].z, (uCa[k].w & 0xFFFFu) + uint(x), (uCa[k].w >> 16) + uint(r) / uMode.z);\n"
    "    if (bits == 16u) return uvec4((v & 31u) << 3, ((v >> 5) & 31u) << 3, ((v >> 10) & 31u) << 3, (v & 0x8000u) != 0u ? 128u : 0u);\n"
    "    if (bits == 24u) return uvec4(unpack32(v).rgb, 128u);\n"
    "    return unpack32(v);\n"
    "}\n"
    "void main() {\n"
    "    int S = uOut.x, X = int(gl_FragCoord.x), Y = int(gl_FragCoord.y), r = Y / S, x = X / S - uOut.y;\n"
    "    ivec2 f = ivec2(X - (X / S) * S, Y - r * S);\n"
    "    int ax = x + uMain.x, ar = r + uMain.y;\n"
    "    uint pm = uMode.x;\n"
    "    bool en1 = (pm & 1u) != 0u, en2 = (pm & 2u) != 0u, mmod = (pm & 32u) != 0u, slbg = (pm & 128u) != 0u, inn;\n"
    "    uvec3 base = x < 0 || x >= uMain.z ? uvec3(0u) : unpack32(uMode.y).rgb, o;\n"
    "    if (en2 && !slbg) { uvec4 p = cpix(1, ax - uCb[1].x, ar - uCb[1].y, f, inn); if (inn) base = p.rgb; }\n"
    "    o = base;\n"
    "    if (en1) {\n"
    "        uvec4 p = cpix(0, ax - uCb[0].x, ar - uCb[0].y, f, inn);\n"
    "        if (inn) { uint a = mmod ? (pm >> 8) & 255u : min(p.a * 2u, 255u); o = (p.rgb * a + base * (255u - a) + 127u) / 255u; }\n"
    "    }\n"
    "    oCol = vec4(vec3(o) / 255.0, 1.0);\n"
    "}\n";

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
    GLuint tex;
    int w;
    /* T37 */
    int m;                  /* widescreen margin left and right (GS pixels; a 640-wide target only) */
    int tw, th;             /* the texture's size: (w + 2 m) x rows GS pixels, sScale GL pixels each */
    GLuint snap, snapFbo;   /* a copy for texture reads of it at full resolution (snap_update) */
    int snapDirty, sx0, sx1, sy0, sy1; /* the rectangle drawn since that copy (GS pixels; x from -m) */
    uint32_t snapGen;       /* the copy's serial number */
    uint32_t mgen, snapMgen; /* the window picture its margins were last drawn in (and as of the copy) */
    int copyOf;             /* 1 + the target whose snapshot copyGen it holds, halved vertically (the game's flicker filter) */
    uint32_t copyGen;
} Rt;

typedef struct GlVtx {
    int32_t x, y;
    uint32_t z, rgba, s, t, q, fog, state;
} GlVtx;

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
    uint16_t dfunc;         /* the depth test (0: none) */
    uint16_t pad2;
    GLuint repl;            /* a texture pack's replacement the primitives sample instead (T39), 0 none */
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
static GLuint sVramTex, sVramFbo, sTabTex, sInvTex, sPalTex, sStateBuf, sStateTex, sStageTex, sDispTex, sDispFbo;
static GLuint sVbo, sVao, sEmptyVao;
static GLuint sProgDraw[8], sProgResolve, sProgLoad, sProgStage, sProgDisplay, sProgClutLoad, sProgClutExpand;
#define CLUT_ROWS 64 /* GPU CLUT buffers per texture; two textures, the rows taking turns (a pass reads the previous row) */
static GLuint sClutTex[2], sClutFbo[2], sPalFbo;
static struct { GLint rect, target, row, cpu, unk, arg; } uClutLoad, uClutExpand;
/* The CLUT buffer's halves only the GPU has (sClutTex row sClutGpu: serial number, row (n >> 1) % CLUT_ROWS of texture
   n & 1); sClutHash is then a serial number (with the top bit set) instead of the content's hash. */
static uint32_t sClutUnk[16], sClutGpu, sClutSerial;
static int sClutUnkAny;
static uint32_t sMirrorGen; /* bumped whenever the mirror changes (resolves, pushes) */
/* The last load run on the GPU: the same one again, on the buffer it left and the same mirror, changes nothing (the game
   sends TEX0 with CLD 1 before every batch) */
static struct { uint64_t key, ktc, after; uint32_t mirrorGen; } sLastGpuLoad;
static struct { GLint size, zbits, zmax, pass, scale, marg; } uDraw[8];
static struct { GLint rect, target, buf, sm; } uResolve, uLoad, uStage;
static struct { GLint rect, target, ca, cb, mode, main, tex, out; } uDisp;
static Rt sRt[MAX_RT];
static uint32_t sRtGen;     /* bumped when a target may come, go or change its buffer (rt_find, rt_drop): sSame */
static struct { int c, z; GLuint fbo; } sFbo[48];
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
static GLuint sBitsTex, sProgBits;
static struct { GLint rect, target, pass; } uBits;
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
static struct { uint64_t ver; uint32_t cpsm, csa, bits; uint64_t texa; int row; } sPalKey = {0, 0, 0, 0, 0, -1};
static uint32_t sPalKeySet; /* bumped when sPalKey's fields are set (pal_row's slow path, a state reset): sSame */
static GlVtx *sV;
static uint32_t sNv;
static uint32_t (*sS)[12];
static uint32_t sNs;
static uint32_t sVbBase, sStBase, sStRing; /* where the next flush writes in the rings (vertices, state records) */
/* A draw call: the primitives sharing the fixed-function state (a two-pass alpha test also needs the same state record,
   as the GS's own batches: its failing pixels are drawn after the passing ones of the whole batch). */
typedef struct Batch {
    Key k;
    uint32_t first, count;
    int disjoint;           /* two-pass: its primitives cover different pixels (sShape), so drawn in any order */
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
static GLuint *sTpTex;      /* per replacement: its GL texture (0: not uploaded yet) */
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
} TcSlot;
#define TC_SLOTS 4096
static TcSlot sTcSlot[TC_SLOTS];
static struct { uint64_t k0, k1, k2, clock; int slot; } sTcLast = {0, 0, 0, 0, -1};
static TcSlot *sTcDrawn;    /* the entry tc_lookup last returned: prim marks it drawn once the primitive is queued */
static uint32_t sTcGen;     /* bumped when an entry is made, made again or dropped (prim's kept answers of tc_lookup) */
static int sTcOn, sTcCheck, sTcTarget, sTcW, sTcH, sTcNextY; /* sTcTarget: TTT_GS_TEXTARGET (tc_lookup, tc_narrow) */
static struct { int y, x; } sTcShelf[11];  /* per height class (1 << c rows): the open shelf (y < 0: none) */
static GLuint sTcTex, sTcFbo, sTcQuery, sProgTexDecode;
static struct { GLint rect, target, arg, org; } uTexDecode;
static uint32_t sPalEpoch;  /* bumped when the CLUT rows start again from 0 */
static uint32_t sFlushes;   /* flushes so far */
static struct { uint32_t decodes, rtDecodes, hits, direct, resets, checked, differing; uint64_t texels, rtTexels; } sTcStat;

/* ------------------------------------------------------------------------------------------------ helpers */

static GLuint shader(GLenum type, const char *a, const char *b, const char *c, char *why, int whylen) {
    const char *src[3] = {a, b, c};
    GLuint s = gl.CreateShader(type);
    GLint ok = 0;
    gl.ShaderSource(s, 3, src, NULL);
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

static GLuint program(const char *vs, const char *fs, const char *fsLib, char *why, int whylen) {
    GLuint v = shader(GL_VERTEX_SHADER, vs, "", "", why, whylen), f, p;
    GLint ok = 0;
    if (v == 0) {
        return 0;
    }
    f = fsLib != NULL ? shader(GL_FRAGMENT_SHADER, "#version 330 core\n", fsLib, fs, why, whylen)
                      : shader(GL_FRAGMENT_SHADER, fs, "", "", why, whylen);
    if (f == 0) {
        return 0;
    }
    p = gl.CreateProgram();
    gl.AttachShader(p, v);
    gl.AttachShader(p, f);
    gl.LinkProgram(p);
    gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        log[0] = 0;
        gl.GetProgramInfoLog(p, sizeof log, NULL, log);
        snprintf(why, (size_t)whylen, "link: %s", log);
        return 0;
    }
    return p;
}

static void samplers(GLuint p) {
    static const struct { const char *name; int unit; } k[] = {
        {"uVram", U_VRAM}, {"uTab", U_TAB}, {"uInv", U_INV}, {"uPal", U_PAL}, {"uStates", U_STATES}, {"uSrc", U_SRC}, {"uStage", U_STAGE},
        {"uClut", U_CLUT}, {"uSnap", U_SNAP}, {"uDsp0", U_DSP0}, {"uDsp1", U_DSP1}, {"uRepl", U_REPL}, {"uTCache", U_TCACHE}, {"uBits", U_BITS},
    };
    size_t i;
    gl.UseProgram(p);
    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        GLint l = gl.GetUniformLocation(p, k[i].name);
        if (l >= 0) {
            gl.Uniform1i(l, k[i].unit);
        }
    }
}

static GLuint texture(GLenum ifmt, int w, int h, GLenum fmt, GLenum type, const void *data) {
    GLuint t;
    gl.GenTextures(1, &t);
    gl.BindTexture(GL_TEXTURE_2D, t);
    gl.TexImage2D(GL_TEXTURE_2D, 0, (GLint)ifmt, w, h, 0, fmt, type, data);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return t;
}

static GLuint fbo_of(GLuint color, GLuint depth) {
    GLuint f;
    gl.GenFramebuffers(1, &f);
    gl.BindFramebuffer(GL_FRAMEBUFFER, f);
    if (color != 0) {
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        gl.DrawBuffer(GL_COLOR_ATTACHMENT0);
    } else {
        gl.DrawBuffer(GL_NONE);
        gl.ReadBuffer(GL_NONE);
    }
    if (depth != 0) {
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
    }
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "ttt: gl: incomplete framebuffer\n");
    }
    return f;
}

/* The framebuffer of colour target c and depth target z (-1: none). */
static GLuint fbo(int c, int z) {
    size_t i, free_ = sizeof sFbo / sizeof sFbo[0];
    for (i = 0; i < sizeof sFbo / sizeof sFbo[0]; i++) {
        if (sFbo[i].fbo != 0 && sFbo[i].c == c && sFbo[i].z == z) {
            return sFbo[i].fbo;
        }
        if (sFbo[i].fbo == 0 && free_ == sizeof sFbo / sizeof sFbo[0]) {
            free_ = i;
        }
    }
    if (free_ == sizeof sFbo / sizeof sFbo[0]) { /* full: start again */
        for (i = 0; i < sizeof sFbo / sizeof sFbo[0]; i++) {
            gl.DeleteFramebuffers(1, &sFbo[i].fbo);
            sFbo[i].fbo = 0;
        }
        free_ = 0;
    }
    sFbo[free_].c = c;
    sFbo[free_].z = z;
    sFbo[free_].fbo = fbo_of(c >= 0 ? sRt[c].tex : 0, z >= 0 ? sRt[z].tex : 0);
    return sFbo[free_].fbo;
}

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
    GLuint q[GK_RING];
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
            gl.EndQuery(GL_TIME_ELAPSED);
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
    gl.BeginQuery(GL_TIME_ELAPSED, sGkS->q[i]);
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
        const GlVtx *v = &sV[b->first + j];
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

static void rect_pass(GLint uRect, GLint uTarget, int x0, int y0, int x1, int y1, int tw, int th) {
    if (sGk) {
        gk_go();
    }
    gl.Uniform4i(uRect, x0, y0, x1, y1);
    gl.Uniform2i(uTarget, tw, th);
    gl.BindVertexArray(sEmptyVao);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* The GL state a batch left behind is not tracked: each pass sets what it needs. */
static void plain_state(void) {
    gl.Disable(GL_BLEND);
    gl.Disable(GL_DEPTH_TEST);
    gl.DepthMask(0);
    gl.ColorMask(1, 1, 1, 1);
}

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

/* Old hardware (TTT_GL_PBO, on by default): texture uploads go through a 32 MB pixel buffer ring, so the GPU copies
   them in order after the draws already queued. A plain upload into a texture those draws still read made the driver
   wait for them (the mirror's pages are uploaded at most flushes; Mesa copies aside, other drivers may stall the window
   thread). TTT_GL_PBO=0: uploads from the CPU's memory as before. */
#define PBO_RING (32 << 20)
static GLuint sPbo;
static GLintptr sPboAt;
static int sPboOn;
static uint32_t sTexUploads[2]; /* texture uploads: from the CPU's memory, through the ring */
static void ring_write(GLenum target, int fresh, GLintptr at, GLsizeiptr bytes, const void *data);

/* Rows y..y + h - 1 (w RGBA8UI texels each, packed) of the texture bound to the active unit. */
static void tex_rows(GLint y, GLsizei w, GLsizei h, const void *data) {
    GLsizeiptr bytes = (GLsizeiptr)w * h * 4;
    if (sGk) {
        gk_go();
    }
    if (!sPboOn || bytes > PBO_RING) {
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, y, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, data);
        sTexUploads[0]++;
        return;
    }
    sTexUploads[1]++;
    if (sPboAt + bytes > PBO_RING) {
        sPboAt = 0; /* wrapped: new storage (the driver keeps the old one until the GPU has copied from it) */
    }
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, sPbo);
    ring_write(GL_PIXEL_UNPACK_BUFFER, sPboAt == 0, sPboAt, bytes, data);
    gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, y, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, (const void *)(uintptr_t)sPboAt);
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    sPboAt += (bytes + 255) & ~(GLintptr)255;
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
            gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
            gl.BindTexture(GL_TEXTURE_2D, sVramTex);
            tex_rows(p * 2, 1024, (q - p) * 2, vram + p * 2048);
        } else {
            gl.ActiveTexture(GL_TEXTURE0 + U_STAGE);
            gl.BindTexture(GL_TEXTURE_2D, sStageTex);
            tex_rows(p * 2, 1024, (q - p) * 2, vram + p * 2048);
            if (!staged) {
                staged = 1;
                gl.BindFramebuffer(GL_FRAMEBUFFER, sVramFbo);
                gl.Viewport(0, 0, 1024, 1024);
                gl.UseProgram(sProgStage);
                plain_state();
            }
            gl.ColorMask(m & 1, (m >> 1) & 1, (m >> 2) & 1, (m >> 3) & 1);
            rect_pass(uStage.rect, uStage.target, 0, p * 2, 1024, q * 2, 1024, 1024);
        }
        sGlStat.pushes++;
        sMirrorGen++;
        memset(sCpuDirty + p, 0, (size_t)(q - p));
        p = q;
    }
    gl.ColorMask(1, 1, 1, 1);
    if (sBitsPushes != 0) { /* the bits uploads wrote into pages the GPU drew (sCpuBits) */
        gl.BindFramebuffer(GL_FRAMEBUFFER, sVramFbo);
        gl.Viewport(0, 0, 1024, 1024);
        gl.UseProgram(sProgBits);
        plain_state();
        gl.Enable(GL_COLOR_LOGIC_OP);
        for (p = 0; p < 512;) {
            int q;
            if (!sBitsPush[p]) {
                p++;
                continue;
            }
            for (q = p; q < 512 && sBitsPush[q]; q++) {
            }
            gl.ActiveTexture(GL_TEXTURE0 + U_STAGE);
            gl.BindTexture(GL_TEXTURE_2D, sStageTex);
            tex_rows(p * 2, 1024, (q - p) * 2, vram + p * 2048);
            gl.ActiveTexture(GL_TEXTURE0 + U_BITS);
            gl.BindTexture(GL_TEXTURE_2D, sBitsTex);
            tex_rows(p * 2, 1024, (q - p) * 2, sCpuBits + p * 2048);
            gl.LogicOp(GL_AND);
            gl.Uniform1i(uBits.pass, 0);
            rect_pass(uBits.rect, uBits.target, 0, p * 2, 1024, q * 2, 1024, 1024);
            gl.LogicOp(GL_OR);
            gl.Uniform1i(uBits.pass, 1);
            rect_pass(uBits.rect, uBits.target, 0, p * 2, 1024, q * 2, 1024, 1024);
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
        gl.Disable(GL_COLOR_LOGIC_OP);
        sBitsPushes = 0;
    }
    gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
    gl.BindTexture(GL_TEXTURE_2D, sVramTex);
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
                gl.BindFramebuffer(GL_READ_FRAMEBUFFER, sVramFbo);
                gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
            }
            if (sGk) {
                gk_go();
            }
            gl.ReadPixels(0, p * 2, 1024, 2, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, vram + p * 2048);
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
    gl.BindFramebuffer(GL_FRAMEBUFFER, sVramFbo);
    gl.Viewport(0, 0, 1024, 1024);
    gl.UseProgram(sProgResolve);
    plain_state();
    gl.ColorMask(1, 1, 1, r->bytes == 0xF);
    gl.ActiveTexture(GL_TEXTURE0 + U_SRC);
    gl.BindTexture(GL_TEXTURE_2D, r->tex);
    gl.Uniform4uiv(uResolve.buf, 1, (const GLuint[]){r->bp, r->bw, r->psm, (GLuint)r->depth});
    gl.Uniform2i(uResolve.sm, sScale, r->m);
    rect_pass(uResolve.rect, uResolve.target, 0, (int)p0 * 2, 1024, (int)(p0 + pages) * 2, 1024, 1024);
    GK_OUT();
    gl.ColorMask(1, 1, 1, 1);
    gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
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
    gl.BindFramebuffer(GL_FRAMEBUFFER, fbo(r->depth ? -1 : i, r->depth ? i : -1));
    gl.Viewport(0, 0, r->tw, r->th);
    gl.UseProgram(sProgLoad);
    plain_state();
    gl.Uniform2i(uLoad.sm, sScale, r->m);
    if (r->depth) {
        uint32_t bits = (uint32_t)Gs_PsmBits(r->psm);
        gl.Enable(GL_DEPTH_TEST);
        gl.DepthFunc(GL_ALWAYS);
        gl.DepthMask(1);
        gl.Uniform4uiv(uLoad.buf, 1, (const GLuint[]){r->bp, r->bw, r->psm, bits == 32 ? 32u : bits == 24 ? 24u : 16u});
    } else {
        gl.Uniform4uiv(uLoad.buf, 1, (const GLuint[]){r->bp, r->bw, r->psm, 0});
    }
    rect_pass(uLoad.rect, uLoad.target, 0, (int)y0 * sScale, r->tw, (int)y1 * sScale, r->tw, r->th);
    GK_OUT();
    plain_state();
    sGlStat.loads++;
    sLastZ.valid = 0;
}

static void rt_drop(int i) {
    size_t k;
    if (!sRt[i].used) {
        return;
    }
    sRtGen++;
    sLastZ.valid = 0;
    resolve(i);
    flush(FL_TARGET);
    for (k = 0; k < sizeof sFbo / sizeof sFbo[0]; k++) {
        if (sFbo[k].fbo != 0 && (sFbo[k].c == i || sFbo[k].z == i)) {
            gl.DeleteFramebuffers(1, &sFbo[k].fbo);
            sFbo[k].fbo = 0;
        }
    }
    gl.DeleteTextures(1, &sRt[i].tex);
    if (sRt[i].snap != 0) {
        gl.DeleteFramebuffers(1, &sRt[i].snapFbo);
        gl.DeleteTextures(1, &sRt[i].snap);
    }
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
        gl.ActiveTexture(GL_TEXTURE0 + U_SRC); /* the unit the passes rebind: the others keep their textures */
        r->tex = depth ? texture(GL_DEPTH_COMPONENT32F, r->tw, r->th, GL_DEPTH_COMPONENT, GL_FLOAT, NULL)
                       : texture(GL_RGBA16F, r->tw, r->th, GL_RGBA, GL_FLOAT, NULL);
        gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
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
    static const GLenum kDst[5] = {GL_SRC1_ALPHA, GL_ZERO, GL_ONE, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA};
    int e = b & 15;
    if (e == 0) {
        gl.Disable(GL_BLEND);
        return;
    }
    gl.Enable(GL_BLEND);
    if (e == 4) {
        gl.BlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        gl.BlendFuncSeparate(GL_ZERO, GL_ZERO, GL_ONE, GL_ZERO);
        return;
    }
    gl.BlendEquationSeparate(e == 1 ? GL_FUNC_ADD : e == 2 ? GL_FUNC_SUBTRACT : GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_ADD);
    gl.BlendFuncSeparate(GL_ONE, kDst[(b >> 4) & 7], GL_ONE, GL_ZERO);
}

/* The colour and depth masks, each set only when it changes. */
static void set_masks(int cmask, int dwrite, int *curC, int *curD) {
    if (cmask != *curC) {
        gl.ColorMask(cmask & 1, (cmask >> 1) & 1, (cmask >> 2) & 1, (cmask >> 3) & 1);
        *curC = cmask;
    }
    if ((dwrite != 0) != *curD) {
        gl.DepthMask(dwrite != 0);
        *curD = dwrite != 0;
    }
}

/* The CLUT rows made on the CPU since the last upload. */
static void pal_upload(void) {
    if (sPalNext > sPalUp) {
        GK_IN(GK_CLUTROWS);
        gl.ActiveTexture(GL_TEXTURE0 + U_PAL);
        tex_rows((GLint)sPalUp, 256, (GLsizei)(sPalNext - sPalUp), sPal[sPalUp]);
        gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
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

/* The uniforms of kClutLib for the current buffer. */
static void clut_uniforms(GLint row, GLint cpu, GLint unk) {
    GLuint words[256];
    uint32_t i;
    clut_sync();
    for (i = 0; i < 256; i++) {
        words[i] = (GLuint)sClut[i * 2] | (GLuint)sClut[i * 2 + 1] << 16;
    }
    gl.Uniform4uiv(cpu, 64, words);
    gl.Uniform4uiv(unk, 4, sClutUnk);
    gl.ActiveTexture(GL_TEXTURE0 + U_CLUT);
    gl.BindTexture(GL_TEXTURE_2D, sClutTex[sClutGpu & 1]);
    gl.Uniform1i(row, sClutUnkAny ? (GLint)((sClutGpu >> 1) % CLUT_ROWS) : -1);
    gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
}

/* Writes `bytes` bytes at `at` of the buffer bound to `target`; `fresh`: the ring wrapped (new storage). */
static void ring_write(GLenum target, int fresh, GLintptr at, GLsizeiptr bytes, const void *data) {
    void *p = gl.MapBufferRange(target, at, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT |
                                                   (fresh ? GL_MAP_INVALIDATE_BUFFER_BIT : GL_MAP_INVALIDATE_RANGE_BIT));
    if (p == NULL) { /* not expected: the plain upload */
        gl.BufferSubData(target, at, bytes, data);
        return;
    }
    memcpy(p, data, (size_t)bytes);
    gl.UnmapBuffer(target);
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
    uint32_t i, j = 0;
    if (sMerge < 0) {
        const char *e = getenv("TTT_GS_MERGE");
        sMerge = e == NULL || strcmp(e, "0") != 0;
    }
    if (!sMerge || sNb < 2) {
        return;
    }
    for (i = 1; i < sNb; i++) {
        Batch *a = &sB[j], *b = &sB[i];
        if (mergeable(&a->k) && mergeable(&b->k) && a->first + a->count == b->first) {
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
        sB[++j] = *b;
    }
    sNb = j + 1;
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
            const GlVtx *o = &sV[b->first + i];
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
            GlVtx *tmp = &sV[sNv];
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
static void ring_gather(int fresh, GLintptr at, GLsizeiptr bytes) {
    char *p = gl.MapBufferRange(GL_ARRAY_BUFFER, at, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT |
                                                            (fresh ? GL_MAP_INVALIDATE_BUFFER_BIT : GL_MAP_INVALIDATE_RANGE_BIT));
    uint32_t i;
    for (i = 0; i < sNseg; i++) {
        size_t n = (size_t)sSeg[i].n * sizeof *sV;
        if (p == NULL) { /* not expected: the plain upload, run by run */
            gl.BufferSubData(GL_ARRAY_BUFFER, at, (GLsizeiptr)n, &sV[sSeg[i].src]);
            at += (GLintptr)n;
            continue;
        }
        memcpy(p, &sV[sSeg[i].src], n);
        p += n;
    }
    if (p != NULL) {
        gl.UnmapBuffer(GL_ARRAY_BUFFER);
    }
}

/* Carries out the queued primitives: their vertices and state records go to the GPU in one upload, then one draw call
   per batch (two with an alpha test that writes on failure), setting only the GL state that changes between them. */
#define FL_TIMED(n, x) do { if (sPaceOn) { uint64_t a_ = stamp(); x; sFlushNs[n] += stamp() - a_; } else { x; } } while (0)
static void flush(int why) {
    uint64_t t0, t1;
    uint32_t i;
    int curFbo = -1, curRt = -1, curZ = -1, curDf = -1, curBlend = -1, curPass = -1, curCmask = -1, curDmask = -1, curSrc = -1, curProg = -1;
    GLuint curRepl = 0;
    const __typeof__(uDraw[0]) *u = &uDraw[0];
    uint32_t st0 = sStBase; /* the state records' place in their ring (TTT_GL_TIMER=2: gk_draw_kind) */
    int gkPrev = -1;

    if (sNv == 0) {
        return;
    }
    sFlushes++;
    sFlushBy[why]++;
    t0 = stamp();
    if (sGk) {
        gkPrev = gk_set(-1);
    }
    push();
    pal_upload();
    merge_batches();
    FL_TIMED(4, group_pieces());
    /* Both go after what earlier flushes wrote, unsynchronised (the GPU still reads those parts, never these); a ring
       that wraps gets new storage (the driver keeps the old one until the GPU is done with it). Giving the buffers new
       storage at every flush cost the driver fresh pages each time (T30 batch 4: 700 page faults per fight VBlank). */
    gl.BindBuffer(GL_TEXTURE_BUFFER, sStateBuf);
    ring_write(GL_TEXTURE_BUFFER, sStBase == 0, (GLintptr)sStBase * 48, (GLsizeiptr)sNs * 48, sS);
    sStBase += sNs;
    if (sStBase + MAX_STATES > sStRing) {
        sStBase = 0; /* prim() numbers the next records from there */
    }
    gl.BindBuffer(GL_ARRAY_BUFFER, sVbo);
    if (sVbBase + sNv > VB_RING) {
        sVbBase = 0;
    }
    if (sNseg > 0) {
        ring_gather(sVbBase == 0, (GLintptr)sVbBase * (GLintptr)sizeof(GlVtx), (GLsizeiptr)sNv * (GLsizeiptr)sizeof(GlVtx));
        sNseg = 0;
    } else {
        ring_write(GL_ARRAY_BUFFER, sVbBase == 0, (GLintptr)sVbBase * (GLintptr)sizeof(GlVtx), (GLsizeiptr)sNv * (GLsizeiptr)sizeof(GlVtx), sV);
    }
    t1 = stamp();
    gl.BindVertexArray(sVao);
    for (i = 0; i < sNb; i++) {
        const Key *k = &sB[i].k;
        GLenum mode = k->kind == 0 ? GL_TRIANGLES : k->kind == 1 ? GL_LINES : GL_POINTS;
        int fb = (int)fbo(k->rt, k->zrt), zbits = 0;
        if (sGk) { /* the batch's GL state changes and draws are its class's span */
            gk_set(gk_draw_kind(&sB[i], st0));
            gk_go();
        }
        if (fb != curFbo) {
            gl.BindFramebuffer(GL_FRAMEBUFFER, (GLuint)fb);
            curFbo = fb;
        }
        if (k->src != curSrc && k->src >= 0) {
            gl.ActiveTexture(GL_TEXTURE0 + U_SNAP);
            gl.BindTexture(GL_TEXTURE_2D, sRt[k->src].snap);
            gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
            curSrc = k->src;
        }
        if (k->repl != curRepl && k->repl != 0) {
            gl.ActiveTexture(GL_TEXTURE0 + U_REPL);
            gl.BindTexture(GL_TEXTURE_2D, k->repl);
            gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
            curRepl = k->repl;
        }
        if (sTcCheck) { /* TTT_GS_TEXCHECK: the pixels whose texels differ from GS memory's (counted, nothing drawn), by
                           the full program whatever the batch's */
            const Rt *r = &sRt[k->rt];
            GLuint n = 0;
            gl.UseProgram(sProgDraw[0]);
            gl.Uniform1i(uDraw[0].scale, sScale);
            gl.Viewport(0, 0, r->tw, r->th);
            gl.Uniform2i(uDraw[0].size, r->w + 2 * r->m, (GLint)r->rows);
            gl.Uniform1i(uDraw[0].marg, r->m);
            gl.Uniform1i(uDraw[0].zbits, 0);
            gl.ColorMask(0, 0, 0, 0);
            gl.DepthMask(0);
            gl.Disable(GL_DEPTH_TEST);
            gl.Uniform1i(uDraw[0].pass, 3);
            gl.BeginQuery(GL_SAMPLES_PASSED, sTcQuery);
            gl.DrawArrays(mode, (GLint)(sVbBase + sB[i].first), (GLsizei)sB[i].count);
            gl.EndQuery(GL_SAMPLES_PASSED);
            gl.GetQueryObjectuiv(sTcQuery, GL_QUERY_RESULT, &n);
            sTcStat.checked++;
            sTcStat.differing += n;
            curCmask = curDmask = curZ = curPass = curProg = -1;
        }
        if (k->prog != curProg) { /* uniforms are the program's: all of them again */
            curProg = k->prog;
            u = &uDraw[curProg];
            gl.UseProgram(sProgDraw[curProg]);
            gl.Uniform1i(u->scale, sScale);
            sSwitch[0]++;
            curRt = curZ = curPass = -1;
        }
        if (k->rt != curRt) {
            const Rt *r = &sRt[k->rt];
            curRt = k->rt;
            gl.Viewport(0, 0, r->tw, r->th);
            gl.Uniform2i(u->size, r->w + 2 * r->m, (GLint)r->rows);
            gl.Uniform1i(u->marg, r->m);
        }
        if (k->zrt >= 0) {
            uint32_t bits = (uint32_t)Gs_PsmBits(sRt[k->zrt].psm);
            zbits = bits == 32 ? 32 : bits == 24 ? 24 : 16;
        }
        if (zbits != curZ) {
            gl.Uniform1i(u->zbits, zbits);
            gl.Uniform1ui(u->zmax, zbits == 32 ? 0xFFFFFFFFu : zbits == 24 ? 0xFFFFFFu : 0xFFFFu);
            if (zbits != 0 && curZ <= 0) {
                gl.Enable(GL_DEPTH_TEST);
            } else if (zbits == 0) {
                gl.Disable(GL_DEPTH_TEST);
            }
            curZ = zbits;
            curDf = -1;
        }
        if (zbits != 0 && k->dfunc != curDf) {
            gl.DepthFunc((GLenum)k->dfunc);
            curDf = k->dfunc;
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
            gl.Uniform1i(u->pass, 2);
            FL_TIMED(2, gl.DrawArrays(mode, (GLint)(sVbBase + sB[i].first), (GLsizei)sB[i].count));
            FL_TIMED(3, set_masks(k->cmask, k->dwrite, &curCmask, &curDmask));
            gl.Uniform1i(u->pass, 1);
            curPass = 1;
            FL_TIMED(2, gl.DrawArrays(mode, (GLint)(sVbBase + sB[i].first), (GLsizei)sB[i].count));
            sGlStat.draws += 2;
            continue;
        }
        FL_TIMED(3, set_masks(k->cmask, k->dwrite, &curCmask, &curDmask));
        if ((k->pass != 0) != curPass) {
            curPass = k->pass != 0;
            gl.Uniform1i(u->pass, curPass);
        }
        FL_TIMED(2, gl.DrawArrays(mode, (GLint)(sVbBase + sB[i].first), (GLsizei)sB[i].count));
        sGlStat.draws++;
        if (k->pass == 2) { /* the failing pixels: usually only the depth mask changes (FB_ONLY) */
            FL_TIMED(3, set_masks(k->fmask, k->fdwrite, &curCmask, &curDmask));
            gl.Uniform1i(u->pass, 2);
            curPass = 2;
            FL_TIMED(2, gl.DrawArrays(mode, (GLint)(sVbBase + sB[i].first), (GLsizei)sB[i].count));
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
        int k, gpu = 0;
        clut_halves(cpsm, csa, n, need);
        for (k = 0; k < 16; k++) {
            gpu |= (need[k] & sClutUnk[k]) != 0;
        }
        if (gpu) {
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
            gl.BindFramebuffer(GL_FRAMEBUFFER, sPalFbo);
            gl.Viewport(0, 0, 256, PAL_ROWS);
            gl.UseProgram(sProgClutExpand);
            plain_state();
            clut_uniforms(uClutExpand.row, uClutExpand.cpu, uClutExpand.unk);
            gl.Uniform4uiv(uClutExpand.arg, 1, (const GLuint[]){cpsm, csa, n, (GLuint)(d->texa & 0xFF) | (GLuint)((d->texa >> 32) & 0xFF) << 8 |
                                                                  (GLuint)((d->texa >> 15) & 1) << 16});
            rect_pass(uClutExpand.rect, uClutExpand.target, 0, (int)sPalNext, 256, (int)sPalNext + 1, 256, PAL_ROWS);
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
    static const int kZ[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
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
    k->dfunc = zrt >= 0 ? (d->ztest ? kZ[d->ztst & 3] : GL_ALWAYS) : 0;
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
        if (sLastZ.valid && sLastZ.zrt == k->zrt && k->pass != 2 && (k->dfunc == GL_GEQUAL || k->dfunc == GL_GREATER)) {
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
    if (k->pass == 0 && (k->dfunc == GL_ALWAYS || k->dfunc == GL_GEQUAL || k->dfunc == GL_GREATER)) {
        int j;
        if (k->dfunc == GL_ALWAYS || sLastZ.zrt != k->zrt) {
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
    int i, hit = 0;

    if ((c->type == CMD_SPRITE || c->type == CMD_TRIANGLE) && d->fst) {
        const Vtx *v = c->u.prim.v;
        int n = c->type == CMD_SPRITE ? 2 : 3, k, iu0 = 0, iu1 = 0, iv0 = 0, iv1 = 0, linear = d->filter != 0;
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
        gl.ActiveTexture(GL_TEXTURE0 + U_SRC);
        r->snap = texture(GL_RGBA16F, r->tw, r->th, GL_RGBA, GL_FLOAT, NULL);
        gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
        r->snapFbo = fbo_of(r->snap, 0);
    } else {
        x0 = (r->sx0 + r->m) * sScale;
        x1 = (r->sx1 + 1 + r->m) * sScale;
        x0 = x0 < 0 ? 0 : x0;
        x1 = x1 > r->tw ? r->tw : x1;
        y0 = r->sy0 * sScale;
        y1 = (r->sy1 + 1) * sScale < r->th ? (r->sy1 + 1) * sScale : r->th;
    }
    {
        GLuint src = fbo(i, -1);
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, src);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, r->snapFbo);
        if (x1 > x0) {
            GK_IN(GK_SNAP);
            if (sGk) {
                gk_go();
            }
            gl.BlitFramebuffer(x0, y0, x1, y1, x0, y0, x1, y1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            GK_OUT();
        }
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
            gl.BindFramebuffer(GL_READ_FRAMEBUFFER, fbo(i, -1));
            gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
            gl.ReadPixels(0, 0, r->tw, r->th, GL_RGBA, GL_HALF_FLOAT, a);
            gl.BindFramebuffer(GL_READ_FRAMEBUFFER, r->snapFbo);
            gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
            gl.ReadPixels(0, 0, r->tw, r->th, GL_RGBA, GL_HALF_FLOAT, b);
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
static GLuint tp_texture(int i) {
    uint8_t *px;
    int w, h, r;
    if (i >= sTpTexN) {
        int n = Tp_Count();
        GLuint *t = realloc(sTpTex, (size_t)n * sizeof *t);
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
    gl.ActiveTexture(GL_TEXTURE0 + U_REPL);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    sTpTex[i] = texture(GL_RGBA8, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl.GenerateMipmap(GL_TEXTURE_2D);
    gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
    Tp_Free(px);
    sTpGone[i] = 1;
    sTpStat.uploads++;
    return sTpTex[i];
}

/* The texture pack's part in a textured primitive from GS memory: the texture named (dumped when new) and its
   replacement's GL texture, 0 none. Only reads GS memory's CPU copy; textures in pages the GPU drew are not named. */
static GLuint tp_lookup(const Draw *d, int palRow, uint32_t *s10, uint32_t *s11) {
    static struct { uint64_t k0, k1, k2, clock; GLuint tex; int slot; } last;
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
    memset(sTcSlot, 0, sizeof sTcSlot);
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
                if (t->flushes == sFlushes && sNv != 0) {
                    flush(FL_TCREDECODE);
                }
                push();
                pal_upload();
                GK_IN(GK_DECODE);
                gl.BindFramebuffer(GL_FRAMEBUFFER, sTcFbo);
                gl.Viewport(0, 0, sTcW, sTcH);
                gl.UseProgram(sProgTexDecode);
                plain_state();
                gl.Uniform4uiv(uTexDecode.arg, 1, (const GLuint[]){(GLuint)k0, (GLuint)palRow,
                                                                   (GLuint)((d->ta0 & 255) | (d->ta1 & 255) << 8 | (d->aem & 1) << 16), x0 | y0 << 16});
                gl.Uniform2i(uTexDecode.org, t->ax, t->ay);
                rect_pass(uTexDecode.rect, uTexDecode.target, t->ax, t->ay, t->ax + t->w, t->ay + t->h, sTcW, sTcH);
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
int Gl_AspectMargin(const char *aspect) {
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
int32_t Gl_AspectSqueezeQ16(const char *aspect) {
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

static inline void vtx_set(GlVtx *o, int32_t x, int32_t y, uint32_t z, uint32_t rgba, uint32_t s, uint32_t t, uint32_t q, uint32_t fog,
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
    int src = -1, wide = 0, present = 0;
    GLuint repl = 0;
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
            sSelfSnaps++;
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
        if (src >= 0) {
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
       3D has the camera's shape already: VU1's (PATH1), and whatever the processor draws perspective-textured (STQ):
       its own 3D (the arcade select's fighters) and the sprites it places in the world with the camera (smoke, lamps'
       glows, sparks; the HUD and the menus are UV-textured). */
    if (c->path == 1) {
        sVu1Pic = sFrame;
    }
    if (sSqueeze != 65536 && c->path != 1 && src < 0 && !(d->tex && !d->fst) &&
        sRt[rt].w == 640 && d->scx0 == 0 && d->scx1 >= 639) {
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
    if (sNv + (uint32_t)need > MAX_VERTS || sNs >= MAX_STATES || sNb >= MAX_BATCHES) {
        flush(FL_FULL);
    }
    if (tc != 0) {
        sTcDrawn->flushes = sFlushes; /* after the last flush: the primitive waits in this window */
    }
    same_depth(d, c, &k);
    /* The state record, made again only when one of its inputs changed (with a replacement always); the newest one
       already is it when the last primitive with these inputs left it newest (stAt: sStPushes then), else compared. */
    if ((s->has & SAME_ST) && s->stRow == palRow && s->stOut == (outcome != 0) && s->stWide == wide &&
        s->stSrc == src && s->stTc == tc && repl == 0) {
        newState = sNs == 0 || s->stAt != sStPushes ? state_new(s->st) : 0;
    } else {
        uint32_t *st = s->st;
        state_of(d, palRow, st);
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
        s->stRow = palRow;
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
        b->count += (uint32_t)need;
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
    }
    { /* the vertices, written through locals (stores into sV may alias the statics: put() read them again for each) */
        GlVtx *o = &sV[sNv];
        uint32_t state = sStBase + sNs - 1;
        int fst = d->fst;
        switch (c->type) {
        case CMD_TRIANGLE: {
            int i;
            for (i = 0; i < 3; i++) {
                vtx_set(&o[i], v[i].x, v[i].y, v[i].z, v[i].rgba, fst ? (uint32_t)v[i].u : v[i].s, fst ? (uint32_t)v[i].v : v[i].t,
                        fst ? 0 : v[i].q, v[i].f, state);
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
        uint32_t gpu = 0, halves[16], fresh = pages[slot].gstamp == sGenClock, np = pages[slot].np, i;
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
            gpu = (uint32_t)pages[slot].gpu;
        } else {
            for (i = 0; i < np && !gpu; i++) {
                gpu = sGpuNewer[pages[slot].pg[i]] != 0;
            }
            for (w = 0; w < 16 && !gpu && np == 0; w++) {
                uint32_t bits = set[w];
                while (bits != 0 && !gpu) {
                    gpu = sGpuNewer[w * 32 + (uint32_t)__builtin_ctz(bits)] != 0;
                    bits &= bits - 1;
                }
            }
            if (gpu && clut_known(t0, tc, set)) {
                gpu = 0; /* every bit it reads was uploaded since the GPU drew there (issue 11): the CPU copy has them */
            }
            pages[slot].gpu = (int)gpu;
        }
        pages[slot].gstamp = sGenClock;
        if (gpu) { /* pages the GPU drew: the load runs on the GPU, from the mirror, instead of reading them back */
            uint64_t key = t0 & 0xFFFFFFE003F00000ull, ktc = csm ? tc : 0;
            uint32_t r;
            clut_halves(cpsm, (uint32_t)(t0 >> 56) & 31, n, halves);
            push();
            if (sLastGpuLoad.after == sClutHash && sLastGpuLoad.key == key && sLastGpuLoad.ktc == ktc && sLastGpuLoad.mirrorGen == sMirrorGen) {
                return;
            }
            r = ++sClutSerial;
            GK_IN(GK_CLUTGPU);
            gl.BindFramebuffer(GL_FRAMEBUFFER, sClutFbo[r & 1]);
            gl.Viewport(0, 0, 512, CLUT_ROWS);
            gl.UseProgram(sProgClutLoad);
            plain_state();
            clut_uniforms(uClutLoad.row, uClutLoad.cpu, uClutLoad.unk);
            gl.Uniform4uiv(uClutLoad.arg, 1, (const GLuint[]){cbp, cpsm, n | (uint32_t)((t0 >> 56) & 31) << 16 | csm << 31,
                                                               (GLuint)(tc & 0x3FFFFF)});
            rect_pass(uClutLoad.rect, uClutLoad.target, 0, (int)((r >> 1) % CLUT_ROWS), 512, (int)((r >> 1) % CLUT_ROWS) + 1, 512, CLUT_ROWS);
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
void Gl_WindowFit(int ww, int wh, int w, int h, int stretch, int r[4]) {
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
    int ww = 0, wh = 0, dw, dh, x0, y0, r[4];
    Port_WindowGlSize(&ww, &wh);
    if (ww <= 0 || wh <= 0) {
        return;
    }
    Gl_WindowFit(ww, wh, (int)((int64_t)w * (640 + 2 * sPicMarg) / 640), h, sStretch, r); /* (the aspect's shape) */
    x0 = r[0];
    y0 = r[1];
    dw = r[2];
    dh = r[3];
    {
        GK_IN(GK_WINDOW); /* (the swap after it: not GPU work of ours) */
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        gl.DrawBuffer(GL_BACK);
        gl.Viewport(0, 0, ww, wh);
        if (sGk) {
            gk_go();
        }
        {
            static const uint32_t zero[4] = {0, 0, 0, 0};
            gl.ClearBufferfv(GL_COLOR, 0, zero);
        }
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, sDispFbo);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.BlitFramebuffer(0, 0, w, h, x0, y0 + dh, x0 + dw, y0, GL_COLOR_BUFFER_BIT, sSmooth ? GL_LINEAR : GL_NEAREST); /* line 0 at the top */
        GK_OUT();
    }
    {
        uint64_t t0 = now_ns(), t1;
        Port_WindowGlSwap();
        if (sLowLat) {
            gl.Finish();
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
int Gl_Redisplay(void) {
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
    GLuint ca[8];
    GLint cb[8], ut[8] = {0, 0, 0, 1, 0, 0, 0, 1};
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
        Gs_PagesOf(set, ci[k].fbp, ci[k].fbw, ci[k].psm, ci[k].dbx, ci[k].dbx + ci[k].width - 1, ci[k].dby, ci[k].dby + ci[k].lines / (uint32_t)z);
        sCause = 3;
        resolve_over(set, 0xF);
    }
    push();
    GK_IN(GK_PICTURE);
    for (k = 0; k < 2; k++) {
        int t = snapping() ? disp_rt(&ci[k]) : -1;
        ca[k * 4 + 0] = ci[k].fbp;
        ca[k * 4 + 1] = ci[k].fbw;
        ca[k * 4 + 2] = ci[k].psm;
        ca[k * 4 + 3] = ci[k].dbx | ci[k].dby << 16;
        cb[k * 4 + 0] = (GLint)ci[k].x0;
        cb[k * 4 + 1] = (GLint)ci[k].y0;
        cb[k * 4 + 2] = (GLint)ci[k].width;
        cb[k * 4 + 3] = (GLint)ci[k].lines;
        ut[k * 4 + 3] = z;
        if (t >= 0) {
            const Rt *r = &sRt[t], *f = r->copyOf > 0 ? &sRt[r->copyOf - 1] : NULL;
            GLuint tex = r->tex;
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
            gl.ActiveTexture(GL_TEXTURE0 + U_DSP0 + (GLenum)k);
            gl.BindTexture(GL_TEXTURE_2D, tex);
        }
        if (ut[k * 4 + 3] == z) { /* an odd field's buffer: one raster line lower (gs_core.c, Gs_FieldSprite) */
            cb[k * 4 + 1] += (GLint)Gs_FieldShift(regs, &ci[k]);
        }
    }
    gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
    W = (w + 2 * sMarg) * sScale;
    H = h * sScale;
    if (W > sDispW || H > sDispH) { /* the picture grew (scale, aspect): a texture for it */
        gl.DeleteFramebuffers(1, &sDispFbo);
        gl.DeleteTextures(1, &sDispTex);
        sDispW = W > sDispW ? W : sDispW;
        sDispH = H > sDispH ? H : sDispH;
        gl.ActiveTexture(GL_TEXTURE0 + U_SRC);
        sDispTex = texture(GL_RGBA8, sDispW, sDispH, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
        sDispFbo = fbo_of(sDispTex, 0);
    }
    gl.BindFramebuffer(GL_FRAMEBUFFER, sDispFbo);
    gl.Viewport(0, 0, sDispW, sDispH);
    gl.UseProgram(sProgDisplay);
    plain_state();
    gl.Uniform4uiv(uDisp.ca, 2, ca);
    gl.Uniform4iv(uDisp.cb, 2, cb);
    gl.Uniform4iv(uDisp.tex, 2, ut);
    gl.Uniform2i(uDisp.out, sScale, sMarg);
    gl.Uniform4uiv(uDisp.mode, 1, (const GLuint[]){(GLuint)pmode, (GLuint)regs->bgcolor & 0xFFFFFF, (GLuint)z, 0});
    gl.Uniform4iv(uDisp.main, 1, (const GLint[]){(GLint)main->x0, (GLint)main->y0, w, 0});
    rect_pass(uDisp.rect, uDisp.target, 0, 0, W, H, sDispW, sDispH);
    if (sSqueeze != 65536 && sPillarPic > sVu1Pic) {
        /* a 2D screen put in the middle (prim), up to the next VU1 3D (a screen the game draws once and shows on, the
           loading screens): the sides black, as the 4:3 screen's surroundings */
        static const uint32_t black[4] = {0, 0, 0, 0x3F800000u}; /* (float bits: 0, 0, 0, 1) */
        int half = (int)((int64_t)320 * sSqueeze / 65536) * sScale, c0 = 320 * sScale - half, c1 = 320 * sScale + half;
        gl.Enable(GL_SCISSOR_TEST);
        gl.Scissor(0, 0, c0, H);
        gl.ClearBufferfv(GL_COLOR, 0, black);
        gl.Scissor(c1, 0, W - c1, H);
        gl.ClearBufferfv(GL_COLOR, 0, black);
        gl.Disable(GL_SCISSOR_TEST);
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
    sPicMarg = Gl_AspectMargin(a);
    sSqueeze = Gl_AspectSqueezeQ16(a);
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
    GLuint q[4];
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
        gl.EndQuery(GL_TIME_ELAPSED); /* (the kind goes on in a new span at its next GL command) */
    }
    sGkS->open = 0;
    while (sGkS->tail != sGkS->head) {
        uint32_t i = sGkS->tail % GK_RING;
        GLuint avail = 0;
        uint64_t ns = 0;
        gl.GetQueryObjectuiv(sGkS->q[i], GL_QUERY_RESULT_AVAILABLE, &avail);
        if (!avail) {
            break;
        }
        gl.GetQueryObjectui64v(sGkS->q[i], GL_QUERY_RESULT, &ns);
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
    if (gl.QueryCounter == NULL) {
        return;
    }
    for (n = 0; n < 4; n++) {
        GLuint avail = 0;
        uint64_t ts = 0;
        i = (sGpu.next + n) & 3;
        if (!sGpu.busy[i]) {
            continue;
        }
        gl.GetQueryObjectuiv(sGpu.q[i], GL_QUERY_RESULT_AVAILABLE, &avail);
        if (!avail) {
            break;
        }
        gl.GetQueryObjectui64v(sGpu.q[i], GL_QUERY_RESULT, &ts);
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
    gl.QueryCounter(sGpu.q[i], GL_TIMESTAMP);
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
        gl.EndQuery(GL_TIME_ELAPSED);
        sGpu.running = 0;
    }
    for (i = 0; i < 4; i++) {
        GLuint avail = 0;
        uint64_t ns = 0;
        if (!sGpu.busy[i]) {
            continue;
        }
        gl.GetQueryObjectuiv(sGpu.q[i], GL_QUERY_RESULT_AVAILABLE, &avail);
        if (avail) {
            gl.GetQueryObjectui64v(sGpu.q[i], GL_QUERY_RESULT, &ns);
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
    gl.BeginQuery(GL_TIME_ELAPSED, sGpu.q[i]);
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
            gl.BindFramebuffer(GL_READ_FRAMEBUFFER, sDispFbo);
            gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
            gl.ReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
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
            gl.BindFramebuffer(GL_READ_FRAMEBUFFER, sClutFbo[sClutGpu & 1]);
            gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
            gl.ReadPixels(0, (GLint)((sClutGpu >> 1) % CLUT_ROWS), 512, 1, GL_RED_INTEGER, GL_UNSIGNED_SHORT, row);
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

/* The commands other than primitives, apart from Gl_Exec: inlined, their locals (over 4 KB) made Gl_Exec's frame large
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

void Gl_Exec(const Cmd *c) {
    if (c->type <= CMD_SPRITE) {
        prim(c);
        return;
    }
    exec_other(c);
}

int Gl_Init(void *(*getproc)(const char *name), char *why, int whylen) {
    size_t i;
    const unsigned char *ver, *ren;
    uint16_t *tab = NULL, *inv = NULL;
    int k;

    for (i = 0; i < sizeof kGlFuncs / sizeof kGlFuncs[0]; i++) {
        void *f = getproc(kGlFuncs[i].name);
        if (f == NULL) {
            snprintf(why, (size_t)whylen, "no %s", kGlFuncs[i].name);
            return 0;
        }
        memcpy((char *)&gl + kGlFuncs[i].offset, &f, sizeof f);
    }
    ver = gl.GetString(GL_VERSION);
    ren = gl.GetString(GL_RENDERER);
    { /* the variants (Key.prog; 3 and 7 are none) */
        static const char *const kind[3] = {"", "#define CACHED\n", "#define SNAP\n"};
        static char fs[8][sizeof kDrawFs + 40];
        GLuint ok = 1;
        for (k = 0; k < 8 && ok; k++) {
            if ((k & 3) != 3) {
                snprintf(fs[k], sizeof fs[k], "%s%s%s", kind[k & 3], k & PROG_SINGLE ? "#define SINGLE\n" : "", kDrawFs);
                ok = sProgDraw[k] = program(kDrawVs, fs[k], kLib, why, whylen);
            }
        }
    }
    sProgResolve = sProgDraw[6] ? program(kRectVs, kResolveFs, NULL, why, whylen) : 0;
    sProgLoad = sProgResolve ? program(kRectVs, kLoadFs, kLib, why, whylen) : 0;
    sProgStage = sProgLoad ? program(kRectVs, kStageFs, NULL, why, whylen) : 0;
    sProgDisplay = sProgStage ? program(kRectVs, kDisplayFs, kLib, why, whylen) : 0;
    sProgTexDecode = sProgDisplay ? program(kRectVs, kTexDecodeFs, kLib, why, whylen) : 0;
    sProgBits = sProgTexDecode ? program(kRectVs, kBitsFs, NULL, why, whylen) : 0;
    {
        static char loadFs[sizeof kClutLib + sizeof kClutLoadFs], expandFs[sizeof kClutLib + sizeof kClutExpandFs];
        snprintf(loadFs, sizeof loadFs, "%s%s", kClutLib, kClutLoadFs);
        snprintf(expandFs, sizeof expandFs, "%s%s", kClutLib, kClutExpandFs);
        sProgClutLoad = sProgBits ? program(kRectVs, loadFs, kLib, why, whylen) : 0;
        sProgClutExpand = sProgClutLoad ? program(kRectVs, expandFs, kLib, why, whylen) : 0;
    }
    if (sProgClutExpand == 0) {
        return 0;
    }
    samplers(sProgClutLoad);
    samplers(sProgClutExpand);
    {
        static const char *const names[6] = {"uRect", "uTarget", "uRow", "uCpu", "uUnk", NULL};
        GLint *l = &uClutLoad.rect, *x = &uClutExpand.rect;
        int k;
        for (k = 0; k < 5; k++) {
            l[k] = gl.GetUniformLocation(sProgClutLoad, names[k]);
            x[k] = gl.GetUniformLocation(sProgClutExpand, names[k]);
        }
        uClutLoad.arg = gl.GetUniformLocation(sProgClutLoad, "uLd");
        uClutExpand.arg = gl.GetUniformLocation(sProgClutExpand, "uEx");
    }
    for (k = 0; k < 8; k++) {
        if ((k & 3) == 3) {
            continue;
        }
        samplers(sProgDraw[k]);
        uDraw[k].size = gl.GetUniformLocation(sProgDraw[k], "uSize");
        uDraw[k].zbits = gl.GetUniformLocation(sProgDraw[k], "uZBits");
        uDraw[k].zmax = gl.GetUniformLocation(sProgDraw[k], "uZMax");
        uDraw[k].pass = gl.GetUniformLocation(sProgDraw[k], "uPass");
        uDraw[k].scale = gl.GetUniformLocation(sProgDraw[k], "uScale");
        uDraw[k].marg = gl.GetUniformLocation(sProgDraw[k], "uMarg");
    }
    samplers(sProgResolve);
    samplers(sProgLoad);
    samplers(sProgStage);
    samplers(sProgDisplay);
    samplers(sProgTexDecode);
    samplers(sProgBits);
    uBits.rect = gl.GetUniformLocation(sProgBits, "uRect");
    uBits.target = gl.GetUniformLocation(sProgBits, "uTarget");
    uBits.pass = gl.GetUniformLocation(sProgBits, "uPass");
    uTexDecode.rect = gl.GetUniformLocation(sProgTexDecode, "uRect");
    uTexDecode.target = gl.GetUniformLocation(sProgTexDecode, "uTarget");
    uTexDecode.arg = gl.GetUniformLocation(sProgTexDecode, "uTd");
    uTexDecode.org = gl.GetUniformLocation(sProgTexDecode, "uTo");
    uResolve.sm = gl.GetUniformLocation(sProgResolve, "uSM");
    uLoad.sm = gl.GetUniformLocation(sProgLoad, "uSM");
    uDisp.tex = gl.GetUniformLocation(sProgDisplay, "uTex");
    uDisp.out = gl.GetUniformLocation(sProgDisplay, "uOut");
    uResolve.rect = gl.GetUniformLocation(sProgResolve, "uRect");
    uResolve.target = gl.GetUniformLocation(sProgResolve, "uTarget");
    uResolve.buf = gl.GetUniformLocation(sProgResolve, "uBuf");
    uLoad.rect = gl.GetUniformLocation(sProgLoad, "uRect");
    uLoad.target = gl.GetUniformLocation(sProgLoad, "uTarget");
    uLoad.buf = gl.GetUniformLocation(sProgLoad, "uBuf");
    uStage.rect = gl.GetUniformLocation(sProgStage, "uRect");
    uStage.target = gl.GetUniformLocation(sProgStage, "uTarget");
    uDisp.rect = gl.GetUniformLocation(sProgDisplay, "uRect");
    uDisp.target = gl.GetUniformLocation(sProgDisplay, "uTarget");
    uDisp.ca = gl.GetUniformLocation(sProgDisplay, "uCa");
    uDisp.cb = gl.GetUniformLocation(sProgDisplay, "uCb");
    uDisp.mode = gl.GetUniformLocation(sProgDisplay, "uMode");
    uDisp.main = gl.GetUniformLocation(sProgDisplay, "uMain");

    /* the page tables, forward (128 wide: 32 / 16 / 16S / 8 / 4 bits at rows 0 / 32 / 96 / 160 / 224) and inverse
       (64 wide: the pixel x | y << 8 of each word of a 32-bit page at rows 0..31, of each half word of a 16 / 16S
       page at rows 32..95 / 96..159) */
    tab = calloc(128 * 352, 2);
    inv = calloc(64 * 160, 2);
    sPal = calloc(PAL_ROWS, sizeof *sPal);
    sV = malloc((size_t)MAX_VERTS * sizeof *sV);
    sS = malloc((size_t)MAX_STATES * sizeof *sS);
    sB = malloc((size_t)MAX_BATCHES * sizeof *sB);
    if (tab == NULL || inv == NULL || sPal == NULL || sV == NULL || sS == NULL || sB == NULL) {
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
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.ActiveTexture(GL_TEXTURE0 + U_TAB);
    sTabTex = texture(GL_R16UI, 128, 352, GL_RED_INTEGER, GL_UNSIGNED_SHORT, tab);
    gl.ActiveTexture(GL_TEXTURE0 + U_INV);
    sInvTex = texture(GL_R16UI, 64, 160, GL_RED_INTEGER, GL_UNSIGNED_SHORT, inv);
    free(tab);
    free(inv);
    tab = inv = NULL;
    gl.ActiveTexture(GL_TEXTURE0 + U_PAL);
    sPalTex = texture(GL_RGBA8UI, 256, PAL_ROWS, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
    sPalFbo = fbo_of(sPalTex, 0);
    gl.ActiveTexture(GL_TEXTURE0 + U_CLUT);
    for (k = 0; k < 2; k++) {
        sClutTex[k] = texture(GL_R16UI, 512, CLUT_ROWS, GL_RED_INTEGER, GL_UNSIGNED_SHORT, NULL);
        sClutFbo[k] = fbo_of(sClutTex[k], 0);
    }
    gl.ActiveTexture(GL_TEXTURE0 + U_STAGE);
    sStageTex = texture(GL_RGBA8UI, 1024, 1024, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
    gl.ActiveTexture(GL_TEXTURE0 + U_BITS);
    sBitsTex = texture(GL_RGBA8UI, 1024, 1024, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
    gl.ActiveTexture(GL_TEXTURE0 + U_STATES);
    {
        GLint maxTexels = 0;
        gl.GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &maxTexels);
        sStRing = ST_RING;
        while (sStRing > MAX_STATES && (int64_t)sStRing * 3 > (int64_t)maxTexels) {
            sStRing >>= 1;
        }
    }
    gl.GenBuffers(1, &sStateBuf);
    gl.BindBuffer(GL_TEXTURE_BUFFER, sStateBuf);
    gl.BufferData(GL_TEXTURE_BUFFER, (GLsizeiptr)sStRing * 48, NULL, GL_STREAM_DRAW);
    gl.GenTextures(1, &sStateTex);
    gl.BindTexture(GL_TEXTURE_BUFFER, sStateTex);
    gl.TexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, sStateBuf);
    gl.ActiveTexture(GL_TEXTURE0 + U_SRC);
    sDispTex = texture(GL_RGBA8, 1024, 1024, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    sDispFbo = fbo_of(sDispTex, 0);
    sDispW = sDispH = 1024;
    gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
    sVramTex = texture(GL_RGBA8UI, 1024, 1024, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, Gs_Vram());
    sVramFbo = fbo_of(sVramTex, 0);
    { /* the texture cache: TTT_GS_TEXCACHE=0 turns it off, TTT_GS_TEXCHECK=1 counts the pixels it changes */
        const char *e = getenv("TTT_GS_TEXCACHE");
        GLint max = 0;
        gl.GetIntegerv(GL_MAX_TEXTURE_SIZE, &max);
        sTcW = sTcH = max >= 4096 ? 4096 : 2048;
        sTcOn = (e == NULL || strcmp(e, "0") != 0) && max >= 2048;
        e = getenv("TTT_GS_TEXCHECK");
        sTcCheck = sTcOn && e != NULL && atoi(e) > 0;
        e = getenv("TTT_GS_PALCHECK");
        sPalCheck = e != NULL && atoi(e) > 0;
        e = getenv("TTT_GS_TEXTARGET"); /* textures in targets' pages: 0 GS memory, 1 cached while no target draws them
                                           (default), 2 also a finished target's rectangle read while another is drawn */
        sTcTarget = e == NULL || *e == 0 ? 1 : atoi(e) < 0 ? 0 : atoi(e) > 2 ? 2 : atoi(e);
        memset(&sTcStat, 0, sizeof sTcStat);
        memset(sTcSlot, 0, sizeof sTcSlot);
        for (k = 0; k < 11; k++) {
            sTcShelf[k].y = -1;
        }
        sTcNextY = 0;
        sTcLast.slot = -1;
        sTcGen++;
        if (sTcOn) {
            gl.ActiveTexture(GL_TEXTURE0 + U_TCACHE);
            sTcTex = texture(GL_RGBA8UI, sTcW, sTcH, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
            sTcFbo = fbo_of(sTcTex, 0);
            gl.GenQueries(1, &sTcQuery);
            gl.ActiveTexture(GL_TEXTURE0 + U_VRAM);
        }
    }
    {
        const char *e = getenv("TTT_GL_PBO");
        sPboOn = e == NULL || strcmp(e, "0") != 0;
        sPboAt = 0;
        if (sPboOn) {
            gl.GenBuffers(1, &sPbo);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, sPbo);
            gl.BufferData(GL_PIXEL_UNPACK_BUFFER, PBO_RING, NULL, GL_STREAM_DRAW);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
    }
    {
        const char *e = getenv("TTT_GL_TIMER");
        memset(&sGpu, 0, sizeof sGpu);
        sGpu.on = e != NULL && atoi(e) > 0;
        if (sGpu.on) {
            gl.GenQueries(4, sGpu.q);
        }
        sGk = sGpu.on && atoi(e) == 2 && (sGkS != NULL || (sGkS = malloc(sizeof *sGkS)) != NULL);
        if (sGk) { /* by kind of work: the spans' queries, the pictures' stamps */
            void *f = getproc("glQueryCounter");
            memset(sGkS, 0, sizeof *sGkS);
            sGkS->want = -1;
            sGkS->readPic = 1; /* (the first picture's spans are numbered 1: gk_poll counts from the pacing VBlank's) */
            gl.GenQueries(GK_RING, sGkS->q);
            memcpy(&gl.QueryCounter, &f, sizeof f);
        }
    }

    gl.GenVertexArrays(1, &sEmptyVao);
    gl.GenVertexArrays(1, &sVao);
    gl.BindVertexArray(sVao);
    gl.GenBuffers(1, &sVbo);
    gl.BindBuffer(GL_ARRAY_BUFFER, sVbo);
    gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)VB_RING * (GLsizeiptr)sizeof(GlVtx), NULL, GL_STREAM_DRAW);
    for (k = 0; k < 6; k++) {
        gl.EnableVertexAttribArray((GLuint)k);
    }
    gl.VertexAttribIPointer(0, 2, GL_INT, sizeof(GlVtx), (const void *)offsetof(GlVtx, x));
    gl.VertexAttribIPointer(1, 1, GL_UNSIGNED_INT, sizeof(GlVtx), (const void *)offsetof(GlVtx, z));
    gl.VertexAttribIPointer(2, 1, GL_UNSIGNED_INT, sizeof(GlVtx), (const void *)offsetof(GlVtx, rgba));
    gl.VertexAttribIPointer(3, 3, GL_UNSIGNED_INT, sizeof(GlVtx), (const void *)offsetof(GlVtx, s));
    gl.VertexAttribIPointer(4, 1, GL_UNSIGNED_INT, sizeof(GlVtx), (const void *)offsetof(GlVtx, fog));
    gl.VertexAttribIPointer(5, 1, GL_UNSIGNED_INT, sizeof(GlVtx), (const void *)offsetof(GlVtx, state));
    gl.BindVertexArray(sEmptyVao);
    gl.Disable(GL_CULL_FACE);
    gl.Disable(GL_DITHER);
    gl.Disable(GL_SCISSOR_TEST);
    plain_state();
    if (gl.GetError() != 0) {
        snprintf(why, (size_t)whylen, "GL error while setting up");
        goto fail;
    }
    printf("ttt: gl: %s, %s\n", ver != NULL ? (const char *)ver : "?", ren != NULL ? (const char *)ren : "?");
    fflush(stdout);
    snprintf(gPortGpuInfo, sizeof gPortGpuInfo, "%s (OpenGL %s)", ren != NULL ? (const char *)ren : "?",
             ver != NULL ? (const char *)ver : "?");
    sReady = 1;
    return 1;

fail:
    free(tab);
    free(inv);
    free(sPal);
    free(sV);
    free(sS);
    free(sB);
    sPal = NULL;
    sV = NULL;
    sS = NULL;
    sB = NULL;
    /* The caller destroys this context (and all its GL objects) before retrying. Do not issue GL deletes here:
       loading entry points may have failed, and no object from this context may be deleted in the next one. */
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

void Gl_Report(void) {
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
            printf("ttt: gl: texture uploads: %u through the pixel buffer ring, %u from memory (TTT_GL_PBO %s)\n", sTexUploads[1],
                   sTexUploads[0], sPboOn ? "on" : "off");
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

int Gl_SelfTest(void) {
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
    gl_expect(Gl_AspectMargin("4:3") == 0 && Gl_AspectMargin("16:9") == 78 && Gl_AspectMargin("21:9") == 203 && Gl_AspectMargin("x") == 0,
              "aspect margins (796 and 1046 x 448)");
    { /* issue 8: the picture letterboxed in the window, or stretched over all of it (video.stretch) */
        int r[4];
        Gl_WindowFit(1920, 1080, 640, 448, 0, r);
        gl_expect(r[0] == 189 && r[1] == 0 && r[2] == 1542 && r[3] == 1080, "letterbox: pillars each side");
        Gl_WindowFit(640, 900, 640, 448, 0, r);
        gl_expect(r[0] == 0 && r[1] == 226 && r[2] == 640 && r[3] == 448, "letterbox: bars above and below");
        Gl_WindowFit(1920, 1080, 640, 448, 1, r);
        gl_expect(r[0] == 0 && r[1] == 0 && r[2] == 1920 && r[3] == 1080, "stretch: the whole window");
        Gl_WindowFit(640, 900, 796, 448, 1, r);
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
