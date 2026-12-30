// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: missions. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct MissionCommands {
    u8 unused_000[0x98];
    u64 links; ///< list of MissionLinkMessage
    u8 unused_0a0[0x10];
    GameArray link_records; ///< MissionLinkRecord entries
    GameArray groups; ///< GameArray entries of object addresses
    u8 unused_0e0[0x68];
    u64 blend_light; ///< LightNode the blend writes
    u64 blend_from; ///< LightNode
    u64 blend_to; ///< LightNode
    float blend_duration;
    float blend_time;
    GameArray break_commands; ///< MissionCommand addresses
    GameArray running; ///< MissionCommand addresses
    GameArray finishing; ///< MissionCommand addresses
    GameArray stepped_unlocked; ///< MissionCommand addresses, stepped outside the lock
    u8 unused_1c8[0x20];
    u32 timed_lock;
    u8 unused_1ec[0x4];
    u64 timed_holder; ///< TimedHolder
    u8 unused_1f8[0x58];
    GameArray queue; ///< MissionOrder entries
};
static_assert(offsetof(MissionCommands, links) == 0x98);
static_assert(offsetof(MissionCommands, link_records) == 0xb0);
static_assert(offsetof(MissionCommands, groups) == 0xc8);
static_assert(offsetof(MissionCommands, blend_light) == 0x148);
static_assert(offsetof(MissionCommands, blend_from) == 0x150);
static_assert(offsetof(MissionCommands, blend_to) == 0x158);
static_assert(offsetof(MissionCommands, blend_duration) == 0x160);
static_assert(offsetof(MissionCommands, blend_time) == 0x164);
static_assert(offsetof(MissionCommands, break_commands) == 0x168);
static_assert(offsetof(MissionCommands, running) == 0x180);
static_assert(offsetof(MissionCommands, finishing) == 0x198);
static_assert(offsetof(MissionCommands, stepped_unlocked) == 0x1b0);
static_assert(offsetof(MissionCommands, timed_lock) == 0x1e8);
static_assert(offsetof(MissionCommands, timed_holder) == 0x1f0);
static_assert(offsetof(MissionCommands, queue) == 0x250);

struct MissionCommand {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0xa];
    u8 state_bits; ///< bit 1: finished
    u8 unused_017[0x29];
    u32 paused;
};
static_assert(offsetof(MissionCommand, references) == 0x8);
static_assert(offsetof(MissionCommand, state_bits) == 0x16);
static_assert(offsetof(MissionCommand, paused) == 0x40);

struct MissionOrder {
    u32 starts; ///< 0 = move the command from running to finishing
    u8 unused_004[0x4];
    u64 command; ///< counted object
};
static_assert(offsetof(MissionOrder, starts) == 0x0);
static_assert(offsetof(MissionOrder, command) == 0x8);
static_assert(sizeof(MissionOrder) == 0x10);

struct MissionLinkRecord {
    u32 first_name;
    u32 second_name;
    u64 first; ///< counted object
    u64 second; ///< counted object
    u8 block[0x80];
    u8 tail[0x10];
};
static_assert(offsetof(MissionLinkRecord, first_name) == 0x0);
static_assert(offsetof(MissionLinkRecord, second_name) == 0x4);
static_assert(offsetof(MissionLinkRecord, first) == 0x8);
static_assert(offsetof(MissionLinkRecord, second) == 0x10);
static_assert(offsetof(MissionLinkRecord, block) == 0x18);
static_assert(offsetof(MissionLinkRecord, tail) == 0x98);
static_assert(sizeof(MissionLinkRecord) == 0xa8);

struct MissionLinkMessage {
    u8 unused_000[0x20];
    u64 first; ///< the two objects and the block are copied from here in one call
    u64 second;
    u8 block[0x80];
    u8 tail[0x10];
};
static_assert(offsetof(MissionLinkMessage, first) == 0x20);
static_assert(offsetof(MissionLinkMessage, second) == 0x28);
static_assert(offsetof(MissionLinkMessage, block) == 0x30);
static_assert(offsetof(MissionLinkMessage, tail) == 0xb0);

struct TimedHolder {
    u8 unused_000[0x28];
    GameArray entries; ///< TimedEntry addresses
};
static_assert(offsetof(TimedHolder, entries) == 0x28);

struct TimedEntry {
    u8 unused_000[0x28];
    s32 frames_left;
};
static_assert(offsetof(TimedEntry, frames_left) == 0x28);

} // namespace Core::Binding
