#version 450
// Hidden/Post FX/Bloom pass 3 (PostProcessing v1's upsample), from the
// game's own programs: a 3x3 tent of the smaller level (p0.xy: its texel
// size, p0.z: _SampleScale) over _BaseTex (set 1, p1.xy: its texel size).
// Both are half floats, which the console samples unfiltered, so each tap
// filters by hand. Drawn into a half-float target replacing it, alpha 0.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(set = 1, binding = 0) uniform sampler2D g_base;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // texel size, sample scale
    vec4 p1;                     // base texel size
    vec4 p2;
} F;
layout(location = 0) out vec4 o_color;
vec3 bilin(vec2 uv, vec2 t) {
    vec2 p = uv / t - 0.5;
    vec2 f = fract(p);
    vec2 b = (floor(p) + 0.5) * t;
    vec3 lo = mix(texture(g_tex, b).rgb, texture(g_tex, b + vec2(t.x, 0.0)).rgb, f.x);
    vec3 hi = mix(texture(g_tex, b + vec2(0.0, t.y)).rgb, texture(g_tex, b + t).rgb, f.x);
    return mix(lo, hi, f.y);
}
vec3 bilinBase(vec2 uv, vec2 t) {
    vec2 p = uv / t - 0.5;
    vec2 f = fract(p);
    vec2 b = (floor(p) + 0.5) * t;
    vec3 lo = mix(texture(g_base, b).rgb, texture(g_base, b + vec2(t.x, 0.0)).rgb, f.x);
    vec3 hi = mix(texture(g_base, b + vec2(0.0, t.y)).rgb, texture(g_base, b + t).rgb, f.x);
    return mix(lo, hi, f.y);
}
void main() {
    vec2 t = F.p0.xy;
    vec4 d = vec4(t, t) * vec4(1.0, 1.0, -1.0, 0.0) * F.p0.z;
    vec3 s = bilin(v_uv - d.xy, t);
    s += bilin(v_uv - d.wy, t) * 2.0;
    s += bilin(v_uv - d.zy, t);
    s += bilin(v_uv + d.zw, t) * 2.0;
    s += bilin(v_uv, t) * 4.0;
    s += bilin(v_uv + d.xw, t) * 2.0;
    s += bilin(v_uv + d.zy, t);
    s += bilin(v_uv + d.wy, t) * 2.0;
    s += bilin(v_uv + d.xy, t);
    o_color = vec4(s * (1.0 / 16.0) + bilinBase(v_uv, F.p1.xy), 0.0);
}
