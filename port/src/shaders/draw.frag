// The primitives' pixels: everything the GS does per pixel in integers (texel addressing, wrap, CLUT, TEXA,
// bilinear with 4-bit fractions, TFX / TCC, fog, alpha test, FBA); the blend is fixed-function dual-source blending
// (Cs * |ks| and |kd|). Variants by CACHED / SNAP / SINGLE (gs_hw.c Key.prog). State record: gs_hw.c state_of().
SLOT(U_STATES) uniform usamplerBuffer uStates;
SLOT(U_PAL) uniform usampler2D uPal;
// the snapshot of the target the texture is (scaled / widescreen, T37)
SLOT(U_SNAP) uniform sampler2D uSnap;
// a texture pack's replacement of the texture (T39, docs/port/textures.md)
SLOT(U_REPL) uniform sampler2D uRepl;
// the texture cache: textures decoded once (tc_lookup)
SLOT(U_TCACHE) uniform usampler2D uTCache;
LOC(0) noperspective in vec4 vCol;
LOC(1) flat in uint vColF;
LOC(2) noperspective in vec3 vTex;
LOC(3) noperspective in float vFog;
LOC(4) flat in uint vFogF;
LOC(5) flat in uint vState;
#ifdef SINGLE
layout(location = 0) out vec4 oCol;
#else
layout(location = 0, index = 0) out vec4 oCol;
layout(location = 0, index = 1) out vec4 oFac;
#endif
uvec4 s0, s1, s2;
bool gDirect = false;
// the check: texels from GS memory even when cached
int wrapc(int u, uint wm, int size, int mn, int mx) {
    if (wm == 0u) return u & (size - 1);
    if (wm == 1u) return u < 0 ? 0 : (u >= size ? size - 1 : u);
    if (wm == 2u) return u < mn ? mn : (u > mx ? mx : u);
    return (u & mn) | mx;
}
uvec4 texel(int u, int v) {
    uint tpsm = (s0.y >> 20) & 63u, bits = psm_bits(tpsm), lw = (s0.y >> 26) & 15u, lh = s0.z & 15u;
    int tw = 1 << min(lw, 10u), th = 1 << min(lh, 10u);
    u = wrapc(u, (s0.z >> 4) & 3u, tw, int(s0.w & 1023u), int((s0.w >> 10) & 1023u));
    v = wrapc(v, (s0.z >> 6) & 3u, th, int(s1.x & 1023u), int((s1.x >> 10) & 1023u));
#ifdef CACHED
    return texelFetch(uTCache, ivec2(u + int(s2.y & 8191u) - 1024, v + int((s2.y >> 13) & 8191u) - 1024), 0);
#else
    if (!gDirect && (s2.y & 0x80000000u) != 0u) return texelFetch(uTCache, ivec2(u + int(s2.y & 8191u) - 1024, v + int((s2.y >> 13) & 8191u) - 1024), 0);
    uint c = gs_read(s0.y & 0x3FFFu, (s0.y >> 14) & 63u, tpsm, uint(u), uint(v));
    if (bits <= 8u) return texelFetch(uPal, ivec2(int(c), int((s0.z >> 8) & 0xFFFFu)), 0);
    return expandc(c, bits, s1.y & 255u, (s1.y >> 8) & 255u, (s0.x & (1u << 19)) != 0u);
#endif
}
// a texel of a target's snapshot at full resolution: (hu, hv) in its GL pixels, its margin in s2.y; the wrap mode on the GS texel, the left margin unwrapped; stored as the GS would (16 bits: 5 per channel), then TEXA
#ifndef CACHED
int fdiv(int a, int b) { return a >= 0 ? a / b : -((b - 1 - a) / b); }
uvec4 snap_texel(int hu, int hv) {
    int S = uScale, m = int(s2.y), u = fdiv(hu, S), v = fdiv(hv, S), su = hu - u * S, sv = hv - v * S;
    uint tpsm = (s0.y >> 20) & 63u, bits = psm_bits(tpsm), lw = (s0.y >> 26) & 15u, lh = s0.z & 15u;
    int tw = 1 << min(lw, 10u), th = 1 << min(lh, 10u);
    if (u >= 0 || u < -m) u = wrapc(u, (s0.z >> 4) & 3u, tw, int(s0.w & 1023u), int((s0.w >> 10) & 1023u));
    v = wrapc(v, (s0.z >> 6) & 3u, th, int(s1.x & 1023u), int((s1.x >> 10) & 1023u));
    ivec2 ts = textureSize(uSnap, 0);
    vec4 f = texelFetch(uSnap, clamp(ivec2((u + m) * S + su, v * S + sv), ivec2(0), ts - 1), 0);
    uvec4 b = uvec4(uvec3(clamp(f.rgb, 0.0, 1.0) * 255.0 + 0.5), uint(clamp(f.a * 128.0, 0.0, 255.0) + 0.5));
    uint ta0 = s1.y & 255u, ta1 = (s1.y >> 8) & 255u;
    bool aem = (s0.x & (1u << 19)) != 0u;
    if (bits == 16u) return expandc((b.r >> 3) | ((b.g >> 3) << 5) | ((b.b >> 3) << 10) | (b.a >= 128u ? 0x8000u : 0u), 16u, ta0, ta1, aem);
    return expandc(b.r | (b.g << 8) | (b.b << 16) | (b.a << 24), bits, ta0, ta1, aem);
}
#ifdef SNAP
uvec4 tap(bool snap, int u, int v) { return snap_texel(u, v); }
#else
uvec4 tap(bool snap, int u, int v) { return snap ? snap_texel(u, v) : texel(u, v); }
#endif
#else
uvec4 tap(bool snap, int u, int v) { return texel(u, v); }
#endif
uvec4 sample_tex(int u16, int v16, float q) {
    uint fl = s0.x, filterMode = (fl >> 7) & 3u;
#if defined(CACHED)
    bool linear = filterMode == 1u, snap = false;
#elif defined(SNAP)
    bool linear = filterMode == 1u, snap = true;
#else
    bool linear = filterMode == 1u, snap = (fl & 0x80000000u) != 0u;
#endif
    if (filterMode == 2u) {
        int lodk = int(s0.w >> 20); if (lodk >= 2048) lodk -= 4096;
        int lod = (fl & (1u << 14)) != 0u ? lodk : (int(floor(-log2(max(abs(q), 1e-30)) * 16.0)) << ((fl >> 15) & 3u)) + lodk;
        linear = lod <= 0 ? (fl & (1u << 17)) != 0u : (fl & (1u << 18)) != 0u;
    }
    if (snap) { u16 = clamp(u16, -(1 << 24), 1 << 24) * uScale; v16 = clamp(v16, -(1 << 24), 1 << 24) * uScale; }
// 1/16 of its GL pixels
    if (!linear) return tap(snap, u16 >> 4, v16 >> 4);
    u16 -= 8; v16 -= 8;
    int u0 = u16 >> 4, v0 = v16 >> 4;
    uint fu = uint(u16 & 15), fv = uint(v16 & 15);
    uvec4 c00 = tap(snap, u0, v0);
    if (fu == 0u && fv == 0u) return c00;
    uvec4 c10 = tap(snap, u0 + 1, v0), c01 = tap(snap, u0, v0 + 1), c11 = tap(snap, u0 + 1, v0 + 1);
    return (c00 * ((16u - fu) * (16u - fv)) + c10 * (fu * (16u - fv)) + c01 * ((16u - fu) * fv) + c11 * (fu * fv)) >> 8;
}
// T39: the replacement instead of the texture, at its own resolution: the coordinate in texels of the GS texture (1/16), wrapped as CLAMP says (REPEAT by the sampler, clamps on the edge texels' centres), then the replacement's mip-mapped bilinear filter (TEX1 linear) or its nearest texel; its values are the GS's (alpha 0x80 = 1.0)
#if !defined(CACHED) && !defined(SNAP)
float rwrap(float x, uint wm, float size, uint mn, uint mx, float halfTexel) {
    if (wm == 1u) return clamp(x, halfTexel, size - halfTexel);
    if (wm == 2u) return clamp(x, float(mn) + halfTexel, float(mx) + 1.0 - halfTexel);
    if (wm == 3u) return float((int(floor(x)) & int(mn)) | int(mx)) + fract(x);
    return x;
}
uvec4 repl_sample(int u16, int v16) {
    uint lw = (s0.y >> 26) & 15u, lh = s0.z & 15u, fl = s0.x, filterMode = (fl >> 7) & 3u;
    vec2 ts = vec2(float(1 << min(lw, 10u)), float(1 << min(lh, 10u))), rs = vec2(textureSize(uRepl, 0));
    vec2 o = vec2(float((s2.z >> 1) & 2047u), float(s2.w & 4095u)), sz = vec2(float((s2.z >> 12) & 4095u), float((s2.w >> 12) & 4095u));
    vec2 p = vec2(float(u16), float(v16)) * 0.0625, h = 0.5 * sz / rs;
    vec2 g = p / sz, gx = dFdx(g), gy = dFdy(g);
    p.x = rwrap(p.x, (s0.z >> 4) & 3u, ts.x, s0.w & 1023u, (s0.w >> 10) & 1023u, h.x);
    p.y = rwrap(p.y, (s0.z >> 6) & 3u, ts.y, s1.x & 1023u, (s1.x >> 10) & 1023u, h.y);
    vec2 c = (p - o) / sz;
    bool linear = filterMode == 1u || (filterMode == 2u && (fl & (3u << 17)) != 0u);
    vec4 f = linear ? textureGrad(uRepl, c, gx, gy) : textureLod(uRepl, (floor(c * rs) + 0.5) / rs, 0.0);
    return uvec4(f * 255.0 + 0.5);
}
#endif
int stq(float s, float q, uint lsize) {
    float r = trunc(s / (q == 0.0 ? 1e-30 : q) * float(16 << lsize));
    return int(clamp(r, -1073741823.0, 1073741823.0));
}
void main() {
    int st = int(vState) * 3;
    s0 = texelFetch(uStates, st); s1 = texelFetch(uStates, st + 1); s2 = texelFetch(uStates, st + 2);
    uint fl = s0.x;
    ivec2 pix = ivec2(gl_FragCoord.xy) / uScale;
// the GS pixel, margin included (so is the scissor)
    if (pix.x < int(s1.z & 0xFFFFu) || pix.x > int(s1.z >> 16) || pix.y < int(s1.w & 0xFFFFu) || pix.y > int(s1.w >> 16)) discard;
    bool gouraud = (fl & 32u) != 0u;
    uvec4 c = gouraud ? uvec4(clamp(vCol, 0.0, 255.0)) : unpack32(vColF);
    if ((fl & 1u) != 0u) {
        int u16, v16;
        if ((fl & 2u) != 0u) { u16 = int(floor(vTex.x)); v16 = int(floor(vTex.y)); }
        else { u16 = stq(vTex.x, vTex.z, (s0.y >> 26) & 15u); v16 = stq(vTex.y, vTex.z, s0.z & 15u); }
#if defined(CACHED) || defined(SNAP)
        uvec4 tc = sample_tex(u16, v16, vTex.z);
#else
        if (uPass == 3) {
            if ((fl & 0x80000000u) != 0u || (s2.z & 1u) != 0u || (s2.y & 0x80000000u) == 0u) discard;
            uvec4 a = sample_tex(u16, v16, vTex.z);
            gDirect = true;
            if (all(equal(a, sample_tex(u16, v16, vTex.z)))) discard;
            oCol = vec4(1.0);
            return;
        }
        uvec4 tc = (s2.z & 1u) != 0u ? repl_sample(u16, v16) : sample_tex(u16, v16, vTex.z);
#endif
        uint tfx = (fl >> 2) & 3u;
        bool tcc = (fl & 16u) != 0u;
        uvec3 rgb = tfx == 0u ? (tc.rgb * c.rgb) >> 7 : (tfx == 1u ? tc.rgb : ((tc.rgb * c.rgb) >> 7) + c.a);
        uint a = !tcc ? c.a : (tfx == 0u ? (tc.a * c.a) >> 7 : (tfx == 2u ? tc.a + c.a : tc.a));
        c = min(uvec4(rgb, a), uvec4(255u));
    }
    if (uPass == 3) discard;
    if ((fl & 64u) != 0u) {
        uint f = gouraud ? uint(clamp(vFog, 0.0, 255.0)) : min(vFogF, 255u);
        uvec3 fc = unpack32(s2.x).rgb;
        c.rgb = (c.rgb * f + fc * (255u - f)) >> 8;
    }
    uint sa = c.a;
    if ((fl & 1024u) != 0u && uPass != 0) {
        uint atst = (fl >> 11) & 7u, aref = s0.z >> 24;
        bool pass = atst == 1u || (atst == 2u && sa < aref) || (atst == 3u && sa <= aref) || (atst == 4u && sa == aref) ||
                    (atst == 5u && sa >= aref) || (atst == 6u && sa > aref) || (atst == 7u && sa != aref);
        if (pass == (uPass == 2)) discard;
    }
    float ks = 1.0, kd = 0.0;
    if ((fl & (1u << 21)) != 0u && !((fl & (1u << 20)) != 0u && sa < 128u)) {
        uint as_ = (fl >> 22) & 3u, bs = (fl >> 24) & 3u, cs = (fl >> 26) & 3u, ds = (fl >> 28) & 3u;
        float cc = (cs == 0u ? float(sa) : (cs == 1u ? 128.0 : float((s1.x >> 20) & 255u))) / 128.0;
        ks = abs((as_ == 0u ? cc : 0.0) - (bs == 0u ? cc : 0.0) + (ds == 0u ? 1.0 : 0.0));
        kd = abs((as_ == 1u ? cc : 0.0) - (bs == 1u ? cc : 0.0) + (ds == 1u ? 1.0 : 0.0));
    }
    oCol = vec4(min(vec3(c.rgb) * ks, 255.0) / 255.0, float((fl & 512u) != 0u ? sa | 128u : sa) / 128.0);
#ifndef SINGLE
    oFac = vec4(0.0, 0.0, 0.0, kd);
#endif
}
