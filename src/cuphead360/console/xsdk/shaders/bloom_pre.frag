#version 450
// Hidden/Post FX/Bloom pass 0 (PostProcessing v1's prefilter), from the
// game's own gamma-space programs: the source at the prefilter offset
// (p0.xy), with ANTI_FLICKER (p0.w) the median of it and its four
// neighbours (p2.xy: the source's texel size), capped at 65504, to linear,
// then the threshold's soft knee: _Curve (p1.xyz) and _Threshold (p0.z).
// _AutoExposure is the white texture (eye adaptation is off in both of the
// game's profiles). The source is eight-bit (filtered); drawn into a
// half-float target replacing it, alpha 0.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // offset (uv), threshold, anti-flicker
    vec4 p1;                     // _Curve
    vec4 p2;                     // texel size
} F;
layout(location = 0) out vec4 o_color;
vec3 tap(vec2 uv) { return min(texture(g_tex, uv).rgb, vec3(65504.0)); }
vec3 median(vec3 a, vec3 b, vec3 c) { return a + b + c - min(min(a, b), c) - max(max(a, b), c); }
void main() {
    vec2 uv = v_uv + F.p0.xy;
    vec2 t = F.p2.xy;
    vec3 s0 = tap(uv);
    // Both forms are computed; a branch would run both anyway on the console.
    vec3 af = median(median(s0, tap(uv - vec2(t.x, 0.0)), tap(uv + vec2(t.x, 0.0))),
                     tap(uv - vec2(0.0, t.y)), tap(uv + vec2(0.0, t.y)));
    vec3 m = mix(s0, af, step(0.5, F.p0.w));
    m = m * (m * (m * 0.305306 + 0.682171) + 0.012523);
    float br = max(m.r, max(m.g, m.b));
    float rq = clamp(br - F.p1.x, 0.0, F.p1.y);
    rq = F.p1.z * rq * rq;
    o_color = vec4(m * (max(rq, br - F.p0.z) / max(br, 1e-5)), 0.0);
}
