// GS memory in the shader: the mirror (one GS word per RGBA8UI texel) and the page tables; gs_read() is
// gs_core.c's vram_loc + vloc_read. Shared by every program that reads GS memory.
SLOT(U_VRAM) uniform usampler2D uVram;
SLOT(U_TAB) uniform usampler2D uTab;
uint vword(uint w) {
    uvec4 b = texelFetch(uVram, ivec2(int(w & 1023u), int((w >> 10) & 1023u)), 0);
    return b.r | (b.g << 8) | (b.b << 16) | (b.a << 24);
}
uint tab(uint row, uint x, uint y) { return texelFetch(uTab, ivec2(int(x), int(row + y)), 0).r; }
uint psm_bits(uint psm) {
    if ((psm & 0x30u) == 0x30u) psm &= 0x0Fu;
    if (psm == 0x01u) return 24u;
    if (psm == 0x02u || psm == 0x0Au) return 16u;
    if (psm == 0x13u || psm == 0x1Bu) return 8u;
    if (psm == 0x14u || psm == 0x24u || psm == 0x2Cu) return 4u;
    return 32u;
}
uint gs_read(uint bp, uint bw, uint psm, uint x, uint y) {
    uint zx = 0u;
    if (bw == 0u) bw = 1u;
    if ((psm & 0x30u) == 0x30u) { zx = 0x18u; psm &= 0x0Fu; }
    x &= 0x7FFu; y &= 0x7FFu;
    if (psm == 0x02u || psm == 0x0Au) {
        uint a = ((bp + (y >> 6) * 32u * bw + (x >> 6) * 32u) << 7) + (tab(psm == 0x0Au ? 96u : 32u, x & 63u, y & 63u) ^ (zx << 7));
        return (vword((a >> 1) & 0xFFFFFu) >> ((a & 1u) * 16u)) & 0xFFFFu;
    }
    if (psm == 0x13u) {
        uint a = ((bp + (y >> 6) * 32u * (bw >> 1) + (x >> 7) * 32u) << 8) + tab(160u, x & 127u, y & 63u);
        return (vword((a >> 2) & 0xFFFFFu) >> ((a & 3u) * 8u)) & 0xFFu;
    }
    if (psm == 0x14u) {
        uint a = ((bp + (y >> 7) * 32u * (bw >> 1) + (x >> 7) * 32u) << 9) + tab(224u, x & 127u, y & 127u);
        return (vword((a >> 3) & 0xFFFFFu) >> ((a & 7u) * 4u)) & 0xFu;
    }
    uint w = vword((((bp + (y >> 5) * 32u * bw + (x >> 6) * 32u) << 6) + (tab(0u, x & 63u, y & 31u) ^ (zx << 6))) & 0xFFFFFu);
    if (psm == 0x01u) return w & 0xFFFFFFu;
    if (psm == 0x1Bu) return w >> 24;
    if (psm == 0x24u) return (w >> 24) & 15u;
    if (psm == 0x2Cu) return w >> 28;
    return w;
}
uvec4 unpack32(uint c) { return uvec4(c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, c >> 24); }
// gs_core.c's expand(): a stored colour of 32, 24 or 16 bits with TEXA's alpha
uvec4 expandc(uint c, uint bits, uint ta0, uint ta1, bool aem) {
    if (bits == 32u) return unpack32(c);
    if (bits == 24u) { c &= 0xFFFFFFu; return uvec4(unpack32(c).rgb, (aem && c == 0u) ? 0u : ta0); }
    uint a = (c & 0x8000u) != 0u ? ta1 : ((aem && (c & 0x7FFFu) == 0u) ? 0u : ta0);
    return uvec4((c & 31u) << 3, ((c >> 5) & 31u) << 3, ((c >> 10) & 31u) << 3, a);
}
