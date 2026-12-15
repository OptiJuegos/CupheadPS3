#version 450
// Sprites/KitchenBasementPlayer (the player in the Kitchen's basement), from the game's own program: the
// premultiplied texel times _ColorA by _AmountA, or times _ColorB by _AmountB, mixed by the shadow mask's
// red at the world position; alpha the texel's. The renderer and vertex colours are not the program's:
// the vertex colour carries the mask's uv (u and v from -0.5 to 1.5 in 16 bits, high byte first).
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(set = 1, binding = 0) uniform sampler2D g_mask;   // _MaskTex (hall_end_shadow_mask)
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // _ColorA, _AmountA
    vec4 p1;                     // _ColorB, _AmountB
    vec4 p2;
} F;
layout(location = 0) out vec4 o_color;
void main() {
    vec4 t = texture(g_tex, v_uv);
    vec2 mu = vec2(v_color.r * 65280.0 + v_color.g * 255.0, v_color.b * 65280.0 + v_color.a * 255.0) * (2.0 / 65535.0) - 0.5;
    float k = texture(g_mask, mu).r;
    vec3 pm = t.rgb * t.a;
    vec3 a = pm + F.p0.w * (pm * F.p0.rgb - pm);
    vec3 b = pm + F.p1.w * (pm * F.p1.rgb - pm);
    o_color = vec4(a + k * (b - a), t.a);
}
