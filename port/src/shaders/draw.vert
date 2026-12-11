// The primitives' vertices: GS window coordinates (12.4) to the target's pixels, Z to depth, the attributes on.
layout(location = 0) in ivec2 aXY;
layout(location = 1) in uint aZ;
layout(location = 2) in uint aCol;
layout(location = 3) in uvec3 aSTQ;
layout(location = 4) in uint aFog;
layout(location = 5) in uint aState;
SLOT(U_STATES) uniform usamplerBuffer uStates;
LOC(0) noperspective out vec4 vCol;
LOC(1) flat out uint vColF;
LOC(2) noperspective out vec3 vTex;
LOC(3) noperspective out float vFog;
LOC(4) flat out uint vFogF;
// the primitive's state record, read once per vertex instead of once per pixel (draw.frag's s0 / s1 / s2)
LOC(5) flat out uvec4 vS0;
LOC(6) flat out uvec4 vS1;
LOC(7) flat out uvec4 vS2;
float ee_float(uint b) {
// EE floats: exponent 0 is zero, exponent 255 a number
    if ((b & 0x7F800000u) == 0u) return 0.0;
    if ((b & 0x7F800000u) == 0x7F800000u) b = (b & 0x80000000u) | 0x7F7FFFFFu;
    return uintBitsToFloat(b);
}
void main() {
    vS0 = texelFetch(uStates, int(aState) * 3);
    vS1 = texelFetch(uStates, int(aState) * 3 + 1);
    vS2 = texelFetch(uStates, int(aState) * 3 + 2);
    uint fl = vS0.x;
// the GS's pixel (x, y) at the centre of GL's pixel (x, y); scaled, at the centre of the first of its S x S pixels, so that the others sample inside it (a UV sprite never reaches the texel before its first: no seams)
    vec2 p = vec2(aXY) * 0.0625 + vec2(float(uMarg), 0.0) + 0.5 / float(uScale);
    float z = uZBits > 0 ? float(min(aZ, uZMax)) * exp2(float(1 - uZBits)) - 1.0 : 0.0;
    gl_Position = vec4(p * 2.0 / vec2(uSize) - 1.0, z, 1.0);
    vCol = vec4(float(aCol & 255u), float((aCol >> 8) & 255u), float((aCol >> 16) & 255u), float(aCol >> 24));
    vColF = aCol;
    vTex = (fl & 2u) != 0u ? vec3(float(int(aSTQ.x)), float(int(aSTQ.y)), 1.0) : vec3(ee_float(aSTQ.x), ee_float(aSTQ.y), ee_float(aSTQ.z));
    vFog = float(aFog);
    vFogF = aFog;
    GPU_VERTEX_FIXUP();
}
