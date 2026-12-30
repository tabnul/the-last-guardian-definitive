// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: physics body. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/physics_world.h"

namespace Core::Binding {

/// the body component of an object
struct RigidBody {
    u8 unused_000[0xc];
    u32 name; ///< interned
    u8 unused_010[0x10];
    u8 change_marks; ///< values the physics side has to take over; bit 0 = enabled, bit 1 = the dampings, bit 4 = motion_kind
    u8 unused_021[0x7];
    u64 node; ///< the SceneNode it moves
    u32 live; ///< 0: the links let go of it
    u8 unused_034[0x24];
    u32 enabled;
    u8 unused_05c[0x50];
    u32 motion_kind; ///< 1 or 3 = moved by the physics
    u32 group_word;
    u8 unused_0b4[0x8];
    float first_damping; ///< a change sets change_marks bit 1
    u8 unused_0c0[0x4];
    float second_damping;
    u8 unused_0c8[0x68];
    float linear_velocity[4];
    float angular_velocity[4];
    u32 at_rest;
};
static_assert(offsetof(RigidBody, name) == 0xc);
static_assert(offsetof(RigidBody, change_marks) == 0x20);
static_assert(offsetof(RigidBody, node) == 0x28);
static_assert(offsetof(RigidBody, live) == 0x30);
static_assert(offsetof(RigidBody, enabled) == 0x58);
static_assert(offsetof(RigidBody, motion_kind) == 0xac);
static_assert(offsetof(RigidBody, group_word) == 0xb0);
static_assert(offsetof(RigidBody, first_damping) == 0xbc);
static_assert(offsetof(RigidBody, second_damping) == 0xc4);
static_assert(offsetof(RigidBody, linear_velocity) == 0x130);
static_assert(offsetof(RigidBody, angular_velocity) == 0x140);
static_assert(offsetof(RigidBody, at_rest) == 0x150);

/// App + 0xf78
struct BodyWatch {
    u8 unused_000[0x10];
    u64 mutex;
    u32 busy; ///< 1 while a step walks the groups
    u8 unused_01c[0x4];
    u64 to_file; ///< first BodyGroup to take in
    u64 to_drop; ///< first BodyGroup to let go
    u64 kept; ///< first kept BodyGroup
    GameArray groups; ///< the kept ones again, as an array
    u32 group_count;
    u32 file_lock; ///< spin lock of to_file
};
static_assert(offsetof(BodyWatch, mutex) == 0x10);
static_assert(offsetof(BodyWatch, busy) == 0x18);
static_assert(offsetof(BodyWatch, to_file) == 0x20);
static_assert(offsetof(BodyWatch, to_drop) == 0x28);
static_assert(offsetof(BodyWatch, kept) == 0x30);
static_assert(offsetof(BodyWatch, groups) == 0x38);
static_assert(offsetof(BodyWatch, group_count) == 0x50);
static_assert(offsetof(BodyWatch, file_lock) == 0x54);

struct BodyGroup {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x2c];
    ListLink link;
    u32 has_bodies;
    u32 request_bits; ///< 1 = start watching, 2 = started, 0x10 = switch the bodies on, 0x20 = switch them off
    GameArray bodies; ///< RigidBody entries
};
static_assert(offsetof(BodyGroup, references) == 0x8);
static_assert(offsetof(BodyGroup, link) == 0x38);
static_assert(offsetof(BodyGroup, has_bodies) == 0x48);
static_assert(offsetof(BodyGroup, request_bits) == 0x4c);
static_assert(offsetof(BodyGroup, bodies) == 0x50);

struct PenetrationSolver {
    u8 unused_000[0x10];
    GameArray entries; ///< PenetrationEntry entries
    GameArray pending; ///< entries to take in
};
static_assert(offsetof(PenetrationSolver, entries) == 0x10);
static_assert(offsetof(PenetrationSolver, pending) == 0x28);

struct PenetrationEntry {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x1c];
    u64 node; ///< the SceneNode, 0 = none
    u32 has_body; ///< 0 = the entry is dropped
    u32 wants_refresh;
    u8 unused_038[0x8];
    float rotation[4]; ///< the node's, as of before the step
    float position[4]; ///< the node's, as of before the step
    u32 ready; ///< 1 = rotation and position are set
};
static_assert(offsetof(PenetrationEntry, references) == 0x8);
static_assert(offsetof(PenetrationEntry, node) == 0x28);
static_assert(offsetof(PenetrationEntry, has_body) == 0x30);
static_assert(offsetof(PenetrationEntry, wants_refresh) == 0x34);
static_assert(offsetof(PenetrationEntry, rotation) == 0x40);
static_assert(offsetof(PenetrationEntry, position) == 0x50);
static_assert(offsetof(PenetrationEntry, ready) == 0x60);

} // namespace Core::Binding
