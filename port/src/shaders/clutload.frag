// A CLUT load (gs_core.c's clut_fill) into a new row: the halves it writes from the mirror, the others kept.
layout(location = 0) out uvec4 oHalf;
void main() {
    uint h = uint(gl_FragCoord.x), cpsm = uLd.y, n = uLd.z & 0xFFFFu, csa = (uLd.z >> 16) & 31u, i = 512u;
    bool c32 = cpsm == 0u || cpsm == 1u;
    uint base = n == 256u ? 0u : (c32 ? (csa * 16u) & 255u : csa * 16u), e = c32 ? h & 255u : h;
    if (e >= base && e < base + n) i = e - base;
    if (i == 512u) { oHalf = uvec4(half_(h), 0u, 0u, 0u); return; }
    uint x, y, bw = 1u;
    if ((uLd.z >> 31) != 0u) { bw = uLd.w & 63u; x = ((uLd.w >> 6) & 63u) * 16u + i; y = (uLd.w >> 12) & 1023u; }
    else if (n == 256u) { uint k = (i & 0xE7u) | ((i & 8u) << 1) | ((i & 0x10u) >> 1); x = k & 15u; y = k >> 4; }
    else { x = i & 7u; y = i >> 3; }
    uint c = gs_read(uLd.x, bw, c32 ? 0u : cpsm, x, y);
    oHalf = uvec4(c32 && h >= 256u ? c >> 16 : c & 0xFFFFu, 0u, 0u, 0u);
}
