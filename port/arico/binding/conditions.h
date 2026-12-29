// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: conditions. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct ConditionEvaluator {
    u8 unused_000[0x28];
    u64 owner_node; ///< SceneNode
    u8 unused_030[0x8];
    GameArray conditions; ///< Condition addresses
    u8 off_bits; ///< bit 0: switched off
};
static_assert(offsetof(ConditionEvaluator, owner_node) == 0x28);
static_assert(offsetof(ConditionEvaluator, conditions) == 0x38);
static_assert(offsetof(ConditionEvaluator, off_bits) == 0x50);

struct Condition {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x1c];
    u8 finish_bits; ///< bit 4: finished
};
static_assert(offsetof(Condition, references) == 0x8);
static_assert(offsetof(Condition, finish_bits) == 0x28);

struct SubtitleTask {
    u8 unused_000[0x98];
    u64 player; ///< the subtitle player starts here; only passed on
    u8 active;
};
static_assert(offsetof(SubtitleTask, player) == 0x98);
static_assert(offsetof(SubtitleTask, active) == 0xa0);

} // namespace Core::Binding
