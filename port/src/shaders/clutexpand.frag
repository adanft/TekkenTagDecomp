// A CLUT row for the draws (pal_row) from the buffer: gs_core.c's clut_read through TEXA.
layout(location = 0) out uvec4 oCol;
void main() {
    uint i = uint(gl_FragCoord.x), cpsm = uEx.x, e = uEx.z == 256u ? i : uEx.y * 16u + i;
    if (i >= uEx.z) { oCol = uvec4(0u); return; }
    if (cpsm == 0u || cpsm == 1u) { e &= 255u; oCol = unpack32(half_(e) | (half_(e + 256u) << 16)); return; }
    oCol = expandc(half_(e & 511u), 16u, uEx.w & 255u, (uEx.w >> 8) & 255u, ((uEx.w >> 16) & 1u) != 0u);
}
