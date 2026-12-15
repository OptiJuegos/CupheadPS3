#version 450
// Cuphead/Sprites/MultiplyBlend, from the game's own program: the texel times the colour, faded to white
// by its alpha; the pass multiplies the target by it (Blend Zero SrcColor, alpha too).
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(location = 0) out vec4 o_color;
void main() {
    vec4 c = texture(g_tex, v_uv) * v_color * v_blend;
    o_color = vec4(vec3(1.0) + c.a * (c.rgb - vec3(1.0)), c.a);
}
