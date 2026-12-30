// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: cascade. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// how the sun's shadow is cut into cascades
struct CascadeDescription {
    float light_views[0x40]; ///< four matrices
    float projections[0x40]; ///< four matrices
    float splits[4];
    u8 look[0x20];
    u32 cascade_count;
    u32 shadow_index;
    u32 shadow_mask; ///< the bit of shadow_index
    u32 lod_value;
    u32 drawn_near_count;
    u32 near_fixed;
    u32 far_fixed;
    u32 near_redraw;
    u32 far_redraw;
    u32 cascade_blend_wanted;
    u64 stored_near; ///< address
    u64 stored_far; ///< address
    u8 unused_268[0x8];
};
static_assert(offsetof(CascadeDescription, light_views) == 0x0);
static_assert(offsetof(CascadeDescription, projections) == 0x100);
static_assert(offsetof(CascadeDescription, splits) == 0x200);
static_assert(offsetof(CascadeDescription, look) == 0x210);
static_assert(offsetof(CascadeDescription, cascade_count) == 0x230);
static_assert(offsetof(CascadeDescription, shadow_index) == 0x234);
static_assert(offsetof(CascadeDescription, shadow_mask) == 0x238);
static_assert(offsetof(CascadeDescription, lod_value) == 0x23c);
static_assert(offsetof(CascadeDescription, drawn_near_count) == 0x240);
static_assert(offsetof(CascadeDescription, near_fixed) == 0x244);
static_assert(offsetof(CascadeDescription, far_fixed) == 0x248);
static_assert(offsetof(CascadeDescription, near_redraw) == 0x24c);
static_assert(offsetof(CascadeDescription, far_redraw) == 0x250);
static_assert(offsetof(CascadeDescription, cascade_blend_wanted) == 0x254);
static_assert(offsetof(CascadeDescription, stored_near) == 0x258);
static_assert(offsetof(CascadeDescription, stored_far) == 0x260);
static_assert(sizeof(CascadeDescription) == 0x270);

/// the cascade part of the environment settings
struct CascadeEnvironment {
    u8 unused_000[0x20];
    u8 flags;
    u8 unused_021[0x3];
    u32 drawn_near_count;
    u8 unused_028[0x8];
    float splits[4];
    u8 look[0x20]; ///< copied as it is into the description
    u32 cascade_count;
    float first_split;
    float depth_scale;
    u8 unused_06c[0x4];
    u64 stored_near; ///< address of the kept shadow map of the third cascade
    u64 stored_far; ///< address of the kept shadow map of the fourth cascade
    float camera_inverse[0x10];
    u32 near_fixed; ///< not 0: the third cascade stays at near_centre
    u8 unused_0c4[0xc];
    float near_centre[3];
    u8 unused_0dc[0x4];
    float near_radius;
    u32 near_redraw;
    float near_depth;
    u32 far_fixed; ///< not 0: the fourth cascade stays at far_centre
    float far_centre[3];
    u8 unused_0fc[0x4];
    float far_radius;
    u32 far_redraw;
    float far_depth;
    u32 cascade_blend_wanted;
    u32 drop_stored;
    u32 shadow_size; ///< of the shadow maps, in texels
    u8 unused_118[0x8];
};
static_assert(offsetof(CascadeEnvironment, flags) == 0x20);
static_assert(offsetof(CascadeEnvironment, drawn_near_count) == 0x24);
static_assert(offsetof(CascadeEnvironment, splits) == 0x30);
static_assert(offsetof(CascadeEnvironment, look) == 0x40);
static_assert(offsetof(CascadeEnvironment, cascade_count) == 0x60);
static_assert(offsetof(CascadeEnvironment, first_split) == 0x64);
static_assert(offsetof(CascadeEnvironment, depth_scale) == 0x68);
static_assert(offsetof(CascadeEnvironment, stored_near) == 0x70);
static_assert(offsetof(CascadeEnvironment, stored_far) == 0x78);
static_assert(offsetof(CascadeEnvironment, camera_inverse) == 0x80);
static_assert(offsetof(CascadeEnvironment, near_fixed) == 0xc0);
static_assert(offsetof(CascadeEnvironment, near_centre) == 0xd0);
static_assert(offsetof(CascadeEnvironment, near_radius) == 0xe0);
static_assert(offsetof(CascadeEnvironment, near_redraw) == 0xe4);
static_assert(offsetof(CascadeEnvironment, near_depth) == 0xe8);
static_assert(offsetof(CascadeEnvironment, far_fixed) == 0xec);
static_assert(offsetof(CascadeEnvironment, far_centre) == 0xf0);
static_assert(offsetof(CascadeEnvironment, far_radius) == 0x100);
static_assert(offsetof(CascadeEnvironment, far_redraw) == 0x104);
static_assert(offsetof(CascadeEnvironment, far_depth) == 0x108);
static_assert(offsetof(CascadeEnvironment, cascade_blend_wanted) == 0x10c);
static_assert(offsetof(CascadeEnvironment, drop_stored) == 0x110);
static_assert(offsetof(CascadeEnvironment, shadow_size) == 0x114);
static_assert(sizeof(CascadeEnvironment) == 0x120);

struct StoredShadow {
    u8 unused_000[0x84];
    u32 size; ///< in texels
};
static_assert(offsetof(StoredShadow, size) == 0x84);

} // namespace Core::Binding
