// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: ai. Known only from what our own code in port/arico does with them.

#pragma once

#include <array>
#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/physics_world.h"

namespace Core::Binding {

/// an object of the engine's task list
struct TaskObject {
    u8 unused_000[0x10];
    u32 name;
};
static_assert(offsetof(TaskObject, name) == 0x10);

struct AiManager {
    u8 unused_000[0x10];
    u64 to_file; ///< first new entity to take in
    u64 parked; ///< first entity only the manager still holds
    u64 live; ///< first live entity
    GameArray entities; ///< the live ones again, as an array
    u32 live_count;
    u32 file_lock; ///< spin lock of to_file
    u8 unused_048[0x878];
    u64 contact_groups;
    u8 unused_8c8[0x38];
    u64 stepped_part;
    u64 contact_context; ///< the ContactContext
};
static_assert(offsetof(AiManager, to_file) == 0x10);
static_assert(offsetof(AiManager, parked) == 0x18);
static_assert(offsetof(AiManager, live) == 0x20);
static_assert(offsetof(AiManager, entities) == 0x28);
static_assert(offsetof(AiManager, live_count) == 0x40);
static_assert(offsetof(AiManager, file_lock) == 0x44);
static_assert(offsetof(AiManager, contact_groups) == 0x8c0);
static_assert(offsetof(AiManager, stepped_part) == 0x900);
static_assert(offsetof(AiManager, contact_context) == 0x908);

/// a character's AI or a ProbeGrid
struct AiEntity {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x1c];
    u64 node; ///< the SceneNode it steers
    u32 enabled;
    u8 unused_034[0x4];
    ListLink link;
    u8 unused_048[0x3f8];
    u32 has_work; ///< characters only: 0 = nothing to do this step
    u8 unused_444[0x4];
    u32 job_sync; ///< what its job is waited for with
};
static_assert(offsetof(AiEntity, references) == 0x8);
static_assert(offsetof(AiEntity, node) == 0x28);
static_assert(offsetof(AiEntity, enabled) == 0x30);
static_assert(offsetof(AiEntity, link) == 0x38);
static_assert(offsetof(AiEntity, has_work) == 0x440);
static_assert(offsetof(AiEntity, job_sync) == 0x448);

/// The contact kinds the step empties before it finds the contacts anew: where the game keeps the number of each
inline constexpr std::array<u64, 10> ContactKindsToReset{0x06892794, 0x06892798, 0x068927a0, 0x068927a4, 0x068927a8, 0x068927ac, 0x068927b0,
                                                         0x068927b4, 0x068927b8, 0x068927bc};

struct ContactContext {
    u8 unused_000[0x20];
    GameArray contacts; ///< ContactKind entries, one per contact of the step
    u64 sink; ///< takes the contact actions
    GameArray nodes; ///< ContactNode entries
};
static_assert(offsetof(ContactContext, contacts) == 0x20);
static_assert(offsetof(ContactContext, sink) == 0x38);
static_assert(offsetof(ContactContext, nodes) == 0x40);

struct ContactKind {
    u32 kind;
    u32 chain_id; ///< name of the other object
};
static_assert(offsetof(ContactKind, kind) == 0x0);
static_assert(offsetof(ContactKind, chain_id) == 0x4);
static_assert(sizeof(ContactKind) == 0x8);

/// a SceneNode with a contact kind
struct ContactNode {
    u8 unused_000[0x38];
    u64 parent;
    u8 unused_040[0x210];
    GameArray names;
    u8 unused_268[0x24];
    u32 contact_kind;
};
static_assert(offsetof(ContactNode, parent) == 0x38);
static_assert(offsetof(ContactNode, names) == 0x250);
static_assert(offsetof(ContactNode, contact_kind) == 0x28c);

struct ContactComponent {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode
    u8 unused_030[0x310];
    u64 settings; ///< the ContactSettings
    u8 unused_348[0xb8];
    GameArray markers;
    u8 unused_418[0x6c];
    u8 is_held;
    u8 unused_485[0x557];
    u8 is_ignored;
};
static_assert(offsetof(ContactComponent, node) == 0x28);
static_assert(offsetof(ContactComponent, settings) == 0x340);
static_assert(offsetof(ContactComponent, markers) == 0x400);
static_assert(offsetof(ContactComponent, is_held) == 0x484);
static_assert(offsetof(ContactComponent, is_ignored) == 0x9dc);

struct ContactSettings {
    u8 unused_000[0x24];
    u32 kind;
    GameArray first_keys; ///< an object with one of these keys takes no contact action; the same for the next two
    u8 unused_040[0x30];
    GameArray second_keys;
    GameArray third_keys;
};
static_assert(offsetof(ContactSettings, kind) == 0x24);
static_assert(offsetof(ContactSettings, first_keys) == 0x28);
static_assert(offsetof(ContactSettings, second_keys) == 0x70);
static_assert(offsetof(ContactSettings, third_keys) == 0x88);

struct ChainHolder {
    u8 unused_000[0x240];
    u64 targets; ///< address of a list of objects
    u8 unused_248[0x270];
    u64 name_buckets[0x40]; ///< chains of NameBucketEntry records
};
static_assert(offsetof(ChainHolder, targets) == 0x240);
static_assert(offsetof(ChainHolder, name_buckets) == 0x4b8);

struct NameBucketEntry {
    u32 key;
    u32 second_key;
    s32 index; ///< place in targets
    u8 unused_00c[0x4];
    u64 next;
};
static_assert(offsetof(NameBucketEntry, key) == 0x0);
static_assert(offsetof(NameBucketEntry, second_key) == 0x4);
static_assert(offsetof(NameBucketEntry, index) == 0x8);
static_assert(offsetof(NameBucketEntry, next) == 0x10);

struct ControllerSet {
    u8 unused_000[0x10];
    GameArray awake; ///< Controller entries
    GameArray asleep; ///< Controller entries
};
static_assert(offsetof(ControllerSet, awake) == 0x10);
static_assert(offsetof(ControllerSet, asleep) == 0x28);

struct Controller {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode
    u8 unused_030[0xc];
    s32 awake_place; ///< place in the awake list, -1 = not in it
    s32 asleep_place; ///< place in the asleep list, -1 = not in it
};
static_assert(offsetof(Controller, node) == 0x28);
static_assert(offsetof(Controller, awake_place) == 0x3c);
static_assert(offsetof(Controller, asleep_place) == 0x40);

struct AiWorld {
    u8 unused_000[0x8c8];
    u64 player;
    u8 unused_8d0[0x28];
    u64 trico_tail; ///< the TailRecord
};
static_assert(offsetof(AiWorld, player) == 0x8c8);
static_assert(offsetof(AiWorld, trico_tail) == 0x8f8);

/// the manager of the soldiers, which tells the boy whether they see him
struct SoldierManager {
    u8 unused_000[0x8];
    u64 boy; ///< address of the boy's component
    u8 unused_010[0x34];
    float clock; ///< seconds
    u8 unused_048[0xf0];
    u8 boy_found; ///< 0: BoyLostMessage holds
    u8 boy_found_by_any; ///< 0: BoyLostByAllMessage holds
};
static_assert(offsetof(SoldierManager, boy) == 0x8);
static_assert(offsetof(SoldierManager, clock) == 0x44);
static_assert(offsetof(SoldierManager, boy_found) == 0x138);
static_assert(offsetof(SoldierManager, boy_found_by_any) == 0x139);

/// what a soldier keeps for its behaviour
struct SoldierData {
    u8 unused_000[0x360];
    s32 turn_updates_left; ///< updates until a turn to a new direction is over
};
static_assert(offsetof(SoldierData, turn_updates_left) == 0x360);

} // namespace Core::Binding
