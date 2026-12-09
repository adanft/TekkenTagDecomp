// A rectangle of a target for the passes: (x0, y0)-(x1, y1) in pixels of a uTarget-sized target.
void main() {
    int i = VERTEX_ID;
    vec2 p = vec2((i & 1) != 0 ? uRect.z : uRect.x, i >= 2 ? uRect.w : uRect.y);
    gl_Position = vec4(p / vec2(uTarget) * 2.0 - 1.0, 0.0, 1.0);
    GPU_VERTEX_FIXUP();
}
