// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: area effects. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// a SceneNode; its emitters are its children
struct AreaEffect {
    u8 unused_000[0x238];
    u32 wanted_child; ///< 1: make an emitter, 2: make an effect scale
    u32 known_children; ///< child count the last set-up was made for
    u64 messages; ///< address of the queue of ScriptMessage
};
static_assert(offsetof(AreaEffect, wanted_child) == 0x238);
static_assert(offsetof(AreaEffect, known_children) == 0x23c);
static_assert(offsetof(AreaEffect, messages) == 0x240);

/// a SceneNode; what it threw are its children
struct AreaEmitter {
    u8 unused_000[0x240];
    float cooldown; ///< seconds left
    u32 throws_left; ///< of the current burst
    float gap_left; ///< seconds to the next throw
    u32 strength_band; ///< which of the four ranges the burst uses
    float strength;
    float start_rate; ///< throws per second when the emitter is reset
    float rate_drop; ///< taken off rate per second
    float rate; ///< throws per second without a burst
    float rate_remainder; ///< part of a throw left over
    u8 emitter_bits; ///< bit 1: off
    u8 unused_265[0x3];
    u64 target; ///< address of the EffectTarget
    float most_throws[4]; ///< per strength band
    float fewest_throws[4];
    float longest_first_gap[4];
    float shortest_first_gap[4];
    float longest_gap[4];
    float shortest_gap[4];
    float aim[3]; ///< direction the patch's normal is turned to
    float aim_amount; ///< 0: the normal, 1: aim
    float height_x_cubed; ///< the patch's height as a formula of x and z
    float height_x_squared;
    float height_x;
    float offset_x;
    float height_z_cubed;
    float height_z_squared;
    float height_z;
    float offset_z;
    float width_x;
    u8 unused_304[0x4];
    float width_z;
    u8 unused_30c[0x4];
    u32 most_children; ///< full at this count
    float full_cooldown; ///< cooldown when full
    float chance; ///< of a throw being made
    u32 source_name; ///< interned name; not 0: only this source starts a burst
    u64 start_words[2]; ///< copied into every start as they are
    u32 start_last_word;
};
static_assert(offsetof(AreaEmitter, cooldown) == 0x240);
static_assert(offsetof(AreaEmitter, throws_left) == 0x244);
static_assert(offsetof(AreaEmitter, gap_left) == 0x248);
static_assert(offsetof(AreaEmitter, strength_band) == 0x24c);
static_assert(offsetof(AreaEmitter, strength) == 0x250);
static_assert(offsetof(AreaEmitter, start_rate) == 0x254);
static_assert(offsetof(AreaEmitter, rate_drop) == 0x258);
static_assert(offsetof(AreaEmitter, rate) == 0x25c);
static_assert(offsetof(AreaEmitter, rate_remainder) == 0x260);
static_assert(offsetof(AreaEmitter, emitter_bits) == 0x264);
static_assert(offsetof(AreaEmitter, target) == 0x268);
static_assert(offsetof(AreaEmitter, most_throws) == 0x270);
static_assert(offsetof(AreaEmitter, fewest_throws) == 0x280);
static_assert(offsetof(AreaEmitter, longest_first_gap) == 0x290);
static_assert(offsetof(AreaEmitter, shortest_first_gap) == 0x2a0);
static_assert(offsetof(AreaEmitter, longest_gap) == 0x2b0);
static_assert(offsetof(AreaEmitter, shortest_gap) == 0x2c0);
static_assert(offsetof(AreaEmitter, aim) == 0x2d0);
static_assert(offsetof(AreaEmitter, aim_amount) == 0x2dc);
static_assert(offsetof(AreaEmitter, height_x_cubed) == 0x2e0);
static_assert(offsetof(AreaEmitter, height_x_squared) == 0x2e4);
static_assert(offsetof(AreaEmitter, height_x) == 0x2e8);
static_assert(offsetof(AreaEmitter, offset_x) == 0x2ec);
static_assert(offsetof(AreaEmitter, height_z_cubed) == 0x2f0);
static_assert(offsetof(AreaEmitter, height_z_squared) == 0x2f4);
static_assert(offsetof(AreaEmitter, height_z) == 0x2f8);
static_assert(offsetof(AreaEmitter, offset_z) == 0x2fc);
static_assert(offsetof(AreaEmitter, width_x) == 0x300);
static_assert(offsetof(AreaEmitter, width_z) == 0x308);
static_assert(offsetof(AreaEmitter, most_children) == 0x310);
static_assert(offsetof(AreaEmitter, full_cooldown) == 0x314);
static_assert(offsetof(AreaEmitter, chance) == 0x318);
static_assert(offsetof(AreaEmitter, source_name) == 0x31c);
static_assert(offsetof(AreaEmitter, start_words) == 0x320);
static_assert(offsetof(AreaEmitter, start_last_word) == 0x330);

struct EffectScale {
    u8 unused_000[0x238];
    float factor;
};
static_assert(offsetof(EffectScale, factor) == 0x238);

/// takes the messages of the emitters
struct EffectTarget {
    u8 unused_000[0x24];
    u32 target_bits; ///< bit 0: off; bit 1: every listener must agree
    GameArray listeners; ///< addresses of EffectListener
};
static_assert(offsetof(EffectTarget, target_bits) == 0x24);
static_assert(offsetof(EffectTarget, listeners) == 0x28);

struct EffectListener {
    u8 unused_000[0x48];
    u32 agrees;
};
static_assert(offsetof(EffectListener, agrees) == 0x48);

} // namespace Core::Binding
