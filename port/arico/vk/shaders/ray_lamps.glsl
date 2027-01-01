// SPDX-License-Identifier: GPL-2.0-or-later
// A lamp as arico/vk/ray_lamps.h fills it in, and its light on a surface. "game" is the light that is in the picture already, "put" what comes instead. Places are
// metres from the eye.

struct Lamp {
    vec4 game_place;  // w: reach
    vec4 way;         // w: cosine of half the game's cone, below -1: all around
    vec4 game_colour; // w: falloff
    vec4 put_place;   // w: reach
    vec4 put_colour;  // w: how much of the light outside its own reach counts
    float put_cone_end, put_cone_slope, game_cone_slope;
    uint lamp_flags;
    float ball, gap, darkness, start;
    vec4 marker;      // w: its own reach; made up light: how far to look
    vec4 cuts[2];     // planes that cut a point lamp off: a way, and in w how wide the edge is
    float nearest, limit, cut_floor, cut_both;
};
const uint Added = 1u, Casts = 2u, MadeUp = 4u, SlotAt = 8u;

float Bright(vec3 light) {
    return dot(light, vec3(1.0 / 3.0));
}

float Smooth(float part) {
    return part * part * (3.0 - 2.0 * part);
}

float Cone(vec3 toward, vec3 way, float end, float slope) {
    return end < -1.0 ? 1.0 : Smooth(clamp((dot(-toward, way) - end) * slope, 0.0, 1.0));
}

// Picks one of a row: whether this one is taken, with this chance. One number is enough for the whole row: what is left of it is even again
bool Taken(float chance, inout float pick) {
    const bool taken = pick < chance;
    pick = clamp(taken ? pick / chance : (pick - chance) / max(1.0 - chance, 1.0e-6), 0.0, 0.9999999);
    return taken;
}

// How much a lamp gives at a distance, as the game counts it: near a lamp with a cone it fades out, near a point lamp it gets no brighter
float Fade(Lamp lamp, float far, float reach) {
    const bool cone = lamp.way.w >= -1.0;
    if (far >= reach || (cone && far > lamp.limit)) {
        return 0.0;
    }
    const float left = 1.0 - (cone ? far : max(far, lamp.nearest)) / reach;
    return pow(clamp(left, 0.0, 1.0) * (cone && lamp.nearest > 0.0 ? min(far / lamp.nearest, 1.0) : 1.0), lamp.game_colour.w);
}

// The planes that cut a point lamp off, for a place `from` metres from it
float Cut(Lamp lamp, vec3 from) {
    if (lamp.way.w >= -1.0) {
        return 1.0;
    }
    vec2 part;
    for (int i = 0; i < 2; ++i) {
        part[i] = Smooth(clamp((1.0 - dot(lamp.cuts[i].xyz, from) / lamp.game_place.w) / lamp.cuts[i].w, 0.0, 1.0));
    }
    part = clamp(part * (1.0 - lamp.cut_floor) + lamp.cut_floor, 0.0, 1.0);
    return max(lamp.cut_floor, lamp.cut_both != 0.0 ? lamp.cut_both * part.x * part.y : max(part.x, part.y));
}

vec3 GameLight(Lamp lamp, vec3 here, vec3 normal) {
    const vec3 to = lamp.game_place.xyz - here;
    const float far = length(to);
    if ((lamp.lamp_flags & Added) != 0u || far >= lamp.game_place.w || far < 1.0e-4) {
        return vec3(0.0);
    }
    const vec3 toward = to / far;
    return lamp.game_colour.rgb * (Fade(lamp, far, lamp.game_place.w) * max(dot(normal, toward), 0.0) * Cut(lamp, -to) *
                                   Cone(toward, lamp.way.xyz, lamp.way.w, lamp.game_cone_slope));
}

vec3 PutLight(Lamp lamp, vec3 here, vec3 normal) {
    const vec3 to = lamp.put_place.xyz - here;
    const float far = length(to), reach = lamp.put_place.w;
    if (far >= reach || far < 1.0e-4) {
        return vec3(0.0);
    }
    const vec3 toward = to / far;
    const float facing = max(dot(normal, toward), 0.0);
    if (facing == 0.0) {
        return vec3(0.0);
    }
    float light = Fade(lamp, far, reach);
    if ((lamp.lamp_flags & Added) == 0u && reach > lamp.marker.w) {
        const float inside = Fade(lamp, far, lamp.marker.w);
        light = inside + (light - inside) * lamp.put_colour.w;
    }
    const float begun = lamp.start > 0.0 ? smoothstep(lamp.start * 0.5, lamp.start, far) : 1.0;
    return lamp.put_colour.rgb * (light * facing * begun * Cut(lamp, -to) * Cone(toward, lamp.way.xyz, lamp.put_cone_end, lamp.put_cone_slope));
}
