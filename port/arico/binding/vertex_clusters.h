// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: vertex clusters. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// vertex clusters made by compute shaders
struct ClusterSystem {
    u8 unused_000[0xb0];
    u64 buffers;
    u8 unused_0b8[0x8];
    u32 element_count;
    u8 unused_0c4[0x4c];
    GameArray objects; ///< ClusterObject each
};
static_assert(offsetof(ClusterSystem, buffers) == 0xb0);
static_assert(offsetof(ClusterSystem, element_count) == 0xc0);
static_assert(offsetof(ClusterSystem, objects) == 0x110);

/// buffers all objects share
struct ClusterBuffers {
    u8 unused_000[0x28];
    u64 last_input;
    u64 inputs[4];
    u8 unused_050[0x10];
    u64 second_constant_buffer;
    u8 unused_068[0x10];
    u64 first_constant_buffer;
};
static_assert(offsetof(ClusterBuffers, last_input) == 0x28);
static_assert(offsetof(ClusterBuffers, inputs) == 0x30);
static_assert(offsetof(ClusterBuffers, second_constant_buffer) == 0x60);
static_assert(offsetof(ClusterBuffers, first_constant_buffer) == 0x78);

struct ClusterObject {
    u8 unused_000[0x54];
    u8 flags;
    u8 unused_055[0xb];
    float fade_share; ///< how much of the way to its target the fade goes in one frame
    float fade;
    u8 unused_068[0x40];
    u32 first_loop_count;
    u8 unused_0ac[0xc];
    float leaf_gate; ///< the leaf animation's three values, written new every frame: 1 / the least wind that moves the leaves,
    float leaf_longest_step; ///< the longest step of one frame,
    u8 unused_0c0[0x4];
    float leaf_strength; ///< and how much of the wind becomes a step
    u32 second_loop_count;
    u8 unused_0cc[0x34];
    u64 buffers;
    u64 texture_owner;
};
static_assert(offsetof(ClusterObject, flags) == 0x54);
static_assert(offsetof(ClusterObject, fade_share) == 0x60);
static_assert(offsetof(ClusterObject, fade) == 0x64);
static_assert(offsetof(ClusterObject, first_loop_count) == 0xa8);
static_assert(offsetof(ClusterObject, leaf_gate) == 0xb8);
static_assert(offsetof(ClusterObject, leaf_longest_step) == 0xbc);
static_assert(offsetof(ClusterObject, leaf_strength) == 0xc4);
static_assert(offsetof(ClusterObject, second_loop_count) == 0xc8);
static_assert(offsetof(ClusterObject, buffers) == 0x100);
static_assert(offsetof(ClusterObject, texture_owner) == 0x108);

/// buffers of one object
struct ClusterObjectBuffers {
    u8 unused_000[0x8];
    u64 second_loop_input;
    u64 first_loop_output; ///< the second loop reads it
    u64 second_loop_output;
    u64 second_loop_other_input;
    u8 unused_028[0x68];
    u64 first_loop_constant_buffer;
    u8 unused_098[0x10];
    u64 second_loop_constant_buffer;
};
static_assert(offsetof(ClusterObjectBuffers, second_loop_input) == 0x8);
static_assert(offsetof(ClusterObjectBuffers, first_loop_output) == 0x10);
static_assert(offsetof(ClusterObjectBuffers, second_loop_output) == 0x18);
static_assert(offsetof(ClusterObjectBuffers, second_loop_other_input) == 0x20);
static_assert(offsetof(ClusterObjectBuffers, first_loop_constant_buffer) == 0x90);
static_assert(offsetof(ClusterObjectBuffers, second_loop_constant_buffer) == 0xa8);

/// (a mesh that moves in the wind has one too)
struct ClusterTextureOwner {
    u8 unused_000[0x24];
    float wind_rise_share; ///< how much of the way to the new wind the old one goes in one frame: while it grows
    float wind_fall_share; ///< and while it drops
    u8 unused_02c[0x24];
    u64 texture_key; ///< what the texture is looked up with
    u8 unused_058[0x8];
    float force_rise_share; ///< the same two for a push
    float force_fall_share;
};
static_assert(offsetof(ClusterTextureOwner, wind_rise_share) == 0x24);
static_assert(offsetof(ClusterTextureOwner, wind_fall_share) == 0x28);
static_assert(offsetof(ClusterTextureOwner, force_rise_share) == 0x60);
static_assert(offsetof(ClusterTextureOwner, force_fall_share) == 0x64);
static_assert(offsetof(ClusterTextureOwner, texture_key) == 0x50);

} // namespace Core::Binding
