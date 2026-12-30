// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: small animals. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct SmallAnimalManager {
    u8 unused_000[0xd8];
    GameArray animals; ///< SmallAnimal addresses
    u8 unused_0f0[0x8];
    GameArray drawn_animals; ///< animals that add themselves to the draw list
    u64 draw_list; ///< AnimalDrawList
    GameArray flocks; ///< AnimalFlock addresses
    u32 visible_lock;
    u8 unused_134[0x4];
    GameArray visible_animals; ///< VisibleAnimal addresses
    GameArray refresh_queue; ///< objects whose state is set again
};
static_assert(offsetof(SmallAnimalManager, animals) == 0xd8);
static_assert(offsetof(SmallAnimalManager, drawn_animals) == 0xf8);
static_assert(offsetof(SmallAnimalManager, draw_list) == 0x110);
static_assert(offsetof(SmallAnimalManager, flocks) == 0x118);
static_assert(offsetof(SmallAnimalManager, visible_lock) == 0x130);
static_assert(offsetof(SmallAnimalManager, visible_animals) == 0x138);
static_assert(offsetof(SmallAnimalManager, refresh_queue) == 0x150);

struct SmallAnimal {
    u8 unused_000[0x28];
    u64 owner_node; ///< SceneNode
    u8 unused_030[0x150];
    u8 hidden;
};
static_assert(offsetof(SmallAnimal, owner_node) == 0x28);
static_assert(offsetof(SmallAnimal, hidden) == 0x180);

struct AnimalDrawList {
    u8 unused_000[0x10];
    GameArray boxes; ///< 32 bytes each
    u64 bounds; ///< the bounds start here; only passed on
    u32 has_content; ///< 0 = nothing to queue
};
static_assert(offsetof(AnimalDrawList, boxes) == 0x10);
static_assert(offsetof(AnimalDrawList, bounds) == 0x28);
static_assert(offsetof(AnimalDrawList, has_content) == 0x30);

struct AnimalFlock {
    u8 unused_000[0x10];
    float position[4];
    float direction[4];
    u8 unused_030[0x20];
    u8 placed;
};
static_assert(offsetof(AnimalFlock, position) == 0x10);
static_assert(offsetof(AnimalFlock, direction) == 0x20);
static_assert(offsetof(AnimalFlock, placed) == 0x50);

struct VisibleAnimal {
    u8 unused_000[0x10];
    float box[8]; ///< copied to the draw list when no instance is drawn
    float position[4];
    float position_offset[3];
    u8 unused_04c[0x4];
    u8 has_instance;
    u8 lit;
    u8 lit_pose_allowed;
    u8 plain_this_frame; ///< cleared with the next one in one 16-bit write
    u8 instance_this_frame;
    u8 unused_055[0x1b];
    float base_pose[0xf];
    u8 unused_0ac[0x4];
    u8 has_lit_pose;
    u8 unused_0b1[0xf];
    float lit_pose[0xf];
    u8 unused_0fc[0x24];
    u32 draw_index; ///< its box in the draw list, or the instance's model index
    u8 unused_124[0x4];
    u64 instance; ///< AnimalInstance
    u64 model; ///< model the instance takes over
};
static_assert(offsetof(VisibleAnimal, box) == 0x10);
static_assert(offsetof(VisibleAnimal, position) == 0x30);
static_assert(offsetof(VisibleAnimal, position_offset) == 0x40);
static_assert(offsetof(VisibleAnimal, has_instance) == 0x50);
static_assert(offsetof(VisibleAnimal, lit) == 0x51);
static_assert(offsetof(VisibleAnimal, lit_pose_allowed) == 0x52);
static_assert(offsetof(VisibleAnimal, plain_this_frame) == 0x53);
static_assert(offsetof(VisibleAnimal, instance_this_frame) == 0x54);
static_assert(offsetof(VisibleAnimal, base_pose) == 0x70);
static_assert(offsetof(VisibleAnimal, has_lit_pose) == 0xb0);
static_assert(offsetof(VisibleAnimal, lit_pose) == 0xc0);
static_assert(offsetof(VisibleAnimal, draw_index) == 0x120);
static_assert(offsetof(VisibleAnimal, instance) == 0x128);
static_assert(offsetof(VisibleAnimal, model) == 0x130);

struct AnimalInstance {
    u8 unused_000[0x10];
    u64 model; ///< counted object
    u8 unused_018[0x18];
    u64 constants; ///< the constant block starts here; only passed on
    u32 model_index;
};
static_assert(offsetof(AnimalInstance, model) == 0x10);
static_assert(offsetof(AnimalInstance, constants) == 0x30);
static_assert(offsetof(AnimalInstance, model_index) == 0x38);

/// a scene node read for its rotation at 0x140 (native_world.cpp adds the same place to the position)
struct TurnedNode {
    u8 unused_000[0x140];
    float turned_rotation[4];
};
static_assert(offsetof(TurnedNode, turned_rotation) == 0x140);

/// the block of constants one small animal is drawn with
struct AnimalConstants {
    float pose[0xf];
    u32 lit;
    float position[4];
    float centre[4];
    u8 unused_060[0x60];
    float fixed_values[8]; ///< the same for every animal
    u64 model_index;
    u8 unused_0e8[0x18];
};
static_assert(offsetof(AnimalConstants, pose) == 0x0);
static_assert(offsetof(AnimalConstants, lit) == 0x3c);
static_assert(offsetof(AnimalConstants, position) == 0x40);
static_assert(offsetof(AnimalConstants, centre) == 0x50);
static_assert(offsetof(AnimalConstants, fixed_values) == 0xc0);
static_assert(offsetof(AnimalConstants, model_index) == 0xe0);
static_assert(sizeof(AnimalConstants) == 0x100);

/// where a flock is put around Trico
struct FlockPlace {
    float offset[4];
    float direction[4];
};
static_assert(offsetof(FlockPlace, offset) == 0x0);
static_assert(offsetof(FlockPlace, direction) == 0x10);
static_assert(sizeof(FlockPlace) == 0x20);

/// bytes of one flock object
inline constexpr u32 FlockBytes = 0x140;

} // namespace Core::Binding
