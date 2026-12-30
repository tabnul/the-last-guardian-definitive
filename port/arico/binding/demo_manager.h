// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: demo manager. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/object_lists.h"

namespace Core::Binding {

struct DemoManager {
    u8 unused_000[0xa0];
    ObjectLists demos;
    GameArray linked_actors; ///< addresses of LinkedActor
    GameArray named_slots; ///< addresses of NamedSlot
    u8 unused_108[0x28];
    u32 resource_names; ///< the map of resource names starts here
    u8 unused_134[0x4];
    u64 name_buckets[0x80]; ///< addresses of HashNode
    u8 unused_538[0x18];
    GameArray watched_objects; ///< WatchedObject entries
    u32 last_watched_count;
    u8 unused_56c[0x85c];
    u32 sequence_player; ///< the player of the sequences starts here
    u8 unused_dcc[0x2034];
    u32 world_runs; ///< what the player's controller was told last
    u32 world_run_forced;
    u8 unused_2e08[0x30];
    u32 player_name; ///< interned name
    u8 unused_2e3c[0x34];
    u64 player_entries; ///< address of the list handed to the sequence player
    u32 run_count;
    u8 unused_2e7c[0x14];
    u8 pause_bits; ///< bit 0: the demos are not looked at
    u8 unused_2e91[0x3];
    u8 run_bits; ///< bit 4: runs while time is stopped
};
static_assert(offsetof(DemoManager, demos) == 0xa0);
static_assert(offsetof(DemoManager, linked_actors) == 0xd8);
static_assert(offsetof(DemoManager, named_slots) == 0xf0);
static_assert(offsetof(DemoManager, resource_names) == 0x130);
static_assert(offsetof(DemoManager, name_buckets) == 0x138);
static_assert(offsetof(DemoManager, watched_objects) == 0x550);
static_assert(offsetof(DemoManager, last_watched_count) == 0x568);
static_assert(offsetof(DemoManager, sequence_player) == 0xdc8);
static_assert(offsetof(DemoManager, world_runs) == 0x2e00);
static_assert(offsetof(DemoManager, world_run_forced) == 0x2e04);
static_assert(offsetof(DemoManager, player_name) == 0x2e38);
static_assert(offsetof(DemoManager, player_entries) == 0x2e70);
static_assert(offsetof(DemoManager, run_count) == 0x2e78);
static_assert(offsetof(DemoManager, pause_bits) == 0x2e90);
static_assert(offsetof(DemoManager, run_bits) == 0x2e94);

struct Demo {
    u8 unused_000[0x24];
    u8 live_bits; ///< bit 0: live
    u8 unused_025[0x213];
    u64 next; ///< address of the next demo in its list
    u8 unused_240[0x20];
    u64 manager; ///< address of the DemoManager
    u8 unused_268[0xb8];
    u64 cut; ///< address of the DemoCut
    u8 unused_328[0x20];
    GameArray actors; ///< addresses of LinkedActor
    u8 unused_360[0xb0];
    u32 tick_state;
    u32 wants_tick;
};
static_assert(offsetof(Demo, live_bits) == 0x24);
static_assert(offsetof(Demo, next) == 0x238);
static_assert(offsetof(Demo, manager) == 0x260);
static_assert(offsetof(Demo, cut) == 0x320);
static_assert(offsetof(Demo, actors) == 0x348);
static_assert(offsetof(Demo, tick_state) == 0x410);
static_assert(offsetof(Demo, wants_tick) == 0x414);

struct DemoCut {
    u8 unused_000[0xe4];
    u8 cut_bits; ///< bit 0: runs
};
static_assert(offsetof(DemoCut, cut_bits) == 0xe4);

struct LinkedActor {
    u8 unused_000[0x24];
    u32 object_name; ///< interned name
    u8 unused_028[0x58];
    u64 object; ///< address of the live object with that name
};
static_assert(offsetof(LinkedActor, object_name) == 0x24);
static_assert(offsetof(LinkedActor, object) == 0x80);

struct NamedSlot {
    u8 unused_000[0x88];
    u32 name; ///< interned name
};
static_assert(offsetof(NamedSlot, name) == 0x88);

struct WatchedObject {
    u8 unused_000[0x8];
    u64 object; ///< address of a counted object
    u8 unused_010[0x8];
};
static_assert(offsetof(WatchedObject, object) == 0x8);
static_assert(sizeof(WatchedObject) == 0x18);

struct HashNode {
    u64 key;
    u8 unused_008[0x8];
    u64 value;
    u64 next; ///< address of the next node of the bucket
};
static_assert(offsetof(HashNode, key) == 0x0);
static_assert(offsetof(HashNode, value) == 0x10);
static_assert(offsetof(HashNode, next) == 0x18);

/// one entry of player_entries
struct DemoPlayerEntry {
    u8 unused_000[0x10];
    u32 name; ///< interned name, added to the sequence player
};
static_assert(offsetof(DemoPlayerEntry, name) == 0x10);

} // namespace Core::Binding
