// SPDX-License-Identifier: GPL-2.0-or-later
// What every ray traced pass knows of the picture it works for, and how to get from a pixel to a place. Places are metres from this picture's eye.
#extension GL_EXT_samplerless_texture_functions : require

layout(std140, binding = 0) uniform Frame {
    mat4 to_place;      // screen to place
    mat4 old_to_screen; // place from the previous picture's eye to its screen
    vec4 sun;           // xyz: to the sun, w: metres a ray goes
    vec4 move;          // xyz: from this eye to the ray scene's, w: metres a ray starts off the surface
    vec4 old_move;      // xyz: from this eye to the previous picture's, w: 1 when there is a previous picture
    vec2 jitter;        // pixels this picture is shifted for the antialiasing
    vec2 old_jitter;
    uvec2 size;
    uint number;        // counts the pictures
    uint flags;
    float dark;         // 0 to 1
    float soft;         // the sun's radius as a tangent
    float fade;         // metres from the eye where the ray shadow has ended
    float spare;
    mat4 to_screen;     // place to screen
};
layout(binding = 1) uniform texture2D depth_picture;

bool Sky(float depth) {
    return depth <= 1.0e-7 || depth >= 0.9999999;
}

float Depth(ivec2 at) {
    return texelFetch(depth_picture, clamp(at, ivec2(0), ivec2(size) - 1), 0).r;
}

vec3 Place(ivec2 at, float depth) {
    const vec2 uv = (vec2(at) + 0.5 - jitter) / vec2(size);
    const vec4 place = to_place * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
    return place.xyz / place.w;
}

// Across an edge the nearer neighbour is on the same surface
vec3 Slope(vec3 here, ivec2 at, ivec2 way) {
    const vec3 next = Place(at + way, Depth(at + way)) - here, before = here - Place(at - way, Depth(at - way));
    return dot(next, next) < dot(before, before) ? next : before;
}

// Toward the eye
vec3 Normal(vec3 here, ivec2 at) {
    const vec3 normal = normalize(cross(Slope(here, at, ivec2(1, 0)), Slope(here, at, ivec2(0, 1))));
    return dot(normal, here) > 0.0 ? -normal : normal;
}

// Rays go out from every second pixel, the other half in the next picture
bool Traced(ivec2 at) {
    return ((uint(at.x) + uint(at.y) + number) & 1u) == 0u;
}

uint Hash(uint x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return x ^ (x >> 16);
}

// Two numbers from 0 to 1, others for every pixel and picture
// Two numbers from 0 up to, never quite, 1
vec2 Chance(ivec2 at, uint more) {
    const uint a = Hash(uint(at.x) + 8192u * uint(at.y) + number * 0x9e3779b9u + more * 0x51ed270bu);
    return min(vec2(a, Hash(a)) / 4294967296.0, 0.9999999); // the largest ones round up to 1
}
