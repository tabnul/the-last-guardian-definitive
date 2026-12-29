// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: bird sight. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// one direction of the grid
struct SightCell {
    s32 index;
    float distance;
    u8 unused_008[0x8];
    float direction[3];
    u8 unused_01c[0x4];
    u32 touched;
    u32 far_enough;
    u32 marks[2];
    s32 weight;
    u8 unused_034[0xc];
};
static_assert(offsetof(SightCell, index) == 0x0);
static_assert(offsetof(SightCell, distance) == 0x4);
static_assert(offsetof(SightCell, direction) == 0x10);
static_assert(offsetof(SightCell, touched) == 0x20);
static_assert(offsetof(SightCell, far_enough) == 0x24);
static_assert(offsetof(SightCell, marks) == 0x28);
static_assert(offsetof(SightCell, weight) == 0x30);
static_assert(sizeof(SightCell) == 0x40);

/// what the animation found in one direction
struct SightSample {
    u8 unused_000[0xc];
    float distance;
    u32 touched;
    u8 unused_014[0xc];
};
static_assert(offsetof(SightSample, distance) == 0xc);
static_assert(offsetof(SightSample, touched) == 0x10);
static_assert(sizeof(SightSample) == 0x20);

/// the animation's side of the grid
struct SightSource {
    u8 unused_000[0x20];
    float down_angle;
    float across_angle;
    float reach;
    u32 cells_across;
    u32 cells_down;
    u8 unused_034[0x4];
    u64 samples; ///< address of the first SightSample
    u8 unused_040[0x30e0];
    u8 sweep_nodes[0x750];
    u8 sweep_results[0x1e0];
    float sweep_limits[2];
};
static_assert(offsetof(SightSource, down_angle) == 0x20);
static_assert(offsetof(SightSource, across_angle) == 0x24);
static_assert(offsetof(SightSource, reach) == 0x28);
static_assert(offsetof(SightSource, cells_across) == 0x2c);
static_assert(offsetof(SightSource, cells_down) == 0x30);
static_assert(offsetof(SightSource, samples) == 0x38);
static_assert(offsetof(SightSource, sweep_nodes) == 0x3120);
static_assert(offsetof(SightSource, sweep_results) == 0x3870);
static_assert(offsetof(SightSource, sweep_limits) == 0x3a50);

/// a contact near the head
struct SightProbe {
    u8 unused_000[0x10];
    float centre[4];
    float radius;
    u8 unused_024[0xc];
};
static_assert(offsetof(SightProbe, centre) == 0x10);
static_assert(offsetof(SightProbe, radius) == 0x20);
static_assert(sizeof(SightProbe) == 0x30);

struct BirdSight {
    u8 unused_000[0x90];
    float far_distance; ///< a cell at least this deep is far enough
    u8 unused_094[0x2c];
    u64 cells; ///< address of the first SightCell
    u8 unused_0c8[0x8];
    float pose_position[4];
    float pose_rotation[4];
    float down_angle;
    s32 cells_down;
    float across_angle;
    s32 cells_across;
    float reach;
    u32 weights_ready;
    float cell_across_angle;
    float cell_down_angle;
    float half_across_angle;
    float half_down_angle;
    s32 cell_count;
    u8 unused_11c[0x4];
    float matrix[0x10]; ///< the pose's rotation
    u64 source; ///< address of the SightSource; 0 once used
    u64 sweep; ///< address of what the probing call sweeps; 0 once used
    float sweep_box[8];
    u8 unused_190[0xf0];
    u64 watched; ///< address of a SightTarget
    u8 unused_288[0x8];
    GameArray watchers; ///< of BirdWatcher
    u8 unused_2a8[0x718];
    GameArray probes; ///< SightProbe entries
};
static_assert(offsetof(BirdSight, far_distance) == 0x90);
static_assert(offsetof(BirdSight, cells) == 0xc0);
static_assert(offsetof(BirdSight, pose_position) == 0xd0);
static_assert(offsetof(BirdSight, pose_rotation) == 0xe0);
static_assert(offsetof(BirdSight, down_angle) == 0xf0);
static_assert(offsetof(BirdSight, cells_down) == 0xf4);
static_assert(offsetof(BirdSight, across_angle) == 0xf8);
static_assert(offsetof(BirdSight, cells_across) == 0xfc);
static_assert(offsetof(BirdSight, reach) == 0x100);
static_assert(offsetof(BirdSight, weights_ready) == 0x104);
static_assert(offsetof(BirdSight, cell_across_angle) == 0x108);
static_assert(offsetof(BirdSight, cell_down_angle) == 0x10c);
static_assert(offsetof(BirdSight, half_across_angle) == 0x110);
static_assert(offsetof(BirdSight, half_down_angle) == 0x114);
static_assert(offsetof(BirdSight, cell_count) == 0x118);
static_assert(offsetof(BirdSight, matrix) == 0x120);
static_assert(offsetof(BirdSight, source) == 0x160);
static_assert(offsetof(BirdSight, sweep) == 0x168);
static_assert(offsetof(BirdSight, sweep_box) == 0x170);
static_assert(offsetof(BirdSight, watched) == 0x280);
static_assert(offsetof(BirdSight, watchers) == 0x290);
static_assert(offsetof(BirdSight, probes) == 0x9c0);

struct BirdHeadOwner {
    u8 unused_000[0x28];
    u64 owner_node; ///< address of the SceneNode
    u8 unused_030[0x4b8];
    u64 sight; ///< address of the BirdSight
};
static_assert(offsetof(BirdHeadOwner, owner_node) == 0x28);
static_assert(offsetof(BirdHeadOwner, sight) == 0x4e8);

/// the object the watchers look at
struct SightTarget {
    u8 unused_000[0x1a0];
    float target[4]; ///< handed to each watcher
};
static_assert(offsetof(SightTarget, target) == 0x1a0);

struct BirdWatcher {
    u8 unused_000[0x50];
};
static_assert(sizeof(BirdWatcher) == 0x50);

} // namespace Core::Binding
