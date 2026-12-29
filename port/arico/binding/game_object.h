// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: game object. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// the part all components share
struct ObjectComponent {
    u8 unused_000[0x28];
    u64 object; ///< the SceneNode it belongs to
    u32 live;
};
static_assert(offsetof(ObjectComponent, object) == 0x28);
static_assert(offsetof(ObjectComponent, live) == 0x30);

/// a node of the engine's simple lists
struct ListNode {
    u64 item;
    u64 next;
};
static_assert(offsetof(ListNode, item) == 0x0);
static_assert(offsetof(ListNode, next) == 0x8);

} // namespace Core::Binding
