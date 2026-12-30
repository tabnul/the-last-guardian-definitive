// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: region. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct RegionRequest {
    u64 region; ///< address of the Region
    u32 load; ///< set: load; clear: unload
    u8 unused_00c[0x4];
};
static_assert(offsetof(RegionRequest, region) == 0x0);
static_assert(offsetof(RegionRequest, load) == 0x8);
static_assert(sizeof(RegionRequest) == 0x10);

struct Region {
    u8 unused_000[0x24];
    u32 state; ///< 0 unloaded, 2 ready, 3 connected
    u8 unused_028[0x4];
    u32 name; ///< interned name
    u8 unused_030[0x8];
    GameArray sub_parts; ///< addresses
    GameArray object_names; ///< interned names
    u64 object_slots; ///< address of an array of u32, one for each of object_names
    u8 unused_070[0x10];
    GameArray connected_names; ///< interned names
    u64 connected_slots; ///< address of an array of u32, one for each of connected_names
    u8 unused_0a0[0x28];
    u64 emptied_part;
    u8 unused_0d0[0x10];
    GameArray parts; ///< addresses of RegionPart
    u32 load_wanted;
    u8 unused_0fc[0x4];
    u32 loaded_part;
    u32 reload_wanted;
    u8 unused_108[0x10];
    u64 root_node; ///< address of the SceneNode
    u64 object_holder; ///< address of the RegionObjects
    GameArray held_objects;
};
static_assert(offsetof(Region, state) == 0x24);
static_assert(offsetof(Region, name) == 0x2c);
static_assert(offsetof(Region, sub_parts) == 0x38);
static_assert(offsetof(Region, object_names) == 0x50);
static_assert(offsetof(Region, object_slots) == 0x68);
static_assert(offsetof(Region, connected_names) == 0x80);
static_assert(offsetof(Region, connected_slots) == 0x98);
static_assert(offsetof(Region, emptied_part) == 0xc8);
static_assert(offsetof(Region, parts) == 0xe0);
static_assert(offsetof(Region, load_wanted) == 0xf8);
static_assert(offsetof(Region, loaded_part) == 0x100);
static_assert(offsetof(Region, reload_wanted) == 0x104);
static_assert(offsetof(Region, root_node) == 0x118);
static_assert(offsetof(Region, object_holder) == 0x120);
static_assert(offsetof(Region, held_objects) == 0x128);

struct RegionPart {
    u8 unused_000[0x48];
    u64 components; ///< address of the array of addresses
    u32 component_count;
};
static_assert(offsetof(RegionPart, components) == 0x48);
static_assert(offsetof(RegionPart, component_count) == 0x50);

/// holds the objects that are no nodes
struct RegionObjects {
    u8 unused_000[0x80];
    GameArray objects; ///< addresses
};
static_assert(offsetof(RegionObjects, objects) == 0x80);

/// the component that says which region a node came with
struct RegionTag {
    u8 unused_000[0x54];
    u32 kind_name; ///< interned name
    u32 region_name; ///< interned name
};
static_assert(offsetof(RegionTag, kind_name) == 0x54);
static_assert(offsetof(RegionTag, region_name) == 0x58);

} // namespace Core::Binding
