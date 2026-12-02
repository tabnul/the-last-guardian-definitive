#version 460
// RT path trace, light list from the picture: the frame is cut into 32 x 16 cells; per cell the glowing pixels (flames, lit windows, runes:
// bright and coloured, so sunlit stone does not count) become one light at their middle, with the power of their area.
// Target 64 x 16: texel (2c, r) = position (view, xyz) + glow weight (w), texel (2c + 1, r) = power (rgb) + pixel count (w)
layout(binding = 0) uniform sampler2D depth_tex;
layout(binding = 3) uniform sampler2D color_tex;
layout(push_constant) uniform P {
    vec4 gi;
    vec4 fit;   // x: A, y: B, z: y flip
    vec4 misc;
    vec4 lens;  // x: fx, y: fy
    vec4 pt;    // y: glow threshold (brightest channel)
    vec4 pt2;
    vec4 pt3;
    vec4 pt4;
    // pc.pt.x is replaced by the colour threshold (saturation) for this pass
} pc;
layout(location = 0) out vec4 o;
void main() {
    const ivec2 t = ivec2(gl_FragCoord.xy);
    const int cx = t.x >> 1, cy = t.y;
    const bool power = (t.x & 1) == 1;
    const ivec2 size = textureSize(color_tex, 0), dsize = textureSize(depth_tex, 0);
    const ivec2 c0 = ivec2(cx * size.x / 32, cy * size.y / 16), c1 = ivec2((cx + 1) * size.x / 32, (cy + 1) * size.y / 16);
    const int sx = max((c1.x - c0.x) / 30, 1), sy = max((c1.y - c0.y) / 30, 1);
    vec3 ps = vec3(0.0), cs = vec3(0.0);
    float ws = 0.0, n = 0.0;
    for (int y = c0.y; y < c1.y; y += sy) {
        for (int x = c0.x; x < c1.x; x += sx) {
            const vec3 c = texelFetch(color_tex, ivec2(x, y), 0).rgb;
            const float hi = max(c.r, max(c.g, c.b)), lo = min(c.r, min(c.g, c.b));
            const float sat = hi > 1e-4 ? (hi - lo) / hi : 0.0;
            const float g = smoothstep(pc.pt.y, pc.pt.y + 0.15, hi) * smoothstep(pc.pt.x, pc.pt.x + 0.2, sat);
            if (g <= 0.0) {
                continue;
            }
            const vec2 uv = (vec2(x, y) + 0.5) / vec2(size);
            const float d = texelFetch(depth_tex, ivec2(uv * vec2(dsize)), 0).r;
            const float w = pc.fit.y / (d - pc.fit.x);
            if (!(w > 0.0 && w < 1e6 && d > 0.0 && d < 1.0)) {
                continue;
            }
            vec2 ndc = uv * 2.0 - 1.0;
            ndc.y *= pc.fit.z;
            const vec3 v = vec3(ndc.x * w / pc.lens.x, ndc.y * w / pc.lens.y, w);
            // the surface area this sample stands for (view units squared)
            const float area = 4.0 * w * w / (pc.lens.x * pc.lens.y * float(size.x) * float(size.y)) * float(sx * sy);
            ps += v * g;
            ws += g;
            cs += c * (g * area);
            n += 1.0;
        }
    }
    o = power ? vec4(cs, n) : vec4(ws > 0.0 ? ps / ws : vec3(0.0), ws);
}
