// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: guides. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct GuidePart {
    u8 unused_000[0x10];
    float origin[2];
    float offset[2];
    float place[2]; ///< origin and offset together
    u8 unused_028[0x10];
    u32 length;
    u8 colour[4];
    u8 unused_040[0x8];
    u64 texture; ///< address
};
static_assert(offsetof(GuidePart, origin) == 0x10);
static_assert(offsetof(GuidePart, offset) == 0x18);
static_assert(offsetof(GuidePart, place) == 0x20);
static_assert(offsetof(GuidePart, length) == 0x38);
static_assert(offsetof(GuidePart, colour) == 0x3c);
static_assert(offsetof(GuidePart, texture) == 0x48);
static_assert(sizeof(GuidePart) == 0x50);

struct Guide {
    u8 unused_000[0xc];
    u32 priority;
    u32 state; ///< 0 and 1 finished, 4 waiting, 5 fading, 6 moving, 7 leaving
    u8 entered;
    u8 visible;
    u8 alpha_settled;
    u8 full_alpha;
    u64 ready_function; ///< pointer to member: the function and what is added to the object
    u64 ready_adjustment;
    u64 countdown_function;
    u64 countdown_adjustment;
    u8 unused_038[0x10];
    u64 exit_function;
    u64 exit_adjustment;
    u8 unused_058[0x2b];
    u8 tells_exit;
    u8 unused_084[0x1];
    u8 tells_out_of_view;
    u8 counts_down;
    u8 unused_087[0x1];
    u32 exit_word; ///< 0 when the guide is left
    u32 script_id;
    u8 fading;
    u8 unused_091[0x3];
    float fade_time;
    float fade_length;
    float fade_change;
    float fade_from;
    float fade_to;
    u8 moving;
    u8 unused_0a9[0x3];
    float move_time;
    float move_length;
    float move_from[2];
    float move_to[2];
    u8 unused_0c4[0x4];
    s32 shown_left;
    s32 shown_total;
    u8 unused_0d0[0x1];
    u8 listed;
    u8 shows_alone;
    u8 unused_0d3[0x5];
    s32 round;
    s32 round_count;
    u8 unused_0e0[0x4];
    s32 group; ///< counted from 1
    u8 unused_0e8[0x4];
    u8 colour[4];
    u8 unused_0f0[0x4];
    float position[2];
    u8 unused_0fc[0x4];
    GuidePart first_part;
    GuidePart second_part;
    GuidePart panel;
    float panel_size[2];
    GuidePart main_part;
    GuidePart button_part;
    u8 shows_buttons;
    u8 unused_299[0x47];
    GameArray buttons; ///< addresses of GuideButton
    u8 first_tint[4];
    u8 unused_2fc[0x4];
    u8 second_tint[4];
    u8 unused_304[0x4];
    u8 third_tint[4];
};
static_assert(offsetof(Guide, priority) == 0xc);
static_assert(offsetof(Guide, state) == 0x10);
static_assert(offsetof(Guide, entered) == 0x14);
static_assert(offsetof(Guide, visible) == 0x15);
static_assert(offsetof(Guide, alpha_settled) == 0x16);
static_assert(offsetof(Guide, full_alpha) == 0x17);
static_assert(offsetof(Guide, ready_function) == 0x18);
static_assert(offsetof(Guide, ready_adjustment) == 0x20);
static_assert(offsetof(Guide, countdown_function) == 0x28);
static_assert(offsetof(Guide, countdown_adjustment) == 0x30);
static_assert(offsetof(Guide, exit_function) == 0x48);
static_assert(offsetof(Guide, exit_adjustment) == 0x50);
static_assert(offsetof(Guide, tells_exit) == 0x83);
static_assert(offsetof(Guide, tells_out_of_view) == 0x85);
static_assert(offsetof(Guide, counts_down) == 0x86);
static_assert(offsetof(Guide, exit_word) == 0x88);
static_assert(offsetof(Guide, script_id) == 0x8c);
static_assert(offsetof(Guide, fading) == 0x90);
static_assert(offsetof(Guide, fade_time) == 0x94);
static_assert(offsetof(Guide, fade_length) == 0x98);
static_assert(offsetof(Guide, fade_change) == 0x9c);
static_assert(offsetof(Guide, fade_from) == 0xa0);
static_assert(offsetof(Guide, fade_to) == 0xa4);
static_assert(offsetof(Guide, moving) == 0xa8);
static_assert(offsetof(Guide, move_time) == 0xac);
static_assert(offsetof(Guide, move_length) == 0xb0);
static_assert(offsetof(Guide, move_from) == 0xb4);
static_assert(offsetof(Guide, move_to) == 0xbc);
static_assert(offsetof(Guide, shown_left) == 0xc8);
static_assert(offsetof(Guide, shown_total) == 0xcc);
static_assert(offsetof(Guide, listed) == 0xd1);
static_assert(offsetof(Guide, shows_alone) == 0xd2);
static_assert(offsetof(Guide, round) == 0xd8);
static_assert(offsetof(Guide, round_count) == 0xdc);
static_assert(offsetof(Guide, group) == 0xe4);
static_assert(offsetof(Guide, colour) == 0xec);
static_assert(offsetof(Guide, position) == 0xf4);
static_assert(offsetof(Guide, first_part) == 0x100);
static_assert(offsetof(Guide, second_part) == 0x150);
static_assert(offsetof(Guide, panel) == 0x1a0);
static_assert(offsetof(Guide, panel_size) == 0x1f0);
static_assert(offsetof(Guide, main_part) == 0x1f8);
static_assert(offsetof(Guide, button_part) == 0x248);
static_assert(offsetof(Guide, shows_buttons) == 0x298);
static_assert(offsetof(Guide, buttons) == 0x2e0);
static_assert(offsetof(Guide, first_tint) == 0x2f8);
static_assert(offsetof(Guide, second_tint) == 0x300);
static_assert(offsetof(Guide, third_tint) == 0x308);

struct GuideButton {
    u8 unused_000[0x10];
    float place[2];
    float texture_corners[4];
    u8 takes_third_tint;
    u8 switches_tint; ///< between the first and the second tint
    u8 switched;
};
static_assert(offsetof(GuideButton, place) == 0x10);
static_assert(offsetof(GuideButton, texture_corners) == 0x18);
static_assert(offsetof(GuideButton, takes_third_tint) == 0x28);
static_assert(offsetof(GuideButton, switches_tint) == 0x29);
static_assert(offsetof(GuideButton, switched) == 0x2a);

struct GuideManager {
    u8 unused_000[0x98];
    u32 player; ///< the player of the guides starts here
    u8 unused_09c[0x4];
    u8 on;
    u8 refresh_wanted;
    u8 unused_0a2[0xe];
    u64 current; ///< address of the Guide shown
    u8 unused_0b8[0x18];
    u64 groups; ///< address of the first group, a GameArray each
    u8 unused_0d8[0x10];
    GameArray main_guides; ///< addresses of Guide
    GameArray side_guides; ///< addresses of Guide
    GameArray guides; ///< addresses of Guide
    u8 unused_130[0x20];
    u32 choice_held; ///< not 0: no other guide is chosen
    u8 unused_154[0x34];
    u8 choosing;
    u8 unused_189[0x7];
    GameArray late_requests; ///< GuideRequest entries
    u8 unused_1a8[0x8];
    u32 tick_word;
};
static_assert(offsetof(GuideManager, player) == 0x98);
static_assert(offsetof(GuideManager, on) == 0xa0);
static_assert(offsetof(GuideManager, refresh_wanted) == 0xa1);
static_assert(offsetof(GuideManager, current) == 0xb0);
static_assert(offsetof(GuideManager, groups) == 0xd0);
static_assert(offsetof(GuideManager, main_guides) == 0xe8);
static_assert(offsetof(GuideManager, side_guides) == 0x100);
static_assert(offsetof(GuideManager, guides) == 0x118);
static_assert(offsetof(GuideManager, choice_held) == 0x150);
static_assert(offsetof(GuideManager, choosing) == 0x188);
static_assert(offsetof(GuideManager, late_requests) == 0x190);
static_assert(offsetof(GuideManager, tick_word) == 0x1b0);

struct GuideRequest {
    u64 guide;
    u8 mode;
    u8 unused_009[0x7];
};
static_assert(offsetof(GuideRequest, guide) == 0x0);
static_assert(offsetof(GuideRequest, mode) == 0x8);
static_assert(sizeof(GuideRequest) == 0x10);

struct DisplayRecord {
    u8 unused_000[0x40];
    u32 width; ///< in pixels
    u32 height;
};
static_assert(offsetof(DisplayRecord, width) == 0x40);
static_assert(offsetof(DisplayRecord, height) == 0x44);

/// "what the guide markers know of the world"
struct GuideWorld {
    u8 unused_000[0x2e8c];
    u32 clock_stopped;
};
static_assert(offsetof(GuideWorld, clock_stopped) == 0x2e8c);

/// what the adjustment of a guide's pointers to member is counted from
inline constexpr u64 GuideCallbackBase = 0x18;

} // namespace Core::Binding
