// Load: a target's pixels from GS memory (the mirror).
layout(location = 0) out vec4 oCol;
void main() {
    ivec2 q = ivec2(gl_FragCoord.xy) / uSM.x - ivec2(uSM.y, 0);
    if (q.x < 0 || q.x >= int(max(uBuf.y, 1u)) * 64) { oCol = vec4(0.0); gl_FragDepth = 0.0; return; }
    uvec2 p = uvec2(q);
    uint v = gs_read(uBuf.x, uBuf.y, uBuf.z, p.x, p.y), bits = psm_bits(uBuf.z);
    if (uBuf.w != 0u) { gl_FragDepth = float(v) * exp2(-float(uBuf.w)); oCol = vec4(0.0); return; }
    uvec4 c = bits == 16u ? uvec4((v & 31u) << 3, ((v >> 5) & 31u) << 3, ((v >> 10) & 31u) << 3, (v & 0x8000u) != 0u ? 128u : 0u)
                          : unpack32(bits == 24u ? v & 0xFFFFFFu : v);
    oCol = vec4(vec3(c.rgb) / 255.0, float(c.a) / 128.0);
    gl_FragDepth = gl_FragCoord.z;
}
