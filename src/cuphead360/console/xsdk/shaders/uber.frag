#version 450
// Hidden/Post FX/Uber Shader pass 0 with BLOOM and DEPTH_OF_FIELD (the
// game's gamma-space program): the source to linear; depth of field
// (p0.z) mixes in the bokeh image (set 2, p2.zw: its texel size) by its
// alpha and the CoC's fade over two to four source texels (p1.z: the one
// CoC value, p1.y: _MaxCoC, p0.x: the source's texel height); bloom
// (p0.y) adds a 3x3 tent of the bloom image (set 1, p2.xy: its texel size,
// p1.x: _SampleScale) times the intensity (p0.w) / 16; clamped, back to
// gamma, alpha 1. Both images are half floats, which the console samples
// unfiltered, so each tap filters by hand; both are always sampled (a
// branch around them would run both arms anyway). Drawn replacing the
// target.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(set = 1, binding = 0) uniform sampler2D g_bloom;
layout(set = 2, binding = 0) uniform sampler2D g_dof;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // texel height, bloom on, dof on, intensity
    vec4 p1;                     // sample scale, _MaxCoC, CoC (0..1)
    vec4 p2;                     // bloom texel size, dof texel size
} F;
layout(location = 0) out vec4 o_color;
vec3 bloom(vec2 uv, vec2 t) {
    vec2 p = uv / t - 0.5;
    vec2 f = fract(p);
    vec2 b = (floor(p) + 0.5) * t;
    vec3 lo = mix(texture(g_bloom, b).rgb, texture(g_bloom, b + vec2(t.x, 0.0)).rgb, f.x);
    vec3 hi = mix(texture(g_bloom, b + vec2(0.0, t.y)).rgb, texture(g_bloom, b + t).rgb, f.x);
    return mix(lo, hi, f.y);
}
vec4 dof(vec2 uv, vec2 t) {
    vec2 p = uv / t - 0.5;
    vec2 f = fract(p);
    vec2 b = (floor(p) + 0.5) * t;
    vec4 lo = mix(texture(g_dof, b), texture(g_dof, b + vec2(t.x, 0.0)), f.x);
    vec4 hi = mix(texture(g_dof, b + vec2(0.0, t.y)), texture(g_dof, b + t), f.x);
    return mix(lo, hi, f.y);
}
void main() {
    vec3 c = texture(g_tex, v_uv).rgb;
    c = c * (c * (c * 0.305306 + 0.682171) + 0.012523);
    // Depth of field.
    vec4 d = dof(v_uv, F.p2.zw);
    float coc = (F.p1.z - 0.5) * 2.0 * F.p1.y;
    float k = clamp((coc - (F.p0.x + F.p0.x)) / (F.p0.x + F.p0.x), 0.0, 1.0);
    k = k * k * (3.0 - 2.0 * k);
    c = mix(c, d.rgb, (k + d.a - k * d.a) * F.p0.z);
    // Bloom.
    vec2 t = F.p2.xy;
    vec4 o = vec4(t, t) * vec4(1.0, 1.0, -1.0, 0.0) * F.p1.x;
    vec3 s = bloom(v_uv - o.xy, t);
    s += bloom(v_uv - o.wy, t) * 2.0;
    s += bloom(v_uv - o.zy, t);
    s += bloom(v_uv + o.zw, t) * 2.0;
    s += bloom(v_uv, t) * 4.0;
    s += bloom(v_uv + o.xw, t) * 2.0;
    s += bloom(v_uv + o.zy, t);
    s += bloom(v_uv + o.wy, t) * 2.0;
    s += bloom(v_uv + o.xy, t);
    c = clamp(c + s * (F.p0.w * F.p0.y * 0.0625), 0.0, 1.0);
    o_color = vec4(max(1.055 * pow(c, vec3(0.416667)) - 0.055, 0.0), 1.0);
}
