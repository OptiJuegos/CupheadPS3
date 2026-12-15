#version 450
// Cuphead/SpriteBlendDynamic/ScreenIgnoreColor (Esther Winchester's cactus flash), from the game's own
// program: a texel whose hue, saturation and value point within a threshold of one of three reference
// colours' (Hocevar's rgb2hsv, normalised), or with _IncludeBlacks one darker than _BlackThreshold in all
// three channels, is drawn as it is; the rest screened with the colour by _Amount, alpha the texel's times
// the colour's. A grey texel has no hue (0/0 in the game's program: no reference matches it). No branches
// (any branch turns xost's optimiser off) and no division by 0 on either side of a select.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // the first two references' unit HSV x and y
    vec4 p1;                     // xy the third's; zw the first two thresholds
    vec4 p2;                     // x the third threshold, y the black threshold (negative: off), z _Amount
} F;
layout(location = 0) out vec4 o_color;
vec3 unit_ref(vec2 xy) { return vec3(xy, sqrt(max(0.0, 1.0 - dot(xy, xy)))); }
void main() {
    vec4 t = texture(g_tex, v_uv);
    vec4 c = v_color * v_blend;
    vec4 p = mix(vec4(t.b, t.g, -1.0, 2.0 / 3.0), vec4(t.g, t.b, 0.0, -1.0 / 3.0), step(t.b, t.g));
    vec4 q = mix(vec4(p.x, p.y, p.w, t.r), vec4(t.r, p.y, p.z, p.x), step(p.x, t.r));
    float d = q.x - min(q.w, q.y);
    vec3 h = vec3(abs(q.z + (q.w - q.y) / (6.0 * max(d, 1e-6))), d / max(q.x, 1e-6), q.x);
    vec3 n = h * inversesqrt(max(dot(h, h), 1e-12));
    float hue = max(max(1.0 - step(dot(n, unit_ref(F.p0.xy)), F.p1.z), 1.0 - step(dot(n, unit_ref(F.p0.zw)), F.p1.w)),
                    1.0 - step(dot(n, unit_ref(F.p1.xy)), F.p2.x));
    float keep = max(hue * step(1e-6, d), 1.0 - step(F.p2.y, max(max(t.r, t.g), t.b)));
    vec3 s = vec3(1.0) - (vec3(1.0) - c.rgb) * (vec3(1.0) - t.rgb);
    float a = t.a * c.a;
    vec4 screened = vec4(mix(t.rgb, s, F.p2.z) * a, a);
    o_color = mix(screened, vec4(t.rgb * t.a, t.a), keep);
}
