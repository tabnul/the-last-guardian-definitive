// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: events. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/object_lists.h"

namespace Core::Binding {

struct EventManager {
    u64 mutex;
    u64 lock_owner; ///< thread that holds the mutex
    s32 lock_depth;
    u8 unused_014[0x4];
    ObjectLists handlers; ///< of EventHandler
};
static_assert(offsetof(EventManager, mutex) == 0x0);
static_assert(offsetof(EventManager, lock_owner) == 0x8);
static_assert(offsetof(EventManager, lock_depth) == 0x10);
static_assert(offsetof(EventManager, handlers) == 0x18);

struct EventHandler {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x14];
    u32 change_bits; ///< bit 0: source_name changed; bit 1: the bindings changed
    u8 unused_024[0xc];
    u32 active;
    u8 unused_034[0x4];
    u64 next; ///< address of the next handler of its list
    u64 back_link; ///< address of the field that leads here
    u64 source; ///< address of the EventSource
    GameArray bindings; ///< addresses of EventBinding
    u32 phase; ///< part of the frame it runs in
    u32 source_name; ///< interned name
    u32 drain_inactive; ///< set: the source's events are dropped while not active
};
static_assert(offsetof(EventHandler, references) == 0x8);
static_assert(offsetof(EventHandler, change_bits) == 0x20);
static_assert(offsetof(EventHandler, active) == 0x30);
static_assert(offsetof(EventHandler, next) == 0x38);
static_assert(offsetof(EventHandler, back_link) == 0x40);
static_assert(offsetof(EventHandler, source) == 0x48);
static_assert(offsetof(EventHandler, bindings) == 0x50);
static_assert(offsetof(EventHandler, phase) == 0x68);
static_assert(offsetof(EventHandler, source_name) == 0x6c);
static_assert(offsetof(EventHandler, drain_inactive) == 0x70);

struct EventSource {
    u8 unused_000[0x28];
    u64 subscriptions; ///< address of the array of EventSubscription
    u32 subscription_count;
    u8 unused_034[0xc];
    u32 waiting_count;
};
static_assert(offsetof(EventSource, subscriptions) == 0x28);
static_assert(offsetof(EventSource, subscription_count) == 0x30);
static_assert(offsetof(EventSource, waiting_count) == 0x40);

struct EventSubscription {
    u32 event_name; ///< interned name
    u32 target_name; ///< interned name
    u32 count;
};
static_assert(offsetof(EventSubscription, event_name) == 0x0);
static_assert(offsetof(EventSubscription, target_name) == 0x4);
static_assert(offsetof(EventSubscription, count) == 0x8);
static_assert(sizeof(EventSubscription) == 0xc);

struct EventBinding {
    u8 unused_000[0x24];
    u32 event_name; ///< interned name
    u32 target_name; ///< interned name; may start with a dot
    u32 action; ///< kind of action, 0 to 5
    u32 action_name; ///< interned name: a callback, an object, or script text
    u32 action_argument; ///< interned name
    u32 goes_on; ///< set: later bindings see the event too
    u32 subscribed_event; ///< interned name
    u32 subscribed_target; ///< interned name
    u32 resolved_target; ///< interned name
    u32 resolved_from; ///< the target_name it was resolved from
};
static_assert(offsetof(EventBinding, event_name) == 0x24);
static_assert(offsetof(EventBinding, target_name) == 0x28);
static_assert(offsetof(EventBinding, action) == 0x2c);
static_assert(offsetof(EventBinding, action_name) == 0x30);
static_assert(offsetof(EventBinding, action_argument) == 0x34);
static_assert(offsetof(EventBinding, goes_on) == 0x38);
static_assert(offsetof(EventBinding, subscribed_event) == 0x3c);
static_assert(offsetof(EventBinding, subscribed_target) == 0x40);
static_assert(offsetof(EventBinding, resolved_target) == 0x44);
static_assert(offsetof(EventBinding, resolved_from) == 0x48);

/// one message of a queue
struct GameMessage {
    u64 functions;
    u32 references;
    u32 name; ///< interned name: the kind of message
    u32 object_name; ///< interned name
    u32 argument_name; ///< interned name
};
static_assert(offsetof(GameMessage, functions) == 0x0);
static_assert(offsetof(GameMessage, references) == 0x8);
static_assert(offsetof(GameMessage, name) == 0xc);
static_assert(offsetof(GameMessage, object_name) == 0x10);
static_assert(offsetof(GameMessage, argument_name) == 0x14);
static_assert(sizeof(GameMessage) == 0x18);

/// what the search for the receiver of a message fills in
struct MessageTarget {
    u8 unused_000[0x14];
    u32 second_name; ///< interned name, given back after use
    u32 first_name; ///< interned name, given back after use
    u8 unused_01c[0x3e4];
};
static_assert(offsetof(MessageTarget, second_name) == 0x14);
static_assert(offsetof(MessageTarget, first_name) == 0x18);
static_assert(sizeof(MessageTarget) == 0x400);

} // namespace Core::Binding
