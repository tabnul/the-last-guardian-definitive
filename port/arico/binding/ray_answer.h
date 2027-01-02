// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the answer of a ray cast through the physics world. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// what a cast writes; a ray that hits nothing leaves most of it as it was
struct RayAnswer {
    u8 point[0x10]; ///< not written by a ray that hits nothing
    u32 fraction; ///< the bits of a float; of -1: nothing was hit
    s32 shape; ///< below 0: the shape hit is not resolved
    u8 never_written[0x8];
    u8 details[0x30]; ///< written only for a hit whose shape is resolved
    u8 never_written_row[0x10];
    u8 unused_060[0x8];
    u8 late_part[0x10]; ///< not written by a ray that hits nothing
    u64 object; ///< the counted object that was hit, 0 = none
};
static_assert(offsetof(RayAnswer, point) == 0x0);
static_assert(offsetof(RayAnswer, fraction) == 0x10);
static_assert(offsetof(RayAnswer, shape) == 0x14);
static_assert(offsetof(RayAnswer, never_written) == 0x18);
static_assert(offsetof(RayAnswer, details) == 0x20);
static_assert(offsetof(RayAnswer, never_written_row) == 0x50);
static_assert(offsetof(RayAnswer, late_part) == 0x68);
static_assert(offsetof(RayAnswer, object) == 0x78);
static_assert(sizeof(RayAnswer) == 0x80);

/// one ray of a batch
struct RayEntry {
    float ray[2][4];
    RayAnswer answer;
    u8 unused_0a0[0x10];
};
static_assert(offsetof(RayEntry, answer) == 0x20);
static_assert(sizeof(RayEntry) == 0xb0);

/// the request for one cast, built on the caller's stack
struct RayCastRequest {
    u8 unused_000[0x30];
    RayAnswer answer;
    u64 last_word;
};
static_assert(offsetof(RayCastRequest, answer) == 0x30);
static_assert(offsetof(RayCastRequest, last_word) == 0xb0);
static_assert(sizeof(RayCastRequest) == 0xb8);

} // namespace Core::Binding
