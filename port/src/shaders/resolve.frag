// Resolve: a target's pixels into their GS words, drawn over the mirror's rows of the target's pages. The inverse
// page tables give the pixel of each word (32 bits) or half word (16 bits).
SLOT(U_SRC) uniform sampler2D uSrc;
SLOT(U_INV) uniform usampler2D uInv;
layout(location = 0) out uvec4 oWord;
uint inv(uint row, uint e) { return texelFetch(uInv, ivec2(int(e & 63u), int(row + (e >> 6))), 0).r; }
uint px32(ivec2 p, uint psm) {
    p = (p + ivec2(uSM.y, 0)) * uSM.x;
    if (uBuf.w != 0u) {
        float d = texelFetch(uSrc, p, 0).r;
        if (psm == 0x00u) return uint(min(d * 4294967296.0, 4294967295.0));
        if (psm == 0x01u) return uint(min(d * 16777216.0 + 0.5, 16777215.0));
        return uint(min(d * 65536.0 + 0.5, 65535.0));
    }
    vec4 f = texelFetch(uSrc, p, 0);
    uvec4 b = uvec4(uvec3(clamp(f.rgb, 0.0, 1.0) * 255.0 + 0.5), uint(clamp(f.a * 128.0, 0.0, 255.0) + 0.5));
    if (psm == 0x02u || psm == 0x0Au) return (b.r >> 3) | ((b.g >> 3) << 5) | ((b.b >> 3) << 10) | (b.a >= 128u ? 0x8000u : 0u);
    return b.r | (b.g << 8) | (b.b << 16) | (b.a << 24);
}
void main() {
    uint w = uint(gl_FragCoord.y) * 1024u + uint(gl_FragCoord.x);
    uint page = (w >> 11) - (uBuf.x >> 5), bw = max(uBuf.y, 1u);
    uint ppx = page % bw, ppy = page / bw, o = w & 2047u, psm = uBuf.z & 0x0Fu, zx = uBuf.w != 0u ? 0x18u : 0u, word;
    if (psm == 0x02u || psm == 0x0Au) {
        uint row = psm == 0x0Au ? 96u : 32u;
        uint e0 = inv(row, (o * 2u) ^ (zx << 7)), e1 = inv(row, (o * 2u + 1u) ^ (zx << 7));
        word = px32(ivec2(int(ppx * 64u + (e0 & 255u)), int(ppy * 64u + (e0 >> 8))), psm) |
               (px32(ivec2(int(ppx * 64u + (e1 & 255u)), int(ppy * 64u + (e1 >> 8))), psm) << 16);
    } else {
        uint e = inv(0u, o ^ (zx << 6));
        word = px32(ivec2(int(ppx * 64u + (e & 255u)), int(ppy * 32u + (e >> 8))), psm);
    }
    oWord = uvec4(word & 255u, (word >> 8) & 255u, (word >> 16) & 255u, word >> 24);
}
