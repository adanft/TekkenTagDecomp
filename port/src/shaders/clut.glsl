// The CLUT buffer on the GPU (CLUT loads from pages the GPU drew): a row of a 512-wide R16UI texture holds the
// whole buffer; the halves the CPU copy knows come as parameters, the others from the previous GPU row.
SLOT(U_CLUT) uniform usampler2D uClut;
uint half_(uint h) {
    if (uRow >= 0 && ((uUnk[h >> 7][(h >> 5) & 3u] >> (h & 31u)) & 1u) != 0u) return texelFetch(uClut, ivec2(int(h), uRow), 0).r;
    uint w = uCpu[h >> 3][(h >> 1) & 3u];
    return (h & 1u) != 0u ? w >> 16 : w & 0xFFFFu;
}
