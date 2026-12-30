// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: body fade. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a NodeObject
struct BodyShape {
    u8 unused_000[0x38];
    u64 shape_user; ///< address of the record stepped with the body's shape
};
static_assert(offsetof(BodyShape, shape_user) == 0x38);

/// a NodeObject
struct BodyFade {
    u8 unused_000[0x38];
    u64 shape_user; ///< address of the record stepped with the body's shape
    u64 stepped_part; ///< address of a record stepped along
    u32 direction; ///< 0: to the start values, 1: to the end values
    float amount; ///< 0..1
    float duration; ///< seconds
    u8 first_start_color[4];
    float first_start_value;
    u8 second_start_color[4];
    float second_start_value;
    u8 first_end_color[4];
    float first_end_value;
    u8 second_end_color[4];
    float second_end_value;
    u8 unused_074[0x4];
    u64 first_target; ///< address of the FadeTarget
    u64 second_target; ///< address of the FadeTarget
};
static_assert(offsetof(BodyFade, shape_user) == 0x38);
static_assert(offsetof(BodyFade, stepped_part) == 0x40);
static_assert(offsetof(BodyFade, direction) == 0x48);
static_assert(offsetof(BodyFade, amount) == 0x4c);
static_assert(offsetof(BodyFade, duration) == 0x50);
static_assert(offsetof(BodyFade, first_start_color) == 0x54);
static_assert(offsetof(BodyFade, first_start_value) == 0x58);
static_assert(offsetof(BodyFade, second_start_color) == 0x5c);
static_assert(offsetof(BodyFade, second_start_value) == 0x60);
static_assert(offsetof(BodyFade, first_end_color) == 0x64);
static_assert(offsetof(BodyFade, first_end_value) == 0x68);
static_assert(offsetof(BodyFade, second_end_color) == 0x6c);
static_assert(offsetof(BodyFade, second_end_value) == 0x70);
static_assert(offsetof(BodyFade, first_target) == 0x78);
static_assert(offsetof(BodyFade, second_target) == 0x80);

struct FadeTarget {
    u8 unused_000[0x98];
    u8 color[4];
    float value;
};
static_assert(offsetof(FadeTarget, color) == 0x98);
static_assert(offsetof(FadeTarget, value) == 0x9c);

} // namespace Core::Binding
