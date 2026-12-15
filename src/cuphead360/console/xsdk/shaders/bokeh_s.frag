#version 450
// Hidden/Post FX/Depth Of Field pass 3 (PostProcessing v1's bokeh filter,
// small kernel: the centre and rings of 5 and 10 points), from the game's
// own programs: each tap (offset scaled by _MaxCoC, p0.z, and x by
// _RcpAspect, p0.w) counts for the background where its CoC (alpha) covers
// the distance, and for the foreground where its near CoC does; the
// foreground's share over the background is its coverage times pi / 16.
// The source (p0.xy: its texel size) is half floats, which the console
// samples unfiltered, so each tap filters by hand.
// Every ring steps by 2 pi / 5, so a hardware loop of n (5, an int the host
// pushes, as for the medium kernel) takes one point of the inner ring and
// two of the outer each pass, all turned by 2 pi / 5 for the next: the
// game's 16 points (its table), summed in another order. Drawn into a
// half-float target replacing it.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // texel size, _MaxCoC, _RcpAspect
    int n;                       // the passes: 5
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
// A tap at kernel point k: its weights into bg (background) and fg (foreground).
#define TAP(K) { \
    vec2 o = (K) * F.p0.z; \
    float d = sqrt(dot(o, o)); \
    vec4 s = bilin(v_uv + vec2(o.x * F.p0.w, o.y), t); \
    float bw = clamp((max(min(c.a, s.a), 0.0) - d + m) / m, 0.0, 1.0); \
    float fw = clamp((-s.a - d + m) / m, 0.0, 1.0) * step(t.y, -s.a); \
    bg += vec4(s.rgb, 1.0) * bw; \
    fg += vec4(s.rgb, 1.0) * fw; }
#define TURN(V) V = vec2(V.x * r.x - V.y * r.y, V.x * r.y + V.y * r.x);
void main() {
    vec2 t = F.p0.xy;
    float m = t.y + t.y;
    vec4 c = texture(g_tex, v_uv);
    vec4 bg = vec4(0.0), fg = vec4(0.0);
    vec2 ctr = vec2(0.0);
    TAP(ctr)
    // The rings' first points (the game's table): 0.545455 at 0; 1 at 0 and at 2 pi / 10.
    vec2 a = vec2(0.545455, 0.0), b0 = vec2(1.0, 0.0), b1 = vec2(0.809017, 0.587785);
    const vec2 r = vec2(0.309017, 0.951057);   // cos and sin of 2 pi / 5
    for (int i = 0; i < F.n; i += 1) {
        TAP(a)
        TAP(b0)
        TAP(b1)
        TURN(a)
        TURN(b0)
        TURN(b1)
    }
    vec3 bc = bg.rgb / (bg.a + step(bg.a, 0.0));
    vec3 fc = fg.rgb / (fg.a + step(fg.a, 0.0));
    float al = min(fg.a * 0.196350, 1.0);
    o_color = vec4(mix(bc, fc, al), al);
}
