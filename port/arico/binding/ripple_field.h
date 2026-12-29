// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: ripple field. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// an entry of the list of ripple fields
struct RippleNode {
    u8 unused_000[0x108];
    u64 field;
};
static_assert(offsetof(RippleNode, field) == 0x108);

struct RippleSystem {
    u8 unused_000[0x78];
    u32 current_shader; ///< index of the compute shader set last
};
static_assert(offsetof(RippleSystem, current_shader) == 0x78);

/// a grid of water ripples, moved on by compute shaders
struct RippleField {
    u8 unused_000[0x30];
    u32 first_pass_size[2];
    u32 first_pass_wanted;
    u8 unused_03c[0x14];
    u32 second_pass_size[2];
    u32 second_pass_wanted;
    u8 unused_05c[0x24];
    u32 last_pass_size[2];
    u8 unused_088[0xc0];
    u64 first_pass_input;
    u8 unused_150[0x10];
    u64 first_pass_constant_buffer;
    u8 unused_168[0x10];
    u64 second_pass_constant_buffer;
    u8 unused_180[0x10];
    u64 step_constant_buffer;
    u8 unused_198[0x10];
    u64 last_pass_constant_buffer;
    u8 unused_1b0[0x18];
    u64 height_textures[4]; ///< index = current_pair * 2 + current_half
    u64 second_output;
    u64 first_output;
    u8 unused_1f8[0x20];
    u64 extra_texture; ///< may be missing
    u64 step_input; ///< may be missing
    u8 unused_228[0x20];
    u32 mode;
    u32 current_half;
    u32 current_pair;
    u8 unused_254[0x4];
    u32 steps_left; ///< signed
    u8 unused_25c[0x34];
    float alive_amount; ///< the field is skipped below a threshold
};
static_assert(offsetof(RippleField, first_pass_size) == 0x30);
static_assert(offsetof(RippleField, first_pass_wanted) == 0x38);
static_assert(offsetof(RippleField, second_pass_size) == 0x50);
static_assert(offsetof(RippleField, second_pass_wanted) == 0x58);
static_assert(offsetof(RippleField, last_pass_size) == 0x80);
static_assert(offsetof(RippleField, first_pass_input) == 0x148);
static_assert(offsetof(RippleField, first_pass_constant_buffer) == 0x160);
static_assert(offsetof(RippleField, second_pass_constant_buffer) == 0x178);
static_assert(offsetof(RippleField, step_constant_buffer) == 0x190);
static_assert(offsetof(RippleField, last_pass_constant_buffer) == 0x1a8);
static_assert(offsetof(RippleField, height_textures) == 0x1c8);
static_assert(offsetof(RippleField, second_output) == 0x1e8);
static_assert(offsetof(RippleField, first_output) == 0x1f0);
static_assert(offsetof(RippleField, extra_texture) == 0x218);
static_assert(offsetof(RippleField, step_input) == 0x220);
static_assert(offsetof(RippleField, mode) == 0x248);
static_assert(offsetof(RippleField, current_half) == 0x24c);
static_assert(offsetof(RippleField, current_pair) == 0x250);
static_assert(offsetof(RippleField, steps_left) == 0x258);
static_assert(offsetof(RippleField, alive_amount) == 0x290);

} // namespace Core::Binding
