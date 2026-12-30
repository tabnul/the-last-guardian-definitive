// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: tile targets. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// the targets and helpers that belong to one ViewOutput
struct TileTargets {
    u64 target_sets[5]; ///< TargetSet: G-buffer, lighting, second lighting, output, shadow mask
    u64 depth_targets[2]; ///< used in turn
    u64 tile_buffers; ///< the TileBuffers
    u64 volume_list; ///< the VolumeList
    u64 post; ///< the PostTargets
    u64 occlusion_history; ///< the OcclusionHistory
    u8 setup_flags[4]; ///< bit 8: no velocity target
    u32 filter_flags;
};
static_assert(offsetof(TileTargets, target_sets) == 0x0);
static_assert(offsetof(TileTargets, depth_targets) == 0x28);
static_assert(offsetof(TileTargets, tile_buffers) == 0x38);
static_assert(offsetof(TileTargets, volume_list) == 0x40);
static_assert(offsetof(TileTargets, post) == 0x48);
static_assert(offsetof(TileTargets, occlusion_history) == 0x50);
static_assert(offsetof(TileTargets, setup_flags) == 0x58);
static_assert(offsetof(TileTargets, filter_flags) == 0x5c);
static_assert(sizeof(TileTargets) == 0x60);

struct VolumeListTarget {
    u8 unused_000[0x90];
    u64 texture;
};
static_assert(offsetof(VolumeListTarget, texture) == 0x90);

} // namespace Core::Binding
