// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: navigation. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/object_lists.h"

namespace Core::Binding {

struct PathManager {
    u8 unused_000[0x98];
    u32 state_bits; ///< bit 0: ready, bit 1: settings to be loaded
    u8 unused_09c[0x4];
    GameArray paths; ///< addresses of GamePath
    u8 unused_0b8[0x8];
    u32 settings_name; ///< interned name
    u8 unused_0c4[0xc];
    float run_time;
};
static_assert(offsetof(PathManager, state_bits) == 0x98);
static_assert(offsetof(PathManager, paths) == 0xa0);
static_assert(offsetof(PathManager, settings_name) == 0xc0);
static_assert(offsetof(PathManager, run_time) == 0xd0);

struct GamePath {
    u8 unused_000[0x24];
    u8 live_bits; ///< bit 0: live
};
static_assert(offsetof(GamePath, live_bits) == 0x24);

struct VolumeManager {
    u8 unused_000[0x98];
    ObjectLists volumes;
};
static_assert(offsetof(VolumeManager, volumes) == 0x98);

struct GameVolume {
    u8 unused_000[0x238];
    u64 next; ///< address of the next volume in its list
};
static_assert(offsetof(GameVolume, next) == 0x238);

struct NavmeshManager {
    u8 unused_000[0x98];
    GameArray meshes; ///< addresses of Navmesh
    u8 unused_0b0[0x18];
    GameArray blocking_bodies; ///< addresses, handed to the updater thread
    GameArray handed_meshes; ///< addresses, handed to the updater thread
    u32 updater_busy;
    u8 unused_0fc[0xc];
    u64 updater_semaphore;
};
static_assert(offsetof(NavmeshManager, meshes) == 0x98);
static_assert(offsetof(NavmeshManager, blocking_bodies) == 0xc8);
static_assert(offsetof(NavmeshManager, handed_meshes) == 0xe0);
static_assert(offsetof(NavmeshManager, updater_busy) == 0xf8);
static_assert(offsetof(NavmeshManager, updater_semaphore) == 0x108);

struct Navmesh {
    u8 unused_000[0x24];
    u8 live_bits; ///< bit 0: live
};
static_assert(offsetof(Navmesh, live_bits) == 0x24);

/// a physics body as the navigation looks at it
struct BlockingBody {
    u8 unused_000[0x28];
    u64 owner_node; ///< address of the SceneNode
    u32 active;
    u8 unused_034[0x24];
    u64 shape; ///< low half: the shape, 0 for none; bit 61: moving
    u8 unused_060[0x3];
    u8 motion_bits; ///< bit 5: blocks the navigation
    u8 unused_064[0x46];
    u8 blocking_bits; ///< bits 0 to 2: blocks the navigation
};
static_assert(offsetof(BlockingBody, owner_node) == 0x28);
static_assert(offsetof(BlockingBody, active) == 0x30);
static_assert(offsetof(BlockingBody, shape) == 0x58);
static_assert(offsetof(BlockingBody, motion_bits) == 0x63);
static_assert(offsetof(BlockingBody, blocking_bits) == 0xaa);

} // namespace Core::Binding
