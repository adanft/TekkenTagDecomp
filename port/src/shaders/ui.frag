// The settings overlay (ImGui): its texture (font, images) times the vertex colour.
SLOT(U_UI) uniform sampler2D uUi;
LOC(0) in vec2 vUv;
LOC(1) in vec4 vCol;
layout(location = 0) out vec4 oCol;
void main() { oCol = vCol * texture(uUi, vUv); }
