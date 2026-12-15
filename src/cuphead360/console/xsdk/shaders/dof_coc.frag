#version 450
// Hidden/Post FX/Depth Of Field pass 0 (PostProcessing v1's CoC), from the
// game's own programs: the circle of confusion from the camera's depth
// texture, which holds the far plane everywhere (nothing the game draws
// writes depth), so the managed side works out its one value (p0.x, 0.5 at
// none). Drawn replacing the target.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // CoC (0..1)
    vec4 p1;
    vec4 p2;
} F;
layout(location = 0) out vec4 o_color;
void main() {
    o_color = vec4(F.p0.x);
}
