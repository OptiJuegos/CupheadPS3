#version 450
// TextMesh Pro's distance-field text (TMPro/Distance Field, UNDERLAY_ON too), from the game's own pixel
// program: d, the distance outside the glyph's edge in pixels ((bias - the atlas's alpha) * scale); the
// face (the glyph's colour) under the outline by saturate(d + outline / 2) * sqrt(min(outline, 1)), both
// faded out past the edge by 1 - saturate((d - outline / 2 + softness / 2) / (1 + softness)); the underlay
// (shadow: the atlas at an offset, its own scale and bias) under them outside the outline. Premultiplied.
// The values per run of glyphs (Effects.TmpParams); no branches.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec4 v_blend;
layout(set = 0, binding = 0) uniform sampler2D g_tex;
layout(push_constant) uniform Fx {
    layout(offset = 16) vec4 p0; // scale, bias, outline width, softness (times the scale)
    vec4 p1;                     // the outline's rgb (r * 65536 + g * 256 + b), its alpha; the underlay's uv offset
    vec4 p2;                     // the underlay's scale, bias, rgb (as the outline's), alpha (0: none)
} F;
layout(location = 0) out vec4 o_color;
vec3 rgb24(float v) {
    float r = floor(v * (1.0 / 65536.0));
    float g = floor((v - r * 65536.0) * (1.0 / 256.0));
    return vec3(r, g, v - r * 65536.0 - g * 256.0) * (1.0 / 255.0);
}
void main() {
    vec4 c = v_color * v_blend;   // the vertex colour times the renderer's (_FaceColor's rgb in it)
    float outline = F.p0.z, soft = F.p0.w;
    float d = (F.p0.y - texture(g_tex, v_uv).a) * F.p0.x;
    float ola = F.p1.y * c.a;
    vec4 col = mix(vec4(c.rgb * c.a, c.a), vec4(rgb24(F.p1.x) * ola, ola), clamp(d + outline * 0.5, 0.0, 1.0) * sqrt(min(outline, 1.0)));
    col *= 1.0 - clamp((d - outline * 0.5 + soft * 0.5) / (1.0 + soft), 0.0, 1.0);
    float ua = F.p2.w * c.a;
    float u = clamp(texture(g_tex, v_uv + F.p1.zw).a * F.p2.x - F.p2.y, 0.0, 1.0) * clamp(d - outline * 0.5, 0.0, 1.0);
    o_color = col + vec4(rgb24(F.p2.z) * ua, ua) * (u * (1.0 - col.a));
}
