#version 450
// Hidden/Post FX/Bloom passes 1 and 2 (PostProcessing v1's downsamples),
// from the game's own programs: four filtered taps at the source texel's
// corners (p0.xy: its texel size), averaged, or with p0.z (pass 1 under
// ANTI_FLICKER) weighted 1 / (brightness + 1) (Karis). The source is half
// floats, which the console samples unfiltered, so each tap filters by
// hand. Drawn into a half-float target replacing it, alpha 0.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // texel size, Karis
    vec4 p1;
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
float w(vec3 c) { return 1.0 / (max(c.r, max(c.g, c.b)) + 1.0); }
void main() {
    vec2 t = F.p0.xy;
    vec3 s1 = bilin(v_uv - t, t);
    vec3 s2 = bilin(v_uv + vec2(t.x, -t.y), t);
    vec3 s3 = bilin(v_uv + vec2(-t.x, t.y), t);
    vec3 s4 = bilin(v_uv + t, t);
    vec3 avg = (s1 + s2 + s3 + s4) * 0.25;
    float w1 = w(s1), w2 = w(s2), w3 = w(s3), w4 = w(s4);
    vec3 karis = (s1 * w1 + s2 * w2 + s3 * w3 + s4 * w4) / (w1 + w2 + w3 + w4);
    o_color = vec4(mix(avg, karis, step(0.5, F.p0.z)), 0.0);
}
