#version 460
// RT path trace, second pass: the traced light (noisy, maybe at a smaller size) is averaged over the neighbours on the same surface, then
//   replace mode: picture = surface colour (the game's own, before any light) x traced light x exposure; sky and glowing pixels keep the game's colour
//   add mode: picture x corner shade + surface colour x traced light
// Blend: result = src.rgb + picture * src.a
layout(binding = 0) uniform sampler2D depth_tex;
layout(binding = 3) uniform sampler2D light_tex;
layout(binding = 5) uniform sampler2D albedo_tex;
layout(binding = 6) uniform sampler2D meter_tex; // rt_meter.frag: r = the game's mean brightness, g = replace mode's at brightness 1
layout(push_constant) uniform P {
    vec4 gi;
    vec4 fit;   // x: A, y: B, w: check view
    vec4 misc;  // x: blur step (texels between taps), yz: 1 / extent, w: geometry present
    vec4 lens;  // z: auto brightness in replace mode (1 on), w: blur reach in pixels
    vec4 pt;
    vec4 pt2;   // x: debug view (2: surface colour, 3: light only)
    vec4 pt3;
    vec4 pt4;   // x: sky strength, y: exposure, z: mode (1 add, 2 replace), w: surface colour gain
} pc;
layout(location = 0) out vec4 o;
float W(ivec2 p) {
    const float d = texelFetch(depth_tex, p, 0).r;
    return pc.fit.y / (d - pc.fit.x);
}
vec3 View(vec2 frag, float w) {
    vec2 ndc = frag * pc.misc.yz * 2.0 - 1.0;
    ndc.y *= pc.fit.z;
    return vec3(ndc.x * w / pc.lens.x, ndc.y * w / pc.lens.y, w);
}
void main() {
    const vec2 scale = pc.misc.yz * vec2(textureSize(depth_tex, 0));
    const vec2 l_scale = pc.misc.yz * vec2(textureSize(light_tex, 0));
    const ivec2 here = ivec2(gl_FragCoord.xy * l_scale), top = textureSize(light_tex, 0) - 1;
    const ivec2 px = ivec2(gl_FragCoord.xy * scale);
    const float d = texelFetch(depth_tex, px, 0).r;
    const float w = pc.fit.y / (d - pc.fit.x);
    const bool depth_ok = w > 0.0 && w < 1e6 && d > 0.0 && d < 1.0 && pc.misc.w > 0.5;
    if (!depth_ok) { // sky: the game's own
        o = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    // the surface here (position + direction from the depth): neighbours count by how far they lie off this surface's plane, so the light is
    // averaged along walls and floors (also at a slant) but not across corners or onto things in front
    const vec3 v = View(gl_FragCoord.xy, w);
    const vec2 step = 1.0 / scale;
    const float wl = W(px - ivec2(1, 0)), wr = W(px + ivec2(1, 0)), wu = W(px - ivec2(0, 1)), wd = W(px + ivec2(0, 1));
    const vec3 dx = abs(wl - w) < abs(wr - w) ? v - View(gl_FragCoord.xy - vec2(step.x, 0.0), wl) : View(gl_FragCoord.xy + vec2(step.x, 0.0), wr) - v;
    const vec3 dy = abs(wu - w) < abs(wd - w) ? v - View(gl_FragCoord.xy - vec2(0.0, step.y), wu) : View(gl_FragCoord.xy + vec2(0.0, step.y), wd) - v;
    vec3 n = cross(dx, dy);
    const float nl = length(n);
    n = nl > 1e-20 ? n / nl : -normalize(v);
    const int reach = int(clamp(pc.lens.w, 0.0, 8.0)), stride = int(clamp(pc.misc.x, 1.0, 4.0));
    const float tol = 0.01 * w + 1e-3, spread = max(float(reach * stride), 1.0);
    vec4 sum = vec4(0.0);
    float weight = 0.0;
    for (int y = -reach; y <= reach; ++y) {
        for (int x = -reach; x <= reach; ++x) {
            const ivec2 q = clamp(here + ivec2(x, y) * stride, ivec2(0), top);
            const vec2 qf = (vec2(q) + 0.5) / l_scale;
            const float wq = W(ivec2(qf * scale));
            if (!(wq > 0.0 && wq < 1e6)) {
                continue;
            }
            const float off = abs(dot(View(qf, wq) - v, n));
            const float k = exp(-off / tol) * exp(-float(x * x + y * y) * float(stride * stride) / (spread * spread)) + 1e-6;
            sum += texelFetch(light_tex, q, 0) * k;
            weight += k;
        }
    }
    const vec4 f = weight > 0.0 ? sum / weight : texelFetch(light_tex, clamp(here, ivec2(0), top), 0);
    if (pc.pt2.x > 3.5) { // debug 4: the history check (green kept, red dropped), unblurred
        o = vec4(texelFetch(light_tex, clamp(here, ivec2(0), top), 0).rgb, 0.0);
        return;
    }
    if (texelFetch(light_tex, clamp(here, ivec2(0), top), 0).a < -0.05) { // debug: a lamp's spot
        o = vec4(1.0, 0.0, 0.0, 0.0);
        return;
    }
    const vec3 albedo = texelFetch(albedo_tex, ivec2(gl_FragCoord.xy * pc.misc.yz * vec2(textureSize(albedo_tex, 0))), 0).rgb * pc.pt4.w;
    if (pc.pt2.x > 2.5) {
        o = vec4(f.rgb * pc.pt4.y * 0.25, 0.0);
        return;
    }
    if (pc.pt2.x > 1.5) {
        o = vec4(albedo, 0.0);
        return;
    }
    if (pc.pt4.z > 1.5) {
        // replace: f.a = how much of the game's own colour stays (glowing surfaces: flames, lit windows, runes)
        // auto brightness (lens.z > 0): the same mean brightness as the game's own picture, times the brightness setting
        float k = pc.pt4.y;
        if (pc.lens.z > 0.5) {
            const vec4 m = texelFetch(meter_tex, ivec2(0), 0);
            k *= m.g > 1e-5 ? clamp(m.r / m.g, 0.1, 30.0) : 1.0;
        }
        o = vec4(albedo * f.rgb * k * (1.0 - f.a), f.a);
    } else {
        // add: the game's picture x corner shading (f.a) + surface colour x the traced light
        o = vec4(albedo * f.rgb * pc.pt4.y, f.a);
    }
}
