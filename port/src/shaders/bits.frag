// Issue 11: the bits uploads wrote into pages the GPU drew, into the mirror with logic operations: pass 0 under
// AND clears those bits, pass 1 under OR sets the CPU copy's there.
SLOT(U_STAGE) uniform usampler2D uStage;
SLOT(U_BITS) uniform usampler2D uBits;
layout(location = 0) out uvec4 oWord;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    uvec4 m = texelFetch(uBits, p, 0);
    oWord = uPass == 0 ? ~m & 255u : texelFetch(uStage, p, 0) & m;
}
