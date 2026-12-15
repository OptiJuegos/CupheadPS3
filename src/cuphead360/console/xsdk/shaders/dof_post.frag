#version 450
// Hidden/Post FX/Depth Of Field pass 7 (PostProcessing v1's postfilter),
// from the game's own programs: four filtered taps half a texel off on the
// diagonals (p0.xy: the source's texel size), averaged. The source is half
// floats, which the console samples unfiltered, so each tap filters by
// hand. Drawn into a half-float target replacing it.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // texel size
    vec4 p1;
    vec4 p2;
} F;
layout(location = 0) out vec4 o_color;
vec4 bilin(vec2 uv, vec2 t) {
    vec2 p = uv / t - 0.5;
    vec2 f = fract(p);
    vec2 b = (floor(p) + 0.5) * t;
    vec4 lo = mix(texture(g_tex, b), texture(g_tex, b + vec2(t.x, 0.0)), f.x);
    vec4 hi = mix(texture(g_tex, b + vec2(0.0, t.y)), texture(g_tex, b + t), f.x);
    return mix(lo, hi, f.y);
}
void main() {
    vec2 t = F.p0.xy;
    vec2 h = t * 0.5;
    o_color = (bilin(v_uv - h, t) + bilin(v_uv + vec2(h.x, -h.y), t)
             + bilin(v_uv + vec2(-h.x, h.y), t) + bilin(v_uv + h, t)) * 0.25;
}
