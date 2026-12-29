// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: breakable marker. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// a NodeObject
struct BreakableMarker {
    u8 unused_000[0x48];
    s32 set_up_wanted; ///< not 0: the game does the set-up
    s32 is_set_up;
    s32 delay; ///< frames to wait
    u8 unused_054[0x4];
    s32 parts_switched;
    s32 switch_after_delay;
    s32 is_running;
    s32 enabled;
    u8 unused_068[0x8];
    u64 sends; ///< address of the MarkerSends
    u32 wanted_part;
    u32 shown_part;
    u8 unused_080[0x14];
    u32 set_up_count;
    u64 part_set; ///< address of the MarkerPartSet
    u8 unused_0a0[0x38];
    GameArray waiting_names[3]; ///< interned names
    GameArray done_names[3]; ///< interned names
};
static_assert(offsetof(BreakableMarker, set_up_wanted) == 0x48);
static_assert(offsetof(BreakableMarker, is_set_up) == 0x4c);
static_assert(offsetof(BreakableMarker, delay) == 0x50);
static_assert(offsetof(BreakableMarker, parts_switched) == 0x58);
static_assert(offsetof(BreakableMarker, switch_after_delay) == 0x5c);
static_assert(offsetof(BreakableMarker, is_running) == 0x60);
static_assert(offsetof(BreakableMarker, enabled) == 0x64);
static_assert(offsetof(BreakableMarker, sends) == 0x70);
static_assert(offsetof(BreakableMarker, wanted_part) == 0x78);
static_assert(offsetof(BreakableMarker, shown_part) == 0x7c);
static_assert(offsetof(BreakableMarker, set_up_count) == 0x94);
static_assert(offsetof(BreakableMarker, part_set) == 0x98);
static_assert(offsetof(BreakableMarker, waiting_names) == 0xd8);
static_assert(offsetof(BreakableMarker, done_names) == 0x120);

struct MarkerSends {
    u8 unused_000[0xa0];
    u64 first_send; ///< address of a counted object handed on each frame
    u8 unused_0a8[0x10];
    u64 second_send; ///< address of a counted object handed on each frame
};
static_assert(offsetof(MarkerSends, first_send) == 0xa0);
static_assert(offsetof(MarkerSends, second_send) == 0xb8);

struct MarkerPartSet {
    u8 unused_000[0x40];
    GameArray parts; ///< addresses
};
static_assert(offsetof(MarkerPartSet, parts) == 0x40);

/// "one part of a marker's part set"
struct MarkerPart {
    u8 unused_000[0x28];
    s32 switch_wanted;
    u8 unused_02c[0xc];
    s32 is_present;
};
static_assert(offsetof(MarkerPart, switch_wanted) == 0x28);
static_assert(offsetof(MarkerPart, is_present) == 0x38);

} // namespace Core::Binding
