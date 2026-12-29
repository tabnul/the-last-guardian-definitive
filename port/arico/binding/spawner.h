// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: spawner. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct SwayPhase {
    u8 unused_000[0x34];
    float phase_speed[2];
    u8 unused_03c[0x8];
    float phase[2];
};
static_assert(offsetof(SwayPhase, phase_speed) == 0x34);
static_assert(offsetof(SwayPhase, phase) == 0x44);

/// starts with the fields of SceneNode
struct Spawner {
    u8 unused_000[0x150];
    float local_box_low[4];
    float local_box_high[4];
    u8 unused_170[0xc8];
    u32 spawner_flags; ///< bit 0: off, bit 1: paused
    u8 unused_23c[0x4];
    float age;
    u8 unused_244[0x4];
    u64 sway_phase; ///< address of its SwayPhase, or 0
    u64 children; ///< address of a list of SpawnerChild addresses
    u8 unused_258[0x10];
    GameArray spawned_objects; ///< addresses of counted SpawnedObject
};
static_assert(offsetof(Spawner, local_box_low) == 0x150);
static_assert(offsetof(Spawner, local_box_high) == 0x160);
static_assert(offsetof(Spawner, spawner_flags) == 0x238);
static_assert(offsetof(Spawner, age) == 0x240);
static_assert(offsetof(Spawner, sway_phase) == 0x248);
static_assert(offsetof(Spawner, children) == 0x250);
static_assert(offsetof(Spawner, spawned_objects) == 0x268);

/// says what is spawned: how often, where to and how fast
struct SpawnerChild {
    u8 unused_000[0x24];
    float longest_wait;
    float shortest_wait;
    u8 unused_02c[0x10];
    float fade_time;
    u8 unused_040[0xc];
    float spin_speed[2];
    u8 unused_054[0xc];
    float second_spin_speed[2];
    u8 unused_068[0x8];
    float direction[3];
    float speed;
    float wait_left;
};
static_assert(offsetof(SpawnerChild, longest_wait) == 0x24);
static_assert(offsetof(SpawnerChild, shortest_wait) == 0x28);
static_assert(offsetof(SpawnerChild, fade_time) == 0x3c);
static_assert(offsetof(SpawnerChild, spin_speed) == 0x4c);
static_assert(offsetof(SpawnerChild, second_spin_speed) == 0x60);
static_assert(offsetof(SpawnerChild, direction) == 0x70);
static_assert(offsetof(SpawnerChild, speed) == 0x7c);
static_assert(offsetof(SpawnerChild, wait_left) == 0x80);

/// starts with the fields of SceneNode
struct SpawnedObject {
    u8 unused_000[0x238];
    float spin[4];
    u64 spawner; ///< address of its Spawner
    s32 child_index; ///< of the SpawnerChild that made it
    float fade; ///< up to the fade time inside the box, down to 0 outside
};
static_assert(offsetof(SpawnedObject, spin) == 0x238);
static_assert(offsetof(SpawnedObject, spawner) == 0x248);
static_assert(offsetof(SpawnedObject, child_index) == 0x250);
static_assert(offsetof(SpawnedObject, fade) == 0x254);

} // namespace Core::Binding
