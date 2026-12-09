// The texture cache: a texture's texels into its rectangle of the cache, as draw.frag's texel() reads them from GS
// memory (CLUT row or TEXA applied).
SLOT(U_PAL) uniform usampler2D uPal;
layout(location = 0) out uvec4 oTex;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) - uTo;
    uint tpsm = (uTd.x >> 20) & 63u, bits = psm_bits(tpsm);
    uint c = gs_read(uTd.x & 0x3FFFu, (uTd.x >> 14) & 63u, tpsm, (uTd.w & 0xFFFFu) + uint(p.x), (uTd.w >> 16) + uint(p.y));
    oTex = bits <= 8u ? texelFetch(uPal, ivec2(int(c), int(uTd.y)), 0) : expandc(c, bits, uTd.z & 255u, (uTd.z >> 8) & 255u, (uTd.z & 0x10000u) != 0u);
}
