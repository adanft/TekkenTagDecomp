// Staged copy into the mirror (only some bytes of the words: the colour mask).
SLOT(U_STAGE) uniform usampler2D uStage;
layout(location = 0) out uvec4 oWord;
void main() { oWord = texelFetch(uStage, ivec2(gl_FragCoord.xy), 0); }
