#version 460
#extension GL_EXT_ray_query : require
// RT path trace v1 (12-02 night): per pixel the light that arrives from every kind of source, traced through the geometry the camera drew this frame.
// 1. Bounce + glowing surfaces: cosine rays over the surface's hemisphere; a ray that hits a surface that is on screen brings back that surface's colour
//    in the frame (sunlit stone, torch flames, lit windows, the blue marks, the lamps' pools of light). Bright (glowing) hits count `emit` times stronger.
//    A blocked ray brings nothing back, so the boy and Trico shade what lies behind them from every one of those sources.
// 2. The game's lamps (its own list, read at its lamp step): a shadow ray per lamp, a wider and softer falloff than the game's own.
// Output: rgb = incoming light (multiplies the picture: about the surface's colour times the light), a = the corner shading factor. Same space as rt_gi.frag.
layout(binding = 0) uniform sampler2D depth_tex;
layout(binding = 1) uniform accelerationStructureEXT tlas;
layout(binding = 3) uniform sampler2D color_tex;
struct Lamp {
    vec4 pos;   // xyz: view position (x right, y as clip y, z = w), w: reach (view units)
    vec4 col;   // rgb: colour times strength, w: 1 = spot
    vec4 dir;   // xyz: spot direction (view), w: cone cosine where the light ends
    vec4 extra; // x: cone cosine where it is full, yz: screen position 0..1 (debug), w: in front of the camera
};
layout(binding = 4, std140) uniform L {
    vec4 head; // x: lamp count, y: glowing-surface light strength, z: its shadow rays per pixel, w: nearest distance
    Lamp lamps[16];
    mat4 reproj; // this frame's view position -> the frame before's (from the game's camera matrices)
    vec4 rp;     // x: history there (1), y: how much of the history stays, z: light from a bounce hit that is not on screen,
                 // w: glowing-surface lights pulled this far toward the camera (a flame writes no depth: its light would sit on the wall behind it)
} lights;
// 3. glowing surfaces as lights (rt_glow.frag): 32 x 16 cells, texel (2c, r) = position (view) + weight, (2c + 1, r) = power
layout(binding = 5) uniform sampler2D glow_tex;
// 4. history: the light of the frames before (this pass's own result), and their view distance (rt_pdepth.frag)
layout(binding = 6) uniform sampler2D hist_tex;
layout(binding = 7) uniform sampler2D prev_depth_tex;
float Hash(uint x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return float(x) / 4294967296.0;
}
layout(push_constant) uniform P {
    vec4 gi;    // x: ray reach (view units), y: corner shading strength, z: rays per pixel, w: bias
    vec4 fit;   // x: A, y: B (z_clip = A * w + B), z: y flip, w: mode (0 normal, 1 check view)
    vec4 misc;  // x: frame number, yz: 1 / extent, w: geometry present
    vec4 lens;  // x: fx, y: fy, z: bounce strength (used by the blur pass), w: blur reach
    vec4 pt;    // x: glow strength, y: glow threshold (brightness), z: lamp strength, w: lamp reach widening
    vec4 pt2;   // x: debug (1: red dots on the lamps), y: corner shading reach, z: lamp shadow softness (view units), w: light floor (replace mode)
    vec4 pt3;   // xyz: direction to the sun (view), w: sun strength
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
vec3 ToClip(vec3 v) {
    return vec3(v.x * pc.lens.x, v.y * pc.lens.y, pc.fit.x * v.z + pc.fit.y);
}
vec3 DirClip(vec3 d) {
    return vec3(d.x * pc.lens.x, d.y * pc.lens.y, pc.fit.x * d.z);
}
// a glowing surface's light, pulled toward the camera out of the wall behind the flame
vec3 GlowPos(vec3 g) {
    const float len = length(g);
    return len > 1e-4 ? g * (max(len - lights.rp.w, len * 0.5) / len) : g;
}
float Luma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}
void main() {
    const vec2 scale = pc.misc.yz * vec2(textureSize(depth_tex, 0));
    const ivec2 px = ivec2(gl_FragCoord.xy * scale);
    const float d = texelFetch(depth_tex, px, 0).r;
    const float w = pc.fit.y / (d - pc.fit.x);
    const bool depth_ok = w > 0.0 && w < 1e6 && d > 0.0 && d < 1.0;
    const bool scene_ok = pc.misc.w > 0.5;
    float f = 1.0;
    vec3 light = vec3(0.0);
    if (depth_ok && scene_ok) {
        const vec3 v = View(gl_FragCoord.xy, w);
        const vec2 step = 1.0 / scale;
        const float wl = W(px - ivec2(1, 0)), wr = W(px + ivec2(1, 0)), wu = W(px - ivec2(0, 1)), wd = W(px + ivec2(0, 1));
        const vec3 dx = abs(wl - w) < abs(wr - w) ? v - View(gl_FragCoord.xy - vec2(step.x, 0.0), wl) : View(gl_FragCoord.xy + vec2(step.x, 0.0), wr) - v;
        const vec3 dy = abs(wu - w) < abs(wd - w) ? v - View(gl_FragCoord.xy - vec2(0.0, step.y), wu) : View(gl_FragCoord.xy + vec2(0.0, step.y), wd) - v;
        vec3 n = cross(dx, dy);
        const float nl = length(n);
        n = nl > 1e-20 ? n / nl : -normalize(v);
        if (dot(n, v) > 0.0) {
            n = -n;
        }
        const vec3 t1 = normalize(abs(n.z) < 0.9 ? cross(n, vec3(0.0, 0.0, 1.0)) : cross(n, vec3(1.0, 0.0, 0.0))), t2 = cross(n, t1);
        const uint rays = uint(clamp(pc.gi.z, 0.0, 32.0)); // 0: no bounce / sky rays (lamps and glowing surfaces only)
        const float reach = pc.gi.x, ao_reach = max(pc.pt2.y, 1e-3), bias = pc.gi.w * (1.0 + w * 0.2);
        const vec3 org_v = v + n * bias;
        const vec3 org = ToClip(org_v);
        const float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy + pc.misc.x * vec2(5.588238, 3.1415), vec2(0.06711056, 0.00583715))));
        float shade = 0.0, sky = 0.0;
        vec3 bounce = vec3(0.0);
        // "up" in this space: the y of the camera space points down the screen when the flip is -1
        const vec3 up = vec3(0.0, -pc.fit.z, 0.0);
        for (uint i = 0; i < rays; ++i) {
            const float u = (float(i) + fract(noise * 7.31 + 0.5)) / float(rays), a = 6.2831853 * (noise + float(i) * 0.618034);
            const float r = sqrt(u), h = sqrt(1.0 - u);
            const vec3 dir_v = t1 * (r * cos(a)) + t2 * (r * sin(a)) + n * h;
            const vec3 dir = DirClip(dir_v);
            rayQueryEXT q;
            rayQueryInitializeEXT(q, tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT, 0xff, org, 0.0, dir, reach);
            rayQueryProceedEXT(q);
            if (rayQueryGetIntersectionTypeEXT(q, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
                // nothing in the way over the whole reach: light from the sky (the opening), brighter toward the top
                sky += 0.6 + 0.4 * max(dot(dir_v, up), 0.0);
            } else {
                const float tt = rayQueryGetIntersectionTEXT(q, true);
                // dir_v has length 1 in view space, so tt is the view distance
                const float ta = tt / ao_reach;
                if (ta < 1.0) {
                    shade += (1.0 - ta) * (1.0 - ta);
                }
                const vec3 hc = org + dir * tt;
                const float hw = (hc.z - pc.fit.y) / pc.fit.x;
                bool seen = false;
                if (hw > 0.05) {
                    vec2 hn = hc.xy / hw;
                    hn.y *= pc.fit.z;
                    const vec2 uv = hn * 0.5 + 0.5;
                    if (all(greaterThan(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)))) {
                        const float sw = W(ivec2(uv * vec2(textureSize(depth_tex, 0))));
                        if (abs(sw - hw) < 0.1 * hw + 0.05) {
                            const vec3 c = texture(color_tex, uv).rgb;
                            const float glow = smoothstep(pc.pt.y, pc.pt.y + 0.15, Luma(c));
                            bounce += c * mix(1.0, pc.pt.x, glow);
                            seen = true;
                        }
                    }
                }
                if (!seen) { // the hit surface is off screen or hidden: its colour is unknown, a fixed amount instead of black
                    bounce += vec3(lights.rp.z);
                }
            }
        }
        const float inv_rays = rays > 0u ? 1.0 / float(rays) : 0.0;
        f = 1.0 - pc.gi.y * shade * inv_rays;
        light = bounce * inv_rays + vec3(0.55, 0.7, 1.0) * (pc.pt4.x * sky * inv_rays) + vec3(pc.pt2.w);
        // the sun: one shadow ray toward it, spread over a small cone (soft edges); the boy and Trico are in the ray scene, so they throw shadows
        const float nds = dot(n, pc.pt3.xyz);
        if (pc.pt3.w > 0.0 && nds > 0.0) {
            const vec3 s1 = normalize(abs(pc.pt3.z) < 0.9 ? cross(pc.pt3.xyz, vec3(0.0, 0.0, 1.0)) : cross(pc.pt3.xyz, vec3(1.0, 0.0, 0.0))), s2 = cross(pc.pt3.xyz, s1);
            const float sa = 6.2831853 * fract(noise * 5.3), sr = 0.02 * sqrt(fract(noise * 11.7));
            const vec3 sdir = normalize(pc.pt3.xyz + (s1 * cos(sa) + s2 * sin(sa)) * sr);
            rayQueryEXT sq;
            rayQueryInitializeEXT(sq, tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT, 0xff, org, 0.0, DirClip(sdir), 1e4);
            rayQueryProceedEXT(sq);
            if (rayQueryGetIntersectionTypeEXT(sq, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
                light += vec3(1.0, 0.93, 0.8) * (pc.pt3.w * nds);
            }
        }
        // the game's lamps: wider reach, shadow ray each (a little spread so the edges are soft)
        const int count = int(lights.head.x);
        for (int k = 0; k < count && k < 16; ++k) {
            const Lamp lp = lights.lamps[k];
            const float range = lp.pos.w * pc.pt.w;
            vec3 to = lp.pos.xyz - org_v;
            const float dist = length(to);
            if (dist >= range || dist < 1e-3) {
                continue;
            }
            vec3 L = to / dist;
            const float ndl = dot(n, L);
            if (ndl <= 0.0) {
                continue;
            }
            float cone = 1.0;
            if (lp.col.w > 0.5) {
                cone = smoothstep(lp.dir.w, lp.extra.x, dot(-L, lp.dir.xyz));
                if (cone <= 0.0) {
                    continue;
                }
            }
            const float fall = (1.0 - dist / range) * (1.0 - dist / range);
            // soft shadow: the lamp is a small ball, the ray goes to a random point on it
            const float a2 = 6.2831853 * fract(noise + float(k) * 0.37);
            const vec3 b1 = normalize(abs(L.z) < 0.9 ? cross(L, vec3(0.0, 0.0, 1.0)) : cross(L, vec3(1.0, 0.0, 0.0))), b2 = cross(L, b1);
            const vec3 tgt = lp.pos.xyz + (b1 * cos(a2) + b2 * sin(a2)) * pc.pt2.z * sqrt(fract(noise * 3.7 + float(k) * 0.11));
            const vec3 sd = tgt - org_v;
            const float sdist = length(sd);
            rayQueryEXT sq;
            rayQueryInitializeEXT(sq, tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT, 0xff, org, 0.0, DirClip(sd / sdist), max(sdist - 0.1, 0.0));
            rayQueryProceedEXT(sq);
            if (rayQueryGetIntersectionTypeEXT(sq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
                continue;
            }
            light += lp.col.rgb * (pc.pt.z * fall * ndl * cone);
        }
        // glowing surfaces (lanterns, torches, lit windows): every cell's light is weighed by what it would bring here, a few are picked by that weight
        // (one walk over the list, a running pick per ray), each gets a shadow ray, so the boy and Trico throw shadows from every flame
        const uint gk = uint(clamp(lights.head.z, 0.0, 8.0));
        if (lights.head.y > 0.0 && gk > 0u) {
            const float near2 = lights.head.w * lights.head.w;
            float total = 0.0;
            float run[8];
            int pick[8];
            float pe[8];
            for (uint s = 0u; s < gk; ++s) {
                run[s] = 0.0, pick[s] = -1, pe[s] = 0.0;
            }
            const uint seed = uint(gl_FragCoord.x) * 1973u + uint(gl_FragCoord.y) * 9277u + uint(pc.misc.x) * 26699u;
            for (int c = 0; c < 512; ++c) {
                const ivec2 tp = ivec2((c & 31) * 2, c >> 5);
                vec4 gp = texelFetch(glow_tex, tp, 0);
                if (gp.w <= 0.0) {
                    continue;
                }
                gp.xyz = GlowPos(gp.xyz);
                const vec3 pw = texelFetch(glow_tex, tp + ivec2(1, 0), 0).rgb;
                const vec3 to = gp.xyz - org_v;
                const float d2 = dot(to, to);
                const float ndl = dot(n, to) * inversesqrt(max(d2, 1e-6));
                if (ndl <= 0.0) {
                    continue;
                }
                const float e = Luma(pw) * ndl / (d2 + near2);
                if (e <= 0.0) {
                    continue;
                }
                total += e;
                for (uint s = 0u; s < gk; ++s) {
                    if (Hash(seed + uint(c) * 7919u + s * 104729u) * total < e) {
                        pick[s] = c, pe[s] = e;
                    }
                }
            }
            if (total > 0.0) {
                vec3 gsum = vec3(0.0);
                for (uint s = 0u; s < gk; ++s) {
                    if (pick[s] < 0) {
                        continue;
                    }
                    const ivec2 tp = ivec2((pick[s] & 31) * 2, pick[s] >> 5);
                    const vec3 gpos = GlowPos(texelFetch(glow_tex, tp, 0).xyz);
                    const vec3 pw = texelFetch(glow_tex, tp + ivec2(1, 0), 0).rgb;
                    const vec3 to = gpos - org_v;
                    const float dist = length(to);
                    // stop a little short of the glowing surface (the lantern's own cage and glass would block the ray)
                    const float tmax = max(dist - max(0.3, dist * 0.05), 0.0);
                    rayQueryEXT gq;
                    rayQueryInitializeEXT(gq, tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT, 0xff, org, 0.0, DirClip(to / dist), tmax);
                    rayQueryProceedEXT(gq);
                    if (rayQueryGetIntersectionTypeEXT(gq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
                        continue;
                    }
                    const float ndl = dot(n, to) / dist;
                    // the picked light's share, scaled back up by how likely it was to be picked
                    gsum += pw * (ndl / (dist * dist + near2)) * (total / pe[s]);
                }
                light += gsum * (lights.head.y / float(gk));
            }
        }
    }
    o = vec4(light, f);
    if (pc.pt4.z > 1.5) { // replace: alpha = how much of the game's own colour stays (its glowing surfaces; the sky)
        const float own = Luma(texture(color_tex, gl_FragCoord.xy * pc.misc.yz).rgb);
        o.a = depth_ok && scene_ok ? smoothstep(pc.pt.y, pc.pt.y + 0.15, own) : 1.0;
    }
    // the frames before, moved along with the camera: kept where the same surface is there (same view distance), dropped where something new came into view
    bool kept = false;
    if (depth_ok && scene_ok && lights.rp.x > 0.5) {
        const vec4 pv = lights.reproj * vec4(View(gl_FragCoord.xy, w), 1.0);
        if (pv.z > 0.05) {
            vec2 pn = pv.xy * pc.lens.xy / pv.z;
            pn.y *= pc.fit.z;
            const vec2 puv = pn * 0.5 + 0.5;
            if (all(greaterThan(puv, vec2(0.0))) && all(lessThan(puv, vec2(1.0)))) {
                const float pw = texelFetch(prev_depth_tex, ivec2(puv * vec2(textureSize(prev_depth_tex, 0))), 0).r;
                if (pw > 0.0 && abs(pw - pv.z) < 0.04 * pv.z + 0.05) {
                    const vec4 h = texture(hist_tex, puv);
                    if (!any(isnan(h)) && !any(isinf(h))) {
                        o = mix(o, h, clamp(lights.rp.y, 0.0, 0.99));
                        kept = true;
                    }
                }
            }
        }
    }
    if (pc.pt2.x > 3.5 && pc.pt2.x < 4.5) { // debug 4: green = the frames before kept, red = dropped
        o = vec4(kept ? 0.0 : 1.0, kept ? 1.0 : 0.0, 0.0, 0.0);
    }
    if (pc.pt2.x > 4.5 && pc.pt2.x < 6.5 && depth_ok && scene_ok) {
        // debug 5: is what the camera sees in the ray scene? A ray from the camera through this pixel: green = hits at the seen distance,
        // yellow = a solid surface nearer is in the way, magenta = a cut-out surface (leaves, cards) nearer is in the way, red = passes through
        // (missing from the ray scene). debug 6: grey = hit distance / seen distance (white = 1 or more, black = 0), red = no hit.
        const vec3 v = View(gl_FragCoord.xy, w);
        const float len = length(v);
        rayQueryEXT cq;
        rayQueryInitializeEXT(cq, tlas, gl_RayFlagsOpaqueEXT, 0xff, ToClip(vec3(0.0)), 0.0, DirClip(v / len), len * 1.05 + 0.2);
        rayQueryProceedEXT(cq);
        vec3 c = vec3(1.0, 0.0, 0.0);
        if (rayQueryGetIntersectionTypeEXT(cq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
            const float t = rayQueryGetIntersectionTEXT(cq, true);
            const bool cut = rayQueryGetIntersectionGeometryIndexEXT(cq, true) == 1;
            if (pc.pt2.x > 5.5) {
                c = vec3(clamp(t / len, 0.0, 1.0));
            } else {
                c = t > len * 0.97 - 0.1 ? vec3(0.0, 1.0, 0.0) : (cut ? vec3(1.0, 0.0, 1.0) : vec3(1.0, 1.0, 0.0));
            }
        }
        o = vec4(c, 0.0);
    }
    if (pc.pt2.x > 0.5 && pc.pt2.x < 1.5) { // debug: a red dot on each lamp that is in front of the camera
        const int count = int(lights.head.x);
        const vec2 uv = gl_FragCoord.xy * pc.misc.yz;
        for (int k = 0; k < count && k < 16; ++k) {
            if (lights.lamps[k].extra.w > 0.5 && length((uv - lights.lamps[k].extra.yz) / pc.misc.yz) < 6.0) {
                o = vec4(1.0, 0.0, 0.0, -1.0); // the second pass paints negative alpha red
            }
        }
    }
    if (pc.fit.w > 0.5 && !depth_ok) {
        o = vec4(1.0, 0.0, 0.0, 1.0);
    } else if (pc.fit.w > 0.5 && !scene_ok) {
        o = vec4(0.0, 0.0, 1.0, 1.0);
    }
}
