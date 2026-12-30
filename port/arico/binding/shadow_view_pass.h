// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: shadow view pass. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/shader_vector.h"

namespace Core::Binding {

/// the pass that finds what the shadow views see
struct ShadowViewPassState {
    u8 unused_000[0x4000];
    u32 point_count;
    u32 lock;
    u8 unused_4008[0x8];
    Matrix4 matrices[4]; ///< the constants of the pass start here
    Float4 shadow_sizes[4];
    u64 target_size;
    u64 zeros; ///< always written as 0
    u32 point_counts[4];
    u64 constant_buffer;
    u8 unused_4178[0x8];
    u64 point_buffer;
    u64 point_view;
    u8 unused_4190[0x8];
    u64 result_write_view;
};
static_assert(offsetof(ShadowViewPassState, point_count) == 0x4000);
static_assert(offsetof(ShadowViewPassState, lock) == 0x4004);
static_assert(offsetof(ShadowViewPassState, matrices) == 0x4010);
static_assert(offsetof(ShadowViewPassState, shadow_sizes) == 0x4110);
static_assert(offsetof(ShadowViewPassState, target_size) == 0x4150);
static_assert(offsetof(ShadowViewPassState, zeros) == 0x4158);
static_assert(offsetof(ShadowViewPassState, point_counts) == 0x4160);
static_assert(offsetof(ShadowViewPassState, constant_buffer) == 0x4170);
static_assert(offsetof(ShadowViewPassState, point_buffer) == 0x4180);
static_assert(offsetof(ShadowViewPassState, point_view) == 0x4188);
static_assert(offsetof(ShadowViewPassState, result_write_view) == 0x4198);

} // namespace Core::Binding
