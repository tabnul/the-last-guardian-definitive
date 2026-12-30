// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: volume list. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// one axis of a volume and its two planes
struct VolumeAxis {
    float x;
    float y;
    float z;
    float near_plane[4];
    float far_distance;
};
static_assert(offsetof(VolumeAxis, x) == 0x0);
static_assert(offsetof(VolumeAxis, y) == 0x4);
static_assert(offsetof(VolumeAxis, z) == 0x8);
static_assert(offsetof(VolumeAxis, near_plane) == 0xc);
static_assert(offsetof(VolumeAxis, far_distance) == 0x1c);
static_assert(sizeof(VolumeAxis) == 0x20);

/// what the shader gets of one volume
struct VolumeConstants {
    u32 shader_word; ///< VolumeObject::shader_word
    u32 zeros[2]; ///< always written as 0
    float one; ///< always 1
    VolumeAxis axes[3];
};
static_assert(offsetof(VolumeConstants, shader_word) == 0x0);
static_assert(offsetof(VolumeConstants, zeros) == 0x4);
static_assert(offsetof(VolumeConstants, one) == 0xc);
static_assert(offsetof(VolumeConstants, axes) == 0x10);
static_assert(sizeof(VolumeConstants) == 0x70);

/// one object that is drawn into the light volume texture
struct VolumeObject {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x18];
    u8 state_bits; ///< bit 0 = on
    u8 unused_025[0x4b];
    float axes[3][4]; ///< x, y, z; the fourth is not used
    float position[3];
    u8 unused_0ac[0x18c];
    u64 next; ///< the next VolumeObject of its list
    u64 back; ///< address of the slot that points at this object
    u8 unused_248[0x3];
    u8 left_out_bits; ///< bit 4 = not drawn
    u32 shader_word;
};
static_assert(offsetof(VolumeObject, references) == 0x8);
static_assert(offsetof(VolumeObject, state_bits) == 0x24);
static_assert(offsetof(VolumeObject, axes) == 0x70);
static_assert(offsetof(VolumeObject, position) == 0xa0);
static_assert(offsetof(VolumeObject, next) == 0x238);
static_assert(offsetof(VolumeObject, back) == 0x240);
static_assert(offsetof(VolumeObject, left_out_bits) == 0x24b);
static_assert(offsetof(VolumeObject, shader_word) == 0x24c);

} // namespace Core::Binding
