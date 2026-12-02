#version 460
// RT path trace, auto brightness for replace mode: one texel, the mean brightness of the game's own picture (r) and of what replace mode would put
// there at brightness 1 (g: surface colour x traced light), over the same pixels (sky and glowing pixels, which keep the game's colour, left out).
// The pipeline mixes it into the frames before (no jumps); the second pass scales the traced light by r / g.
layout(binding = 0) uniform sampler2D light_tex;
layout(binding = 3) uniform sampler2D color_tex;
layout(binding = 5) uniform sampler2D albedo_tex;
layout(push_constant) uniform P {
    vec4 gi;
    vec4 fit;
    vec4 misc;
    vec4 lens;
    vec4 pt;
    vec4 pt2;
    vec4 pt3;
    vec4 pt4; // w: surface colour gain
} pc;
layout(location = 0) out vec4 o;
float Luma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}
void main() {
    float game = 0.0, traced = 0.0, n = 0.0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 64; ++x) {
            const vec2 uv = (vec2(x, y) + 0.5) / vec2(64.0, 32.0);
            const vec4 l = texture(light_tex, uv);
            if (l.a > 0.5) {
                continue;
            }
            game += Luma(texture(color_tex, uv).rgb);
            traced += Luma(texture(albedo_tex, uv).rgb * pc.pt4.w * l.rgb);
            n += 1.0;
        }
    }
    o = n > 0.0 ? vec4(game / n, traced / n, n, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
}
