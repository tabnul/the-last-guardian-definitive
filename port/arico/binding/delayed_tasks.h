// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: delayed tasks. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// what waits for the end of the physics step; also holds the view the game looks through
struct DelayedTasks {
    u8 unused_000[0x24];
    float step_time;
    u64 current_view; ///< address of the GameView; the late step takes its list of skin jobs from here
    u8 unused_030[0x8];
    u32 tasks_lock; ///< spin lock, held by each task while it runs
    u8 unused_03c[0x1c];
    GameArray extensions; ///< PhysicsExtension entries told the late step
    GameArray proxies; ///< DelayedProxy entries told the late step
    GameArray sensors; ///< Sensor entries; the comments call them skinned
    GameArray ragdolls;
    GameArray held; ///< HeldEntry entries
    GameArray marked_sensors; ///< what the last gather took from sensors
    GameArray locked_held; ///< what the last gather took from held
    GameArray locked_extensions; ///< what the last gather took from extensions
    GameArray pending_skins; ///< PendingSkin entries
    u32 gather_lock;
    u32 gather_flags; ///< 1 = the application's view is used, 2 = skip sensors, 4 = skip held, 8 = skip extensions, 0x10 = take the skins
    u8 unused_138[0x4];
    u32 extension_debug_wait; ///< ms, 0 in play
    u32 proxy_debug_wait; ///< ms, 0 in play
};
static_assert(offsetof(DelayedTasks, step_time) == 0x24);
static_assert(offsetof(DelayedTasks, current_view) == 0x28);
static_assert(offsetof(DelayedTasks, tasks_lock) == 0x38);
static_assert(offsetof(DelayedTasks, extensions) == 0x58);
static_assert(offsetof(DelayedTasks, proxies) == 0x70);
static_assert(offsetof(DelayedTasks, sensors) == 0x88);
static_assert(offsetof(DelayedTasks, ragdolls) == 0xa0);
static_assert(offsetof(DelayedTasks, held) == 0xb8);
static_assert(offsetof(DelayedTasks, marked_sensors) == 0xd0);
static_assert(offsetof(DelayedTasks, locked_held) == 0xe8);
static_assert(offsetof(DelayedTasks, locked_extensions) == 0x100);
static_assert(offsetof(DelayedTasks, pending_skins) == 0x118);
static_assert(offsetof(DelayedTasks, gather_lock) == 0x130);
static_assert(offsetof(DelayedTasks, gather_flags) == 0x134);
static_assert(offsetof(DelayedTasks, extension_debug_wait) == 0x13c);
static_assert(offsetof(DelayedTasks, proxy_debug_wait) == 0x140);

struct PendingSkin {
    u8 unused_000[0x8];
    u64 object; ///< the SkinnedObject
    u64 root; ///< refreshed before the skin is marked
    u8 unused_018[0x8];
    u64 job; ///< 0 = no skin job yet
};
static_assert(offsetof(PendingSkin, object) == 0x8);
static_assert(offsetof(PendingSkin, root) == 0x10);
static_assert(offsetof(PendingSkin, job) == 0x20);

struct Sensor {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode
    u8 unused_030[0x8];
    s32 active_place; ///< place in the active list, -1 = not in it
    s32 inactive_place; ///< place in the inactive list, -1 = not in it
    u8 gather_marks; ///< bit 0 = taken by the gather
    u8 unused_041[0x7];
    u8 skip_bits; ///< 1 = no prepare, 2 = no tick, 4 = no step after the physics
};
static_assert(offsetof(Sensor, node) == 0x28);
static_assert(offsetof(Sensor, active_place) == 0x38);
static_assert(offsetof(Sensor, inactive_place) == 0x3c);
static_assert(offsetof(Sensor, gather_marks) == 0x40);
static_assert(offsetof(Sensor, skip_bits) == 0x48);

struct HeldEntry {
    u8 unused_000[0x440];
    u32 taken; ///< 1 = taken by the gather
    u8 unused_444[0x4];
    u32 lock;
};
static_assert(offsetof(HeldEntry, taken) == 0x440);
static_assert(offsetof(HeldEntry, lock) == 0x448);

struct PhysicsExtension {
    u8 unused_000[0x30];
    u32 enabled; ///< not 0: told the late step
    u8 unused_034[0x18];
    u32 gather_marks; ///< bit 1 = taken by the gather, bit 2 = wants the late step
    u8 unused_050[0x3c];
    u32 lock;
};
static_assert(offsetof(PhysicsExtension, enabled) == 0x30);
static_assert(offsetof(PhysicsExtension, gather_marks) == 0x4c);
static_assert(offsetof(PhysicsExtension, lock) == 0x8c);

struct DelayedProxy {
    u8 unused_000[0x28];
    u64 owner; ///< the ProxyOwner
};
static_assert(offsetof(DelayedProxy, owner) == 0x28);

struct ProxyOwner {
    u8 unused_000[0x24];
    u8 state_bits; ///< bit 0 = active
};
static_assert(offsetof(ProxyOwner, state_bits) == 0x24);

} // namespace Core::Binding
