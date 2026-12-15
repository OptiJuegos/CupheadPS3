#version 450
// Hidden/Post FX/Depth Of Field pass 2 (PostProcessing v1's prefilter, the
// gamma-space program), from the game's own programs: the four source
// texels under the half-size texel, each weighted |CoC| / (brightness + 1),
// the CoC the one of largest size (far wins a tie), the colour faded in
// over the first two texels of CoC, to linear; alpha the CoC in texels
// (p0.z: _MaxCoC; p0.xy: the source's texel size). The source is
// eight-bit, the CoC texture (set 1) half floats. Drawn into a half-float
// target replacing it.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(set = 1, binding = 0) uniform sampler2D g_coc;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // texel size, _MaxCoC
    vec4 p1;
    vec4 p2;
} F;
layout(location = 0) out vec4 o_color;
void main() {
    vec2 t = F.p0.xy;
    vec2 b = (floor(v_uv / t - 0.5) + 0.5) * t;
    vec2 u0 = b, u1 = b + vec2(t.x, 0.0), u2 = b + vec2(0.0, t.y), u3 = b + t;
    vec3 c0 = texture(g_tex, u0).rgb, c1 = texture(g_tex, u1).rgb;
    vec3 c2 = texture(g_tex, u2).rgb, c3 = texture(g_tex, u3).rgb;
    vec4 coc = vec4(texture(g_coc, u0).r, texture(g_coc, u1).r,
                    texture(g_coc, u2).r, texture(g_coc, u3).r) * 2.0 - 1.0;
    vec4 mx = vec4(max(c0.r, max(c0.g, c0.b)), max(c1.r, max(c1.g, c1.b)),
                   max(c2.r, max(c2.g, c2.b)), max(c3.r, max(c3.g, c3.b)));
    vec4 w = abs(coc) / (mx + 1.0);
    vec3 avg = (c0 * w.x + c1 * w.y + c2 * w.z + c3 * w.w) / max(w.x + w.y + w.z + w.w, 1e-5);
    float lo = min(min(coc.x, coc.y), min(coc.z, coc.w));
    float hi = max(max(coc.x, coc.y), max(coc.z, coc.w));
    float c = mix(lo, hi, step(-lo, hi)) * F.p0.z;
    float s = clamp(abs(c) / (t.y + t.y), 0.0, 1.0);
    avg *= s * s * (3.0 - 2.0 * s);
    avg = avg * (avg * (avg * 0.305306 + 0.682171) + 0.012523);
    o_color = vec4(avg, c);
}
