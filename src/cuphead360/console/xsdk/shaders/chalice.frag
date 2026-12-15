#version 450
// Cuphead/Sprites/ChaliceRecolor (Ms. Chalice's costume, the Chalice fan's reward in the options' filters),
// from the game's own program: the texel's hue, saturation and value (Hocevar's rgb2hsv, no epsilon) and
// its rgb, each normalised, against two references; past _Threshold in both, the cream turns grey at the
// value plus a step, past _ThresholdShoes in both, the blue turns gold; that mixed in by _RecolorFactor,
// times the colour, premultiplied. A grey texel has no hue (0/0 in the game's program: no match). No
// branches (any branch turns xost's optimiser off) and no division by 0 on either side of a select.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // x _Threshold, y _ThresholdShoes, z _RecolorFactor
} F;
layout(location = 0) out vec4 o_color;
void main() {
    vec4 t = texture(g_tex, v_uv);
    vec4 p = mix(vec4(t.b, t.g, -1.0, 2.0 / 3.0), vec4(t.g, t.b, 0.0, -1.0 / 3.0), step(t.b, t.g));
    vec4 q = mix(vec4(p.x, p.y, p.w, t.r), vec4(t.r, p.y, p.z, p.x), step(p.x, t.r));
    float d = q.x - min(q.w, q.y);
    vec3 h = vec3(abs(q.z + (q.w - q.y) / (6.0 * max(d, 1e-6))), d / max(q.x, 1e-6), q.x);
    vec3 n = h * inversesqrt(max(dot(h, h), 1e-12));
    vec3 u = t.rgb * inversesqrt(max(dot(t.rgb, t.rgb), 1e-12));
    float ha = dot(n, vec3(0.136547, 0.343266, 0.929259)), hb = dot(n, vec3(0.496589, 0.321275, 0.806338));
    float hue = step(1e-6, d);
    float a = hue * (1.0 - step(ha, F.p0.x)) * (1.0 - step(dot(u, vec3(0.657745, 0.615761, 0.433832)), F.p0.x));
    float b = hue * (1.0 - step(hb, F.p0.y)) * (1.0 - step(dot(u, vec3(0.434995, 0.571293, 0.695991)), F.p0.y));
    float grey = q.x + mix(0.031373, 0.011765, 1.0 - step(hb, ha));
    vec3 gold = (q.x + 0.011765) * vec3(1.0, 0.823045, 0.164609);
    vec3 r = mix(mix(t.rgb, vec3(grey), a), gold, b);
    vec4 c = vec4(mix(t.rgb, r, F.p0.z), t.a) * v_color * v_blend;
    o_color = vec4(c.rgb * c.a, c.a);
}
