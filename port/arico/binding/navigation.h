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

/// the path mesh the nearest polygon is searched in: a grid of tiles
struct NavGrid {
    u8 unused_000[0x1c];
    float origin[3];
    float tile_width;
    float tile_depth;
    u8 unused_030[0x8];
    u32 lookup_mask; ///< of the place of a cell in the lookup
    u8 unused_03c[0x4];
    u64 lookup; ///< address of the addresses of the first NavTile of each chain
    u8 unused_048[0x8];
    u64 tiles; ///< address of the tiles
};
static_assert(offsetof(NavGrid, origin) == 0x1c);
static_assert(offsetof(NavGrid, tile_width) == 0x28);
static_assert(offsetof(NavGrid, tile_depth) == 0x2c);
static_assert(offsetof(NavGrid, lookup_mask) == 0x38);
static_assert(offsetof(NavGrid, lookup) == 0x40);
static_assert(offsetof(NavGrid, tiles) == 0x50);

/// one tile of a NavGrid
struct NavTile {
    u32 salt; ///< goes on whenever the tile is removed
    u8 unused_004[0x4];
    u64 header; ///< address of the NavTileHeader; 0: none
    u64 polygons; ///< address of the NavPolygons
    u8 unused_018[0x48];
    u64 next; ///< address of the next tile of the same lookup chain
};
static_assert(offsetof(NavTile, header) == 0x8);
static_assert(offsetof(NavTile, polygons) == 0x10);
static_assert(offsetof(NavTile, next) == 0x60);

struct NavTileHeader {
    u8 unused_000[0x8];
    s32 cell_x;
    s32 cell_y;
    u8 unused_010[0x8];
    s32 polygon_count;
};
static_assert(offsetof(NavTileHeader, cell_x) == 0x8);
static_assert(offsetof(NavTileHeader, cell_y) == 0xc);
static_assert(offsetof(NavTileHeader, polygon_count) == 0x18);

struct NavPolygon {
    u8 unused_000[0x1f];
    u8 area_and_type; ///< what a search's filter reads
};
static_assert(offsetof(NavPolygon, area_and_type) == 0x1f);
static_assert(sizeof(NavPolygon) == 0x20);

/// which polygons a search may answer with
struct NavFilter {
    u8 unused_000[0x100];
    u64 include_flags;
    u64 exclude_flags;
};
static_assert(offsetof(NavFilter, include_flags) == 0x100);
static_assert(offsetof(NavFilter, exclude_flags) == 0x108);

} // namespace Core::Binding
