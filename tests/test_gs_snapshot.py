"""Snapshot reads of a target through a synthetic GL driver: no SDL, display, disc or game execution.

A primitive that samples the snapshot of the target it draws into (the frame bent by a mesh of triangles, at scale 2 and
above) neither resolves that target into GS memory nor copies whole rows of it: only the rectangle drawn since the last
copy. Two-pass alpha-tested primitives (FB_ONLY) share a batch when they cover different pixels, and a batch starts with
the masks the last one left, so depth writes are not switched twice per primitive. A texture from GS memory is decoded
once into the texture cache and decoded again only when its pages, or what its texels depend on (TEXA), change; a
texture in a target's pages is read from GS memory as before. A batch runs the smallest program variant that draws it:
one colour output when GL can read the destination's weight from the source alpha."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

DRIVER = r'''
#include <assert.h>
static unsigned blit_log, draw_log;
#include "gpu_gl.c"
#include "gs_hw.c"
int gPortStateNoGs;
static int headless, speed = 100, swaps;
int Port_Headless(void) { return headless; }
int Port_Speed(void) { return speed; }
void Port_Fatal(int code, const char *msg) { (void)msg; exit(code); } /* plat_crash.c: the report, then the exit */
void Gs_AsyncDrain(void) {}
int Port_WindowGpu(void) { return 1; }
void Port_WindowDrawableSize(int *w, int *h) { *w = 320; *h = 240; }
void Port_WindowSwap(void) { swaps++; }
void Port_StateAdd(const char *n, void *p, uint32_t z, int f) {}
void Port_StateHooks(const char *(*busy)(void), void (*before)(void), void (*after)(void)) {}
int Port_StateLoading(void) { return 0; }
int Settings_GetInt(const char *k) { return !strcmp(k, "video.resolution") ? 2 : !strcmp(k, "video.deflicker") || !strcmp(k, "video.smooth"); }
void Settings_GetStr(const char *k, char *out, int n) { snprintf(out, (size_t)n, "4:3"); }
int Mods_TexturesActive(void) { return 0; }
void Tp_Settings(int d, int r) {}
int Tp_Name(const uint32_t *v, const Draw *d, const uint32_t *p, TpName *n) { return 0; }
void Tp_Rect(const Draw *d, TpName *n) {}
void Tp_Dump(const uint32_t *v, const Draw *d, const uint32_t *p, const TpName *n) {}
int Tp_Find(const TpName *n) { return -1; }
int Tp_Count(void) { return 0; }
int Tp_Take(int i, uint8_t **p, int *w, int *h) { return -1; }
void Tp_Free(uint8_t *p) { free(p); }
uint64_t Tp_Hash(const void *p, uint32_t n) { return 1; }
void Tp_Report(uint32_t a, uint32_t b, uint32_t c) {}
@STUBS@
static void tri(Cmd *c, int x0, int y0, int x1, int y1, int x2, int y2) {
    c->u.prim.v[0].x = x0 * 16; c->u.prim.v[0].y = y0 * 16;
    c->u.prim.v[1].x = x1 * 16; c->u.prim.v[1].y = y1 * 16;
    c->u.prim.v[2].x = x2 * 16; c->u.prim.v[2].y = y2 * 16;
    Hw_Exec(c);
}
/* FB_ONLY alpha test with depth writes: the vertices' alpha straddles AREF, so both passes draw. */
static void alpha_tri(Cmd *c, uint32_t aref, int x0, int y0, int x1, int y1, int x2, int y2) {
    Draw *d = &c->u.prim.d;
    d->aref = aref;
    c->u.prim.v[0].rgba = 0x00808080; c->u.prim.v[1].rgba = 0x80808080; c->u.prim.v[2].rgba = 0xFF808080;
    tri(c, x0, y0, x1, y1, x2, y2);
}
static void alpha_batches(void) {
    Cmd c = {0};
    Draw *d = &c.u.prim.d;
    c.type = CMD_TRIANGLE;
    d->prim = 3; d->ctx = 1; d->fbp = 32; d->fbw = 1; d->fbits = 32; d->gouraud = 1;
    d->scx1 = 63; d->scy1 = 31; d->colclamp = 1; d->zmax = UINT32_MAX;
    d->zbp = 96; d->zpsm = 0x30; d->zwrite = 1; d->ztest = 1; d->ztst = 1;
    tri(&c, 0, 0, 64, 0, 0, 32);                  /* makes the colour and depth targets (their loads draw too) */
    flush(FL_STATE);
    d->atest = 1; d->atst = 5; d->afail = 1;
    draw_log = 1;
    alpha_tri(&c, 0x80, 0, 0, 10, 0, 0, 10);      /* A */
    alpha_tri(&c, 0x81, 30, 0, 40, 0, 30, 10);    /* B: a new state record, apart from A: joins */
    alpha_tri(&c, 0x80, 40, 0, 30, 10, 40, 10);   /* C: shares B's edge only: joins */
    alpha_tri(&c, 0x81, 2, 2, 8, 2, 2, 8);        /* D: inside A: a batch of its own */
    alpha_tri(&c, 0x80, 31, 1, 33, 1, 31, 3);     /* E: on top of B (drawn already), apart from D: joins D */
    flush(FL_STATE);
    draw_log = 0;
}
static void cache_line(void) {
    printf("decodes %u cached %u direct %u\n", sTcStat.decodes, sS[sNs - 1][9] >> 31, sTcStat.direct);
}
static void decal_pass(Cmd *c) {
    tri(c, 0, 0, 8, 0, 0, 8);
    printf("pass %u\n", (unsigned)sB[sNb - 1].k.pass);
    flush(FL_STATE);
}
static void decal_alpha(int checkMerge) {
    Cmd c = {0}, u = {0};
    Draw *d = &c.u.prim.d;
    uint8_t index = 1;
    c.type = CMD_TRIANGLE;
    d->prim = 3; d->ctx = 1; d->fbp = 32; d->fbw = 1; d->fbits = 32;
    d->scx1 = 63; d->scy1 = 31; d->colclamp = 1; d->zmax = UINT32_MAX;
    d->zbp = 96; d->zpsm = 0x30; d->zwrite = d->ztest = d->ztst = 1;
    d->atest = d->afail = 1; d->atst = 5; d->aref = 128;
    d->tex = d->fst = d->tcc = d->tfx = 1;
    d->tbp = 1055; d->tbw = 2; d->tpsm = 0x13; d->tbits = 8;  /* two blocks across a page boundary */
    d->tw = 32; d->th = 16; d->lw = 5; d->lh = 4;
    sClut[256] = 0x8000; sClut[257] = 0x7F00; sClut[258] = 0xFF00;
    sClutHash = clut_hash();
    decal_pass(&c);                            /* all indices zero: >= 128, despite unused entry 1 */
    if (checkMerge) {
        /* An opaque strip between two adding blends. The ordinary run can merge, but removing a
           second pass must not move the neighbouring strips to the two-output program. */
        d->asel = 0; d->bsel = 2; d->csel = 0; d->dsel = 1;
        for (int test = 0; test <= 1; test++) {
            for (int i = 0; i < 3; i++) {
                d->blend = i != 1;
                d->atest = test && i == 1;
                tri(&c, 0, 0, 8, 0, 0, 8);
                assert(sB[sNb - 1].k.pass == 0);
            }
            merge_batches();
            printf("blend batches %u single %d\n", sNb, !!(sB[0].k.prog & PROG_SINGLE));
            flush(FL_STATE);
        }
        return;
    }
    d->aref = 129;
    decal_pass(&c);                            /* same texture, different threshold */
    d->aref = 128; d->tfx = 0; d->gouraud = 1;
    for (int k = 0; k < 3; k++) c.u.prim.v[k].rgba = 0x80808080;
    decal_pass(&c);                            /* MODULATE: interpolated alpha may be 127 */
    d->tfx = 1;
    decal_pass(&c);                            /* back to DECAL, cached */
    u.type = CMD_UPLOAD;
    u.u.upload.bitbltbuf = 1055ull << 32 | 2ull << 48 | 0x13ull << 56;
    u.u.upload.tx = 31; u.u.upload.ty = 15;
    u.u.upload.tw = u.u.upload.th = u.u.upload.bytes = 1;
    u.u.upload.data = &index;
    Hw_Exec(&u);
    decal_pass(&c);                            /* one texel of alpha 127 in the last block */
    sClut[257] = 0x8100; sClutHash = clut_hash();
    decal_pass(&c);                            /* a new CLUT also invalidates the answer */
    sGpuNewer[33] = 1;
    sPageGen[33] = ++sGenClock;
    decal_pass(&c);                            /* CPU can't prove the GPU's indices */
}
static void tex_cache(void) {
    Cmd c = {0}, u = {0};
    Draw *d = &c.u.prim.d;
    static uint8_t px[4] = {1, 2, 3, 4};
    c.type = CMD_TRIANGLE;
    d->prim = 3; d->ctx = 1; d->fbp = 32; d->fbw = 1; d->fbits = 32;
    d->scx1 = 63; d->scy1 = 31; d->colclamp = 1; d->zmax = UINT32_MAX;
    for (int k = 0; k < 3; k++) c.u.prim.v[k].rgba = 0x80808080;
    tri(&c, 0, 0, 64, 0, 0, 32);                  /* the target: page 1 */
    d->tex = d->fst = 1; d->tbp = 1024; d->tbw = 1; d->tbits = 32; d->tw = 64; d->th = 32; d->lw = 6; d->lh = 5;
    d->wms = d->wmt = 1;
    tri(&c, 0, 0, 8, 0, 0, 8);                    /* a texture in page 32: decoded */
    cache_line();
    tri(&c, 8, 0, 16, 0, 8, 8);                   /* the same texture: from the cache */
    cache_line();
    u.type = CMD_UPLOAD;                          /* one texel of it uploaded: decoded again */
    u.u.upload.bitbltbuf = 1024ull << 32 | 1ull << 48;
    u.u.upload.tw = u.u.upload.th = 1;
    u.u.upload.bytes = 4;
    u.u.upload.data = px;
    Hw_Exec(&u);
    tri(&c, 0, 0, 8, 0, 0, 8);
    cache_line();
    d->tpsm = 0x02; d->tbits = 16; d->ta0 = 0x80; /* 16 bits: TEXA is part of its texels */
    tri(&c, 0, 0, 8, 0, 0, 8);
    cache_line();
    d->ta0 = 0x40;
    tri(&c, 0, 0, 8, 0, 0, 8);
    cache_line();
    d->ta0 = 0x80;                                /* the first TEXA again: still cached */
    tri(&c, 0, 0, 8, 0, 0, 8);
    cache_line();
    d->tpsm = 0; d->tbits = 32; d->tbp = 32;      /* the target's own page: GS memory, as before */
    tri(&c, 0, 0, 8, 0, 0, 8);
    cache_line();
}
static void variant(Cmd *c) {
    tri(c, 0, 0, 8, 0, 0, 8);
    printf("prog %d blend %d\n", sB[sNb - 1].k.prog, sB[sNb - 1].k.blend);
}
static void variants(void) {
    Cmd c = {0};
    Draw *d = &c.u.prim.d;
    c.type = CMD_TRIANGLE;
    d->prim = 3; d->ctx = 1; d->fbp = 32; d->fbw = 1; d->fbits = 32;
    d->scx1 = 63; d->scy1 = 31; d->colclamp = 1; d->zmax = UINT32_MAX;
    for (int k = 0; k < 3; k++) c.u.prim.v[k].rgba = 0x80808080;
    variant(&c);                                  /* no blending: one output, blending off */
    d->blend = 1;
    d->asel = 0; d->bsel = 1; d->csel = 0; d->dsel = 1;
    variant(&c);                                  /* (Cs - Cd) As + Cd: weight 1 - As */
    for (int k = 0; k < 3; k++) c.u.prim.v[k].rgba = 0xFF808080;
    variant(&c);                                  /* As above 0x80: 1 - As would be negative, two outputs */
    d->asel = 1; d->bsel = 2; d->csel = 0; d->dsel = 2;
    variant(&c);                                  /* Cd As, As above 0x80: weight As, one output */
    for (int k = 0; k < 3; k++) c.u.prim.v[k].rgba = 0x80808080;
    d->asel = 1; d->bsel = 2; d->csel = 0; d->dsel = 2;
    variant(&c);                                  /* Cd As: weight As */
    d->asel = 0; d->bsel = 2; d->csel = 0; d->dsel = 1;
    variant(&c);                                  /* Cs As + Cd: weight 1 */
    d->asel = 1; d->bsel = 0; d->csel = 0; d->dsel = 1;
    variant(&c);                                  /* (Cd - Cs) As + Cd: weight 1 + As, two outputs */
    d->asel = 0; d->bsel = 1; d->csel = 2; d->dsel = 1;
    variant(&c);                                  /* C = FIX: two outputs */
    d->csel = 0; d->fba = 1;
    variant(&c);                                  /* FBA: the alpha stored is not As, two outputs */
    d->fba = 0; d->pabe = 1;
    variant(&c);                                  /* PABE: per pixel, two outputs */
}
/* The texture of tex_cache: page 32, read from the cache. */
static void cached_tex(Cmd *c) {
    Draw *d = &c->u.prim.d;
    c->type = CMD_TRIANGLE;
    d->prim = 3; d->ctx = 1; d->fbp = 32; d->fbw = 1; d->fbits = 32;
    d->scx1 = 63; d->scy1 = 31; d->colclamp = 1; d->zmax = UINT32_MAX;
    for (int k = 0; k < 3; k++) c->u.prim.v[k].rgba = 0x80808080;
    tri(c, 0, 0, 64, 0, 0, 32);
    d->tex = d->fst = 1; d->tbp = 1024; d->tbw = 1; d->tbits = 32; d->tw = 64; d->th = 32; d->lw = 6; d->lh = 5;
    d->wms = d->wmt = 1;
    tri(c, 0, 0, 8, 0, 0, 8);
}
/* A long session: the page clock past 32 bits still marks a texture whose page changed. */
static void clock_wrap(void) {
    Cmd c = {0}, u = {0};
    static uint8_t px[4] = {1, 2, 3, 4};
    cached_tex(&c);
    sGenClock = 0xFFFFFFFFu;
    u.type = CMD_UPLOAD;
    u.u.upload.bitbltbuf = 1024ull << 32 | 1ull << 48;
    u.u.upload.tw = u.u.upload.th = 1;
    u.u.upload.bytes = 4;
    u.u.upload.data = px;
    Hw_Exec(&u);
    tri(&c, 0, 0, 8, 0, 0, 8);
    cache_line();
}
/* A batch full right after the lookup: the primitive waits in the next flush window, and an entry decoded again while
   it waits flushes it first (a page change without a flush stands for any such invalidation). */
static void flush_guard(void) {
    Cmd c = {0};
    uint32_t f0;
    cached_tex(&c);
    f0 = sFlushes;
    while (sFlushes == f0) tri(&c, 0, 0, 8, 0, 0, 8);
    sPageGen[32] = ++sGenClock;
    f0 = sFlushes;
    tri(&c, 0, 0, 8, 0, 0, 8);
    printf("flushes %u decodes %u\n", sFlushes - f0, sTcStat.decodes);
}
static void presentation(void) {
    const uint64_t now = 1000000000;
    const uint64_t recent = now - VBLANK_NS, stale = now - 2 * VBLANK_NS;
    sFs.on = 0;
    gGsGlSkip = 1;
    sBlitNs = 0;
    assert(!skip_present(recent, now));
    sBlitNs = now - VBLANK_NS * 3 / 4 + 1;
    assert(skip_present(recent, now));
    sBlitNs--;
    assert(!skip_present(recent, now));
    sBlitNs = now - 18000000;
    assert(!skip_present(recent, now));
    assert(!skip_present(stale + 1, now));
    assert(skip_present(stale, now));
    sSwapCost = VBLANK_NS / 32;
    assert(skip_present(recent, now));
    sSwapCost--;
    assert(!skip_present(recent, now));
    gGsGlSkip = 0;
    assert(!skip_present(stale, now));
    gGsGlSkip = 1;
    headless = 1;
    assert(skip_present(recent, now));
    headless = 0;
    speed = 300;
    assert(skip_present(recent, now));
    speed = 100;
    sLowLat = 1;
    assert(skip_present(recent, now));
    sLowLat = 0;
    sFs.on = 1;
    assert(skip_present(recent, now));
    sBlitNs = now - 25000000;
    assert(!skip_present(stale, now));

    /* Even with the window starved, neither field containing skipped primitives may reach swap. */
    Cmd c = {.type = CMD_SHOW};
    c.u.show.window = 1;
    sBlitNs = 0;
    sFs.skipping = 1;
    for (unsigned vb = 1; vb <= 3; vb++) {
        c.u.show.vblank = vb;
        show(&c);
        assert(swaps == (vb == 3));
    }
    printf("presentation OK\n");
}
static void draw_slots(void) {
    Cmd c = {0}, barrier = {.type = CMD_BARRIER};
    Draw *d = &c.u.prim.d;
    c.type = CMD_TRIANGLE;
    d->prim = 3; d->fbp = 32; d->fbw = 1; d->fbits = 32; d->colclamp = 1; d->zmax = UINT32_MAX;
    d->scx1 = 63; d->scy1 = 31;
    tri(&c, 0, 0, 8, 0, 0, 8);
    c.drawSlot = 1;
    d->scx0 = 32;
    tri(&c, 0, 0, 8, 0, 0, 8); /* clipped in slot 1 */
    Hw_Exec(&barrier); /* invalidates the derived state, not the slots */
    c.same = 1;
    c.drawSlot = 0;
    tri(&c, 0, 0, 8, 0, 0, 8); /* slot 0 draws, even though the command still holds slot 1's scissor */
    c.drawSlot = 1;
    d->scx0 = 0;
    tri(&c, 0, 0, 8, 0, 0, 8);
    printf("queued %u\n", sNv);
    c.same = 0;
    tri(&c, 0, 0, 8, 0, 0, 8); /* replacing slot 1 makes the triangle visible */
    printf("queued %u\n", sNv);
}
static void clipped_triangles(void) {
    Cmd c = {0};
    Draw *d = &c.u.prim.d;
    c.type = CMD_TRIANGLE;
    d->prim = 3; d->ctx = 1; d->fbp = 32; d->fbw = 1; d->fbits = 32;
    d->scx0 = 8; d->scx1 = 47; d->scy0 = 4; d->scy1 = 27;
    d->colclamp = 1; d->zmax = UINT32_MAX;
    tri(&c, 0, 6, 6, 6, 0, 20);
    tri(&c, 48, 6, 58, 6, 48, 20);
    tri(&c, 10, 0, 15, 0, 15, 2);
    tri(&c, 10, 28, 15, 28, 15, 30);
    printf("queued %u\n", sNv);
    tri(&c, 7, 3, 9, 3, 9, 6);
    tri(&c, 47, 27, 50, 27, 47, 30);
    tri(&c, 0, 0, 63, 0, 0, 31); /* all vertices outside, interior visible */
    printf("queued %u\n", sNv);
    flush(FL_STATE);
    d->gouraud = d->atest = d->afail = d->ztest = d->zwrite = d->ztst = 1;
    d->atst = 5; d->zbp = 96; d->zpsm = 0x30;
    alpha_tri(&c, 128, 8, 4, 30, 4, 8, 26);
    d->atest = 0;
    tri(&c, 48, 6, 58, 6, 48, 20); /* a different batch, even though clipped */
    d->atest = 1;
    alpha_tri(&c, 128, 8, 4, 30, 4, 8, 26);
    draw_log = 1;
    flush(FL_STATE);
    draw_log = 0;
    d->atest = 0;
    uint32_t before = sFlushes;
    for (int i = 0; i < MAX_VERTS / 3; ++i) tri(&c, 48, 6, 58, 6, 48, 20);
    d->atest = 1;
    alpha_tri(&c, 128, 10, 10, 15, 10, 10, 15);
    printf("after full %u %u %u %u\n", sNv, sNs, sNb, sFlushes - before);
}
static void display_rows(void) {
    DispRegs regs = {0};
    int w, h;
    regs.pmode = 1;
    regs.dispfb[0] = 1 | (1 << 9); /* 64 pixels wide, page 1 */
    int colour = rt_get(0, 32, 1, 0, 32);
    int depth = rt_get(1, 64, 1, 0x30, 32);
    for (int z = 1; z <= 2; z++) {
        regs.smode2 = z == 2 ? 3 : 0;
        mark(colour, 0, 63, 0, 31);
        mark(depth, 0, 63, 0, 31);
        for (int lines = 32 * z; lines <= 32 * z + 1; lines++) {
            regs.display[0] = (63ull << 32) | ((uint64_t)(lines - 1) << 44);
            display(&regs, &w, &h);
            printf("dirty %d %d\n", sRt[colour].dirty, sRt[depth].dirty);
        }
    }
}
int main(int argc, char **argv) {
    char why[128];
    Cmd c = {0};
    Draw *d = &c.u.prim.d;
    GpuInit in = {0};
    in.glGetProc = getproc;
    assert(Hw_Init(&gGpuGl, &in, why, sizeof why));
    if (argc > 1) {
        if (!strcmp(argv[1], "texcache")) tex_cache(); else if (!strcmp(argv[1], "variants")) variants();
        else if (!strcmp(argv[1], "clockwrap")) clock_wrap(); else if (!strcmp(argv[1], "flushguard")) flush_guard();
        else if (!strcmp(argv[1], "decal")) decal_alpha(0);
        else if (!strcmp(argv[1], "decalmerge")) decal_alpha(1);
        else if (!strcmp(argv[1], "displayrows")) display_rows();
        else if (!strcmp(argv[1], "presentation")) presentation();
        else if (!strcmp(argv[1], "drawslots")) draw_slots();
        else if (!strcmp(argv[1], "clipped")) clipped_triangles();
        else alpha_batches();
        return 0;
    }
    sScale = 2;
    c.type = CMD_TRIANGLE;
    d->prim = 3; d->ctx = 1; d->fbp = 32; d->fbw = 1; d->fbits = 32;
    d->scx1 = 63; d->scy1 = 31; d->colclamp = 1; d->zmax = UINT32_MAX;
    for (int k = 0; k < 3; k++) c.u.prim.v[k].rgba = 0x80808080;
    tri(&c, 0, 0, 64, 0, 0, 32);                  /* the whole 64 x 32 target */
    d->tex = d->fst = 1; d->tbp = 32; d->tbw = 1; d->tbits = 32; d->tw = 64; d->th = 32; d->wms = d->wmt = 1;
    blit_log = 1;
    /* Strip connectors: equal positions even with different Z. The first real triangle still needs the whole copy. */
    c.u.prim.v[1].z = 1;
    tri(&c, 4, 5, 4, 5, 8, 7);
    tri(&c, 4, 5, 8, 7, 8, 7);
    tri(&c, 4, 5, 8, 7, 4, 5);
    printf("connector copies %llu\n", (unsigned long long)sSnapCopies);
    tri(&c, 40, 20, 41, 20, 40, 21);              /* reads its own target: the first copy is whole */
    d->tex = 0;
    tri(&c, 40, 20, 47, 20, 40, 23);              /* drawn: x 40..47, y 20..23 */
    d->tex = 1;
    tri(&c, 0, 0, 0, 0, 63, 31);                  /* must not enlarge or consume the dirty rectangle */
    tri(&c, 40, 20, 47, 20, 40, 23);              /* reads it again: only that rectangle copied */
    blit_log = 0;
    printf("resolves %u dirty %d\n", sGlStat.resolves, sRt[0].dirty);
    memset(&c, 0, sizeof c);                      /* a copy out of the target's pages: GS memory is read now */
    c.type = CMD_COPY;
    c.u.copy.bitbltbuf = 32ull | 1ull << 16 | 64ull << 32 | 1ull << 48;
    c.u.copy.tw = c.u.copy.th = 1;
    Hw_Exec(&c);
    printf("resolves %u dirty %d\n", sGlStat.resolves, sRt[0].dirty);
    return 0;
}
'''


@unittest.skipUnless(shutil.which("clang"), "clang with guest-pointer support required")
class SnapshotReads(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / "snapshot"
        text = (ROOT / "port/src/gpu_gl.c").read_text()
        table = text.split("static struct {", 1)[1].split("} gl;", 1)[0]
        bodies = {"GetString": 'return (const unsigned char *)"synthetic";',
                  "GetShaderiv": "*a2 = 1;", "GetProgramiv": "*a2 = 1;",
                  "CreateShader": "return 1;", "CreateProgram": "return 1;",
                  "GetError": "return 0;", "GetUniformLocation": "return -1;",
                  "CheckFramebufferStatus": "return GL_FRAMEBUFFER_COMPLETE;",
                  "GetIntegerv": "*a1 = 1000000;",
                  "BlitFramebuffer": 'if (blit_log) printf("blit %d %d %d %d\\n", a0, a1, a2, a3);',
                  "ReadPixels": "memset(a6, 0, (size_t)a2 * a3 * 4);",
                  "DrawArrays": 'if (draw_log) printf("draw %d\\n", a2);',
                  "DepthMask": 'if (draw_log) printf("depth %d\\n", a0);',
                  "ColorMask": 'if (draw_log) printf("color %d%d%d%d\\n", a0, a1, a2, a3);'}
        for name in ("GenTextures", "GenFramebuffers", "GenBuffers", "GenVertexArrays"):
            bodies[name] = "static unsigned objects; for (int i=0; i<a0; i++) a1[i] = ++objects;"
        stubs, mapping = [], []
        for ret, name, args in re.findall(r"([\w *]+)\(\*(\w+)\)\(([^;]*)\);", table):
            params = [] if args == "void" else args.split(",")
            signature = ",".join(f"{p.strip()} a{i}" for i, p in enumerate(params)) or "void"
            body = bodies.get(name, "" if ret.strip() == "void" else "return 0;")
            stubs.append(f"static {ret.strip()} fake_{name}({signature}) {{ {body} }}")
            mapping.append(f'if (!strcmp(name, "gl{name}")) return (void *)fake_{name};')
        stubs.append("static void *getproc(const char *name) {\n" + "\n".join(mapping) + "\nreturn NULL;\n}")
        src = Path(cls.tmp.name) / "snapshot.c"
        src.write_text(DRIVER.replace("@STUBS@", "\n".join(stubs)))
        r = subprocess.run(["clang", "-std=gnu11", "-fms-extensions", "-ffunction-sections", "-fdata-sections",
                            "-I", str(ROOT / "port/src"), "-I", str(ROOT / "port/include"),
                            "-I", str(ROOT / "build/gen"), str(src), str(ROOT / "port/src/gs_core.c"),
                            "-Wl,--gc-sections", "-lm", "-pthread", "-o", str(cls.exe)],
                           capture_output=True, text=True, timeout=60)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)
        p = subprocess.run([str(cls.exe)], capture_output=True, text=True, timeout=10)
        if p.returncode or p.stderr:
            raise AssertionError(p.stdout + p.stderr)
        cls.lines = p.stdout.splitlines()
        p = subprocess.run([str(cls.exe), "alpha"], capture_output=True, text=True, timeout=10)
        if p.returncode or p.stderr:
            raise AssertionError(p.stdout + p.stderr)
        log = p.stdout.splitlines()
        draws = [i for i, l in enumerate(log) if l.startswith("draw ")]
        cls.alpha = log[draws[0]:draws[-1] + 1] if draws else log
        cls.cache = cls.run_mode("texcache")
        cls.cache_off = cls.run_mode("texcache", TTT_GS_TEXCACHE="0")
        cls.variants = cls.run_mode("variants", prefix="prog ")
        cls.clock_wrap = cls.run_mode("clockwrap")
        cls.flush_guard = cls.run_mode("flushguard", prefix="flushes ")

    @classmethod
    def run_mode(cls, mode, prefix="decodes ", **env):
        p = subprocess.run([str(cls.exe), mode], capture_output=True, text=True, timeout=10, env={**os.environ, **env})
        if p.returncode or p.stderr:
            raise AssertionError(p.stdout + p.stderr)
        return [l for l in p.stdout.splitlines() if l.startswith(prefix)]

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_display_resolves_the_next_page_only_when_a_line_reads_it(self):
        self.assertEqual(self.run_mode("displayrows", prefix="dirty "), ["dirty 0 1", "dirty 0 0"] * 2)

    def test_feedback_strip_connectors_do_not_read_the_target(self):
        self.assertIn("connector copies 0", self.lines)

    def test_draw_slots_survive_barriers_and_ignore_stale_command_bytes(self):
        self.assertEqual(self.run_mode("drawslots", prefix="queued "), ["queued 6", "queued 9"])

    def test_a_newer_picture_only_supersedes_a_recent_one_in_a_burst(self):
        self.assertEqual(self.run_mode("presentation", prefix="presentation "), ["presentation OK"])

    def test_triangles_are_culled_only_if_wholly_outside_the_scissor(self):
        self.assertEqual(self.run_mode("clipped", prefix="queued "), ["queued 0", "queued 9"])

    def test_clipping_does_not_join_overlapping_two_pass_draws(self):
        for merge in ("0", "1"):
            self.assertEqual(self.run_mode("clipped", prefix="draw ", TTT_GS_MERGE=merge), ["draw 3"] * 4)

    def test_fully_clipped_window_restarts_at_the_same_vertex_limit(self):
        self.assertEqual(self.run_mode("clipped", prefix="after full "), ["after full 3 1 1 1"])

    def test_copies_only_the_rectangle_drawn_since_the_last_copy(self):
        blits = [tuple(map(int, l.split()[1:])) for l in self.lines if l.startswith("blit ")]
        # 2x: the first copy is whole (128 x 64); then the union of both triangles drawn after it, x 40..47 and
        # y 20..23, with one pixel more each side in x: x 39..48 -> 78..98, y 20..23 -> 40..48
        self.assertEqual(blits, [(0, 0, 128, 64), (78, 40, 98, 48)])

    def test_two_pass_primitives_on_different_pixels_share_a_batch(self):
        # A, B and C (apart, or sharing one edge) in one batch: passing pixels with depth writes, then failing ones
        # without. D overlaps A: a new batch, which E (apart from D) joins; it starts with the failing pixels, whose
        # masks the last batch left, so depth writes switch once, not twice
        self.assertEqual(self.alpha, ["draw 9", "depth 0", "draw 9", "draw 6", "depth 1", "draw 6"])

    def test_a_texture_is_decoded_once_until_its_pages_or_texa_change(self):
        self.assertEqual(self.cache, ["decodes 1 cached 1 direct 0",   # decoded
                                      "decodes 1 cached 1 direct 0",   # reused
                                      "decodes 2 cached 1 direct 0",   # its page uploaded: decoded again
                                      "decodes 3 cached 1 direct 0",   # 16 bits, TEXA 0x80
                                      "decodes 4 cached 1 direct 0",   # TEXA 0x40: another entry
                                      "decodes 4 cached 1 direct 0",   # TEXA 0x80 again: the first one
                                      # in the primitive's own target's page: read from that target's snapshot
                                      # (95228e3), neither the cache nor GS memory
                                      "decodes 4 cached 0 direct 0"])

    def test_the_cache_turns_off(self):
        self.assertEqual(self.cache_off, ["decodes 0 cached 0 direct 0"] * 7)

    def test_decal_alpha_uses_only_known_indices_and_the_current_test(self):
        self.assertEqual(self.run_mode("decal", "pass "), [f"pass {p}" for p in (0, 2, 2, 0, 2, 0, 2)])
        self.assertEqual(self.run_mode("decal", "pass ", TTT_GS_TEXCACHE="0"), ["pass 2"] * 7)

    def test_removing_a_decal_pass_does_not_promote_adjacent_blends(self):
        self.assertEqual(
            self.run_mode("decalmerge", "blend batches ", TTT_GS_MERGE="1"),
            ["blend batches 1 single 0", "blend batches 3 single 1"],
        )

    def test_a_batch_has_one_colour_output_when_gl_reads_the_weight_from_the_source_alpha(self):
        # prog: 1 cached (untextured here) | 4 one output; blend: equation (1 add) | the destination's weight << 4
        # (0 the second output, 1 zero, 2 one, 3 As, 4 1 - As)
        self.assertEqual(self.variants, ["prog 5 blend 0",    # no blending: blending off
                                         "prog 5 blend 65",   # 1 - As
                                         "prog 1 blend 1",    # 1 - As, As above 0x80: two outputs
                                         "prog 5 blend 49",   # As, As above 0x80
                                         "prog 5 blend 49",   # As
                                         "prog 5 blend 33",   # 1
                                         "prog 1 blend 3",    # 1 + As (Cs subtracted: reverse subtract)
                                         "prog 1 blend 1",    # FIX
                                         "prog 1 blend 1",    # FBA
                                         "prog 1 blend 1"])   # PABE

    def test_a_page_changed_after_the_clock_passes_32_bits_still_decodes_again(self):
        self.assertEqual(self.clock_wrap, ["decodes 2 cached 1 direct 0"])

    def test_an_entry_decoded_again_flushes_draws_queued_after_a_full_batch(self):
        self.assertEqual(self.flush_guard, ["flushes 1 decodes 2"])

    def test_reading_its_own_snapshot_does_not_resolve_and_leaves_it_dirty(self):
        counts = [l for l in self.lines if l.startswith("resolves ")]
        self.assertEqual(counts[0], "resolves 0 dirty 1")
        # a later reader of GS memory still gets the target resolved
        self.assertEqual(counts[1], "resolves 1 dirty 0")


if __name__ == "__main__":
    unittest.main()
