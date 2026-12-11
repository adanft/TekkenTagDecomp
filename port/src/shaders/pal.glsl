// A CLUT row's entry c (pal_entry): rows made on the GPU (row | 0x8000, gs_hw.c pal_key) are in uPal, those made on
// the CPU in uPalBuf, four entries (RGBA8, R in the low byte) to a texel: written into mapped memory, they need no
// copy command between draws (a Vulkan render pass ends at each copy).
SLOT(U_PAL) uniform usampler2D uPal;
SLOT(U_PALBUF) uniform usamplerBuffer uPalBuf;
uvec4 pal_entry(uint row, uint c) {
    if ((row & 0x8000u) != 0u) return texelFetch(uPal, ivec2(int(c), int(row & 0x7FFFu)), 0);
    uint w = texelFetch(uPalBuf, int((row * 256u + c) >> 2))[c & 3u];
    return uvec4(w & 255u, (w >> 8) & 255u, (w >> 16) & 255u, w >> 24);
}
