// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: physics world. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/recursive_lock.h"

namespace Core::Binding {

/// one kind of physics object: waiting, leaving and kept ones
struct PhysicsRoster {
    u64 to_file; ///< first entry to take in
    u64 to_drop; ///< first entry to let go
    u64 kept; ///< first kept entry
    GameArray entries; ///< the kept ones again, as an array
    u32 entry_count;
    u32 file_lock; ///< spin lock of to_file
};
static_assert(offsetof(PhysicsRoster, to_file) == 0x0);
static_assert(offsetof(PhysicsRoster, to_drop) == 0x8);
static_assert(offsetof(PhysicsRoster, kept) == 0x10);
static_assert(offsetof(PhysicsRoster, entries) == 0x18);
static_assert(offsetof(PhysicsRoster, entry_count) == 0x30);
static_assert(offsetof(PhysicsRoster, file_lock) == 0x34);
static_assert(sizeof(PhysicsRoster) == 0x38);

/// here only its commands and its smoothing of the frame step
struct PhysicsManager {
    u8 unused_000[0x20];
    u64 update_callback; ///< function told every update, 0 = none
    u64 begin_callback; ///< function told at every begin, 0 = none
    PhysicsRoster rosters[0xa]; ///< [1] = characters, [6] = bodies
    u64 world_source; ///< what the physics world is made from (WorldSource), 0 = none
    u64 world; ///< the PhysicsWorld, 0 = none
    GameArray stepped_objects; ///< told at the begin and at the end of a step
    GameArray begin_objects; ///< told only at the begin
    GameArray character_shapes; ///< GroupedShape entries
    u8 unused_2b8[0x78];
    u64 mutex;
    u64 lock_owner; ///< thread that holds the mutex
    u32 lock_depth;
    u8 unused_344[0x4];
    RecursiveLock command_lock; ///< guards the commands below
    u32 read_lock; ///< readers count themselves in; the step takes it alone
    u8 unused_364[0x4];
    u64 allocator; ///< the thread's allocator while a step runs
    u64 world_maker; ///< object that makes and removes worlds and shapes
    u8 unused_378[0x10];
    u64 command_data; ///< the buffer of commands for the physics side
    u32 command_bytes; ///< used part of command_data; the code reads it together with command_capacity
    u32 command_capacity;
    u8 unused_398[0x4];
    float step_time; ///< the step it gave last
    float smooth_frame_time; ///< seconds
    u8 unused_3a4[0x10];
    u32 in_step; ///< 1 from the begin to the end of a step
    u32 step_value; ///< handed on in the step description
    u32 phases_done;
    u8 unused_3c0[0x8];
    GameArray characters; ///< all PhysicsCharacter entries
};
static_assert(offsetof(PhysicsManager, update_callback) == 0x20);
static_assert(offsetof(PhysicsManager, begin_callback) == 0x28);
static_assert(offsetof(PhysicsManager, rosters) == 0x30);
static_assert(offsetof(PhysicsManager, world_source) == 0x260);
static_assert(offsetof(PhysicsManager, world) == 0x268);
static_assert(offsetof(PhysicsManager, stepped_objects) == 0x270);
static_assert(offsetof(PhysicsManager, begin_objects) == 0x288);
static_assert(offsetof(PhysicsManager, character_shapes) == 0x2a0);
static_assert(offsetof(PhysicsManager, mutex) == 0x330);
static_assert(offsetof(PhysicsManager, lock_owner) == 0x338);
static_assert(offsetof(PhysicsManager, lock_depth) == 0x340);
static_assert(offsetof(PhysicsManager, command_lock) == 0x348);
static_assert(offsetof(PhysicsManager, read_lock) == 0x360);
static_assert(offsetof(PhysicsManager, allocator) == 0x368);
static_assert(offsetof(PhysicsManager, world_maker) == 0x370);
static_assert(offsetof(PhysicsManager, command_data) == 0x388);
static_assert(offsetof(PhysicsManager, command_bytes) == 0x390);
static_assert(offsetof(PhysicsManager, command_capacity) == 0x394);
static_assert(offsetof(PhysicsManager, step_time) == 0x39c);
static_assert(offsetof(PhysicsManager, smooth_frame_time) == 0x3a0);
static_assert(offsetof(PhysicsManager, in_step) == 0x3b4);
static_assert(offsetof(PhysicsManager, step_value) == 0x3b8);
static_assert(offsetof(PhysicsManager, phases_done) == 0x3bc);
static_assert(offsetof(PhysicsManager, characters) == 0x3c8);

/// place of an entry in one of the engine's linked lists
struct ListLink {
    u64 next; ///< the next entry (the record, not its link)
    u64 previous_slot; ///< address of what points at this entry: the list's head or the entry before
};
static_assert(offsetof(ListLink, next) == 0x0);
static_assert(offsetof(ListLink, previous_slot) == 0x8);
static_assert(sizeof(ListLink) == 0x10);

struct WorldSource {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x14];
    u32 to_make; ///< set to 0 when its world is made
};
static_assert(offsetof(WorldSource, references) == 0x8);
static_assert(offsetof(WorldSource, to_make) == 0x20);

struct PhysicsWorld {
    u8 unused_000[0x20];
    u64 bodies; ///< 0 = an empty world, which is removed
    u8 unused_028[0x10];
    u64 collision_world; ///< the CollisionWorld its shapes are in
};
static_assert(offsetof(PhysicsWorld, bodies) == 0x20);
static_assert(offsetof(PhysicsWorld, collision_world) == 0x38);

struct PhysicsCharacter {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x2c];
    ListLink link;
    u64 shape; ///< its GroupedShape
    u8 unused_050[0x84];
    u32 next_phase;
    u32 phase; ///< characters of one phase run together
    u32 skip_marks[2]; ///< both 0 = the character takes part
};
static_assert(offsetof(PhysicsCharacter, references) == 0x8);
static_assert(offsetof(PhysicsCharacter, link) == 0x38);
static_assert(offsetof(PhysicsCharacter, shape) == 0x48);
static_assert(offsetof(PhysicsCharacter, next_phase) == 0xd4);
static_assert(offsetof(PhysicsCharacter, phase) == 0xd8);
static_assert(offsetof(PhysicsCharacter, skip_marks) == 0xdc);

/// a JobRecord whose payload is one character's step
struct CharacterJob {
    u8 unused_000[0x40];
    u64 character;
    u32 step_time;
};
static_assert(offsetof(CharacterJob, character) == 0x40);
static_assert(offsetof(CharacterJob, step_time) == 0x48);

/// a collision shape and its place in a group of shapes
struct GroupedShape {
    u8 unused_000[0x8];
    u32 index; ///< place in the group
    u8 unused_00c[0x4];
    u64 group; ///< the GameArray of shapes
    u8 unused_018[0x8];
    u64 character; ///< the PhysicsCharacter it belongs to, 0 = none
};
static_assert(offsetof(GroupedShape, index) == 0x8);
static_assert(offsetof(GroupedShape, group) == 0x10);
static_assert(offsetof(GroupedShape, character) == 0x20);

/// what every entry of a PhysicsRoster has
struct RosterEntry {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0xa];
    u8 state_bits;
    u8 unused_017[0x9];
    u32 step_marks; ///< bit 0 = marked in this step, bit 1 = marked in the step before
    u8 unused_024[0x4];
    ListLink link;
};
static_assert(offsetof(RosterEntry, references) == 0x8);
static_assert(offsetof(RosterEntry, state_bits) == 0x16);
static_assert(offsetof(RosterEntry, step_marks) == 0x20);
static_assert(offsetof(RosterEntry, link) == 0x28);

struct RagdollManager {
    u8 unused_000[0x8];
    GameArray ragdolls;
};
static_assert(offsetof(RagdollManager, ragdolls) == 0x8);

struct Ragdoll {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0xa];
    u8 state_bits; ///< bit 1 = finished
    u8 unused_017[0x11];
    u64 owner; ///< the SceneNode it moves
    u8 unused_030[0x4];
    u32 body_marks[2]; ///< both not 0 = it has a body
    u32 skip_post; ///< not 0: left out after the physics step
    u8 unused_040[0x4];
    u8 hold_bits; ///< 1 = no start, 2 = no step before the physics, 4 = no step after it
};
static_assert(offsetof(Ragdoll, references) == 0x8);
static_assert(offsetof(Ragdoll, state_bits) == 0x16);
static_assert(offsetof(Ragdoll, owner) == 0x28);
static_assert(offsetof(Ragdoll, body_marks) == 0x34);
static_assert(offsetof(Ragdoll, skip_post) == 0x3c);
static_assert(offsetof(Ragdoll, hold_bits) == 0x44);

/// what the entries of rosters[6] and rosters[8] have on top of a RosterEntry, and their shapes on top of a GroupedShape; the entries
/// of rosters[7] are PhysicsCharacters
struct RosterSixEntry {
    u8 unused_000[0x38];
    u64 shape; ///< its shape, 0 = none
};
static_assert(offsetof(RosterSixEntry, shape) == 0x38);

struct RosterSixShape {
    u8 unused_000[0x18];
    u64 owner; ///< the entry it belongs to, 0 = none
};
static_assert(offsetof(RosterSixShape, owner) == 0x18);

struct RosterEightEntry {
    u8 unused_000[0x40];
    u64 shape; ///< its shape, 0 = none
};
static_assert(offsetof(RosterEightEntry, shape) == 0x40);

struct RosterEightShape {
    u8 unused_000[0x20];
    u64 owner; ///< the entry it belongs to, 0 = none
};
static_assert(offsetof(RosterEightShape, owner) == 0x20);

/// what the entries of rosters[0] have where the walk at the end of the physics step looks
struct HitTestEntry {
    u8 unused_000[0x28];
    u64 owner; ///< the SceneNode it belongs to, 0 = none
    u8 unused_030[0x8];
    ListLink link;
    u8 unused_048[0x8];
    s32 test_state; ///< 1 = it can be tested
    u8 unused_054[0x4];
    s32 target_mask; ///< 0 = nothing to test against
    u8 unused_05c[0x4];
    u8 test_bits; ///< 0x20 = wants the test
};
static_assert(offsetof(HitTestEntry, owner) == 0x28);
static_assert(offsetof(HitTestEntry, link) == 0x38);
static_assert(offsetof(HitTestEntry, test_state) == 0x50);
static_assert(offsetof(HitTestEntry, target_mask) == 0x58);
static_assert(offsetof(HitTestEntry, test_bits) == 0x60);

} // namespace Core::Binding
