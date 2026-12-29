// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: particle emitter. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// one entry of the frame's list of particle groups
struct ParticleGroupSlot {
    u64 group; ///< the ParticleGroup
    u32 count; ///< particles to run; 0 or -1 = nothing to do
    u32 shader_word;
    u8 unused_010[0x8];
};
static_assert(offsetof(ParticleGroupSlot, group) == 0x0);
static_assert(offsetof(ParticleGroupSlot, count) == 0x8);
static_assert(offsetof(ParticleGroupSlot, shader_word) == 0xc);
static_assert(sizeof(ParticleGroupSlot) == 0x18);

/// one group of particles
struct ParticleGroup {
    u8 unused_000[0xa4];
    float radius;
    u8 unused_0a8[0x20c];
    u32 alive_count;
    u8 unused_2b8[0x8];
    u32 other_alive_count; ///< used instead of alive_count when use_other_count is not 0
    u32 use_other_count;
    u32 step_number;
    u8 unused_2cc[0x4];
    float matrix[0x10];
    u8 unused_310[0x230];
    float shader_values[4];
    u8 unused_550[0x60];
    u64 emitter; ///< the ParticleEmitter
    u8 unused_5b8[0x4];
    u32 seed;
    u32 shader_words[2];
};
static_assert(offsetof(ParticleGroup, radius) == 0xa4);
static_assert(offsetof(ParticleGroup, alive_count) == 0x2b4);
static_assert(offsetof(ParticleGroup, other_alive_count) == 0x2c0);
static_assert(offsetof(ParticleGroup, use_other_count) == 0x2c4);
static_assert(offsetof(ParticleGroup, step_number) == 0x2c8);
static_assert(offsetof(ParticleGroup, matrix) == 0x2d0);
static_assert(offsetof(ParticleGroup, shader_values) == 0x540);
static_assert(offsetof(ParticleGroup, emitter) == 0x5b0);
static_assert(offsetof(ParticleGroup, seed) == 0x5bc);
static_assert(offsetof(ParticleGroup, shader_words) == 0x5c0);

/// the buffers and constants of a particle group
struct ParticleEmitter {
    u8 unused_000[0x8];
    u32 shader_key; ///< flags; also the key its simulation shader is found by
    u8 unused_00c[0x4];
    u8 constants[0x60]; ///< sent to constant_buffer
    u64 constant_buffer;
    u8 unused_078[0x8];
    u32 step_constants[0x24]; ///< [1] is set to 0 while the view is paused
    u64 step_constant_buffer;
    u8 unused_118[0x8];
    float mesh_constants[0xc]; ///< with shader_key bit 0; [7] = the index count of the frame's index buffer
    u64 mesh_constant_buffer;
    u8 unused_158[0x8];
    u8 extra_constants[0x50]; ///< with shader_key bit 3
    u64 extra_constant_buffer;
    u8 unused_1b8[0x8];
    u8 other_extra_constants[0x30]; ///< with shader_key bit 4 (and not bit 3)
    u64 other_extra_constant_buffer;
    u8 unused_1f8[0x8];
    u32 constants_changed; ///< these four: not 0 = the block still has to go to its buffer
    u32 step_constants_changed;
    u32 mesh_constants_changed;
    u32 extra_constants_changed; ///< for both extra blocks
};
static_assert(offsetof(ParticleEmitter, shader_key) == 0x8);
static_assert(offsetof(ParticleEmitter, constants) == 0x10);
static_assert(offsetof(ParticleEmitter, constant_buffer) == 0x70);
static_assert(offsetof(ParticleEmitter, step_constants) == 0x80);
static_assert(offsetof(ParticleEmitter, step_constant_buffer) == 0x110);
static_assert(offsetof(ParticleEmitter, mesh_constants) == 0x120);
static_assert(offsetof(ParticleEmitter, mesh_constant_buffer) == 0x150);
static_assert(offsetof(ParticleEmitter, extra_constants) == 0x160);
static_assert(offsetof(ParticleEmitter, extra_constant_buffer) == 0x1b0);
static_assert(offsetof(ParticleEmitter, other_extra_constants) == 0x1c0);
static_assert(offsetof(ParticleEmitter, other_extra_constant_buffer) == 0x1f0);
static_assert(offsetof(ParticleEmitter, constants_changed) == 0x200);
static_assert(offsetof(ParticleEmitter, step_constants_changed) == 0x204);
static_assert(offsetof(ParticleEmitter, mesh_constants_changed) == 0x208);
static_assert(offsetof(ParticleEmitter, extra_constants_changed) == 0x20c);

} // namespace Core::Binding
