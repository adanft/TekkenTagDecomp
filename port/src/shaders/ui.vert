// The settings overlay (ImGui): window pixels to the window's normalised coordinates; texture and colour on.
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aCol;
LOC(0) out vec2 vUv;
LOC(1) out vec4 vCol;
void main() {
    vec2 p = aPos / vec2(uScreen) * 2.0 - 1.0;
    if (uFlip != 0) p.y = -p.y; // GL's window counts rows from the bottom
    gl_Position = vec4(p, 0.0, 1.0);
    vUv = aUv;
    vCol = aCol;
    GPU_VERTEX_FIXUP();
}
