// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: scene node. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// a placed object of the world; lights, cameras, occluders, bones and spawners start with these fields
struct SceneNode {
    u64 functions; ///< address of the function table
    u32 references;
    u32 name; ///< interned name
    u8 unused_010[0x6];
    u16 state_bits; ///< bit 1: marked for this frame, bit 2: can be found by its name, selectable
    u64 class_record; ///< address of the class record
    u32 dirty_bits; ///< values changed since the last update; bit 0: moved
    u8 state_flags[4]; ///< byte 0: bit 0 live in the world, bit 1 spawned, bit 4 no frustum test; byte 1: bit 3 to be detached
    u32 node_count; ///< nodes below this one
    u32 place_lock; ///< not 0 while its placement is being made
    u32 component_lock; ///< readers of components count themselves in
    u8 unused_034[0x4];
    u64 parent; ///< the SceneNode it hangs on, 0 = none
    GameArray children; ///< addresses of SceneNode
    GameArray components; ///< addresses of ObjectComponent
    float local_to_world[0x10]; ///< rows; the translation is the last one
    float world_to_local[0x10]; ///< the inverse of local_to_world; a sun's direction is its third column
    float local_position[4]; ///< relative to its parent, like the next two
    float local_scale[4];
    float local_rotation[4];
    float position[4];
    float scale[4];
    float rotation[4];
    u8 unused_150[0x20];
    float world_box_low[4];
    float world_box_high[4];
    float world_matrix[0x10];
    float previous_world_matrix[0x10]; ///< the last frame's
    u32 part_name; ///< interned name of the model part
    u8 unused_214[0x4];
    s32 region;
    u32 shown; ///< not 0: visible in the scene
    s32 shown_region; ///< region whose nodes below are shown; -1: as this node
    u32 handed_step; ///< frame_number at the last hand-over of local_to_world to world_matrix
    u8 unused_228[0x4];
    u32 write_lock; ///< 0x10000 while held
    u64 box_maker; ///< not 0: something makes its box, so the box is made at every step
    u8 unused_238[0x9];
    u8 update_flags; ///< bit 0x40: left out of the update
    u8 unused_242[0x5e];
    u8 item_bits; ///< bit 8 keeps the item out of the view
};
static_assert(offsetof(SceneNode, functions) == 0x0);
static_assert(offsetof(SceneNode, references) == 0x8);
static_assert(offsetof(SceneNode, name) == 0xc);
static_assert(offsetof(SceneNode, state_bits) == 0x16);
static_assert(offsetof(SceneNode, class_record) == 0x18);
static_assert(offsetof(SceneNode, dirty_bits) == 0x20);
static_assert(offsetof(SceneNode, state_flags) == 0x24);
static_assert(offsetof(SceneNode, node_count) == 0x28);
static_assert(offsetof(SceneNode, place_lock) == 0x2c);
static_assert(offsetof(SceneNode, component_lock) == 0x30);
static_assert(offsetof(SceneNode, parent) == 0x38);
static_assert(offsetof(SceneNode, children) == 0x40);
static_assert(offsetof(SceneNode, components) == 0x58);
static_assert(offsetof(SceneNode, local_to_world) == 0x70);
static_assert(offsetof(SceneNode, world_to_local) == 0xb0);
static_assert(offsetof(SceneNode, local_position) == 0xf0);
static_assert(offsetof(SceneNode, local_scale) == 0x100);
static_assert(offsetof(SceneNode, local_rotation) == 0x110);
static_assert(offsetof(SceneNode, position) == 0x120);
static_assert(offsetof(SceneNode, scale) == 0x130);
static_assert(offsetof(SceneNode, rotation) == 0x140);
static_assert(offsetof(SceneNode, world_box_low) == 0x170);
static_assert(offsetof(SceneNode, world_box_high) == 0x180);
static_assert(offsetof(SceneNode, world_matrix) == 0x190);
static_assert(offsetof(SceneNode, previous_world_matrix) == 0x1d0);
static_assert(offsetof(SceneNode, part_name) == 0x210);
static_assert(offsetof(SceneNode, region) == 0x218);
static_assert(offsetof(SceneNode, shown) == 0x21c);
static_assert(offsetof(SceneNode, shown_region) == 0x220);
static_assert(offsetof(SceneNode, handed_step) == 0x224);
static_assert(offsetof(SceneNode, write_lock) == 0x22c);
static_assert(offsetof(SceneNode, box_maker) == 0x230);
static_assert(offsetof(SceneNode, update_flags) == 0x241);
static_assert(offsetof(SceneNode, item_bits) == 0x2a0);

/// an object that belongs to a node
struct NodeObject {
    u64 functions; ///< address of the function table
    u32 references;
    u8 unused_00c[0xa];
    u8 state_bits;
    u8 unused_017[0xd];
    u8 tick_bits; ///< bit 0: it is told the frame time
    u8 unused_025[0x3];
    u64 owner_node; ///< address of the SceneNode
    u32 active;
    u8 unused_034[0x34];
    u64 body;
};
static_assert(offsetof(NodeObject, functions) == 0x0);
static_assert(offsetof(NodeObject, references) == 0x8);
static_assert(offsetof(NodeObject, state_bits) == 0x16);
static_assert(offsetof(NodeObject, tick_bits) == 0x24);
static_assert(offsetof(NodeObject, owner_node) == 0x28);
static_assert(offsetof(NodeObject, active) == 0x30);
static_assert(offsetof(NodeObject, body) == 0x68);

} // namespace Core::Binding
