// The display: gs_core.c's display_into() on the mirror, or on a target or its snapshot at full resolution.
// The picture is (width + 2 margins) x lines GS pixels, uOut.x pixels each.
SLOT(U_DSP0) uniform sampler2D uDsp0;
SLOT(U_DSP1) uniform sampler2D uDsp1;
layout(location = 0) out vec4 oCol;
uvec4 cpix(int k, int x, int r, ivec2 f, out bool inn) {
    int m = uTex[k].x != 0 && uTex[k].z != 0 ? uTex[k].y : 0;
    uint bits = psm_bits(uCa[k].z);
    inn = !(x < -m || r < 0 || x >= uCb[k].z + m || r >= uCb[k].w);
    if (!inn) return uvec4(0u);
    if (uTex[k].x != 0) {
        ivec2 p = ivec2((int(uCa[k].w & 0xFFFFu) + x + uTex[k].y) * uOut.x + f.x,
                        int(uCa[k].w >> 16) * uOut.x + (r * uOut.x + f.y) / uTex[k].w);
        vec4 f = k == 0 ? texelFetch(uDsp0, p, 0) : texelFetch(uDsp1, p, 0);
        uvec4 b = uvec4(uvec3(clamp(f.rgb, 0.0, 1.0) * 255.0 + 0.5), uint(clamp(f.a * 128.0, 0.0, 255.0) + 0.5));
        if (bits == 16u) return uvec4(b.rgb & 0xF8u, b.a >= 128u ? 128u : 0u);
        return bits == 24u ? uvec4(b.rgb, 128u) : b;
    }
    uint v = gs_read(uCa[k].x, uCa[k].y, uCa[k].z, (uCa[k].w & 0xFFFFu) + uint(x), (uCa[k].w >> 16) + uint(r) / uMode.z);
    if (bits == 16u) return uvec4((v & 31u) << 3, ((v >> 5) & 31u) << 3, ((v >> 10) & 31u) << 3, (v & 0x8000u) != 0u ? 128u : 0u);
    if (bits == 24u) return uvec4(unpack32(v).rgb, 128u);
    return unpack32(v);
}
void main() {
    int S = uOut.x, X = int(gl_FragCoord.x), Y = int(gl_FragCoord.y), r = Y / S, x = X / S - uOut.y;
    ivec2 f = ivec2(X - (X / S) * S, Y - r * S);
    int ax = x + uMain.x, ar = r + uMain.y;
    uint pm = uMode.x;
    bool en1 = (pm & 1u) != 0u, en2 = (pm & 2u) != 0u, mmod = (pm & 32u) != 0u, slbg = (pm & 128u) != 0u, inn;
    uvec3 base = x < 0 || x >= uMain.z ? uvec3(0u) : unpack32(uMode.y).rgb, o;
    if (en2 && !slbg) { uvec4 p = cpix(1, ax - uCb[1].x, ar - uCb[1].y, f, inn); if (inn) base = p.rgb; }
    o = base;
    if (en1) {
        uvec4 p = cpix(0, ax - uCb[0].x, ar - uCb[0].y, f, inn);
        if (inn) { uint a = mmod ? (pm >> 8) & 255u : min(p.a * 2u, 255u); o = (p.rgb * a + base * (255u - a) + 127u) / 255u; }
    }
    oCol = vec4(vec3(o) / 255.0, 1.0);
}
