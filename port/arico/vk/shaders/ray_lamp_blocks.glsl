// SPDX-License-Identifier: GPL-2.0-or-later
// Which lamps can reach a block of pixels: found once for the whole group of 64, so a pixel only looks at those. Include after `lamps` is declared, in a shader whose
// groups are 8 by 8. A lamp left out gives nothing anywhere in the block, so the picture is the same as with all of them.

shared uint block_near, block_far; // the depths in the block, as bits: a depth is never below 0, so they are in order
shared uint block_lamps[2];        // a bit for each lamp

// Whether light within `reach` of the place, and inside the cone when `cone_end` is one, can meet what is around the line from `a` to `b`
bool Meets(vec3 place, float reach, vec3 way, float cone_end, vec3 a, vec3 b, float around) {
    const vec3 along = b - a;
    const float part = clamp(dot(place - a, along) / max(dot(along, along), 1.0e-8), 0.0, 1.0);
    if (distance(place, a + along * part) > reach + around) {
        return false;
    }
    if (cone_end <= 0.0) {
        return true;
    }
    const vec3 from = (a + b) * 0.5 - place;
    const float ahead = dot(from, way), aside = sqrt(max(dot(from, from) - ahead * ahead, 0.0));
    return cone_end * aside - sqrt(max(1.0 - cone_end * cone_end, 0.0)) * ahead <= length(along) * 0.5 + around;
}

// Every invocation calls this. `low` and `high`: the block's first and last pixel; `count`: how many lamps
void FindBlockLamps(float depth, bool counts, ivec2 low, ivec2 high, uint count) {
    if (gl_LocalInvocationIndex == 0u) {
        block_near = 0xffffffffu, block_far = 0u, block_lamps[0] = 0u, block_lamps[1] = 0u;
    }
    barrier();
    if (counts) {
        atomicMin(block_near, floatBitsToUint(depth));
        atomicMax(block_far, floatBitsToUint(depth));
    }
    barrier();
    const uint own = gl_LocalInvocationIndex;
    if (own < count && block_near <= block_far) {
        const float depths[2] = float[2](uintBitsToFloat(block_near), uintBitsToFloat(block_far));
        const ivec2 middle = (low + high) / 2;
        const vec3 a = Place(middle, depths[0]), b = Place(middle, depths[1]);
        float around = 0.0;
        for (int i = 0; i < 4; ++i) {
            const ivec2 corner = ivec2((i & 1) == 0 ? low.x : high.x, (i & 2) == 0 ? low.y : high.y);
            around = max(around, max(distance(Place(corner, depths[0]), a), distance(Place(corner, depths[1]), b)));
        }
        around = around * 1.05 + 0.01;
        const Lamp lamp = lamps[own];
        if (((lamp.lamp_flags & Added) == 0u && Meets(lamp.game_place.xyz, lamp.game_place.w, lamp.way.xyz, lamp.way.w, a, b, around)) ||
            Meets(lamp.put_place.xyz, lamp.put_place.w, lamp.way.xyz, lamp.put_cone_end, a, b, around)) {
            atomicOr(block_lamps[own >> 5], 1u << (own & 31u));
        }
    }
    barrier();
}
