// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: menu manager. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct MenuManager {
    u8 unused_000[0xa0];
    u64 open_page;
    u8 first_part[0x38];
    u8 second_part[0x30];
    u8 third_part[0x20];
    u8 unused_130[0xac];
    u32 hides_hud;
    u8 unused_1e0[0x8];
    u64 requests; ///< list walked with a counted cursor (ScriptMessage)
    u8 unused_1f0[0x1c];
    u32 state;
    s32 wanted_state; ///< -1 = none; read together with the next field in one 64-bit read
    u8 wanted_state_extra;
    u8 unused_215[0x7];
    u32 lock;
    u8 skip_check_once;
    u8 check_passed;
    u8 check_done;
    u8 unused_223[0x1];
    u32 paint_index; ///< 0 to 7
    u8 unused_228[0x8];
    u8 paint_request_seen;
    u8 unused_231[0x7];
    u64 check_source; ///< address of a MenuCheckSource
};
static_assert(offsetof(MenuManager, open_page) == 0xa0);
static_assert(offsetof(MenuManager, first_part) == 0xa8);
static_assert(offsetof(MenuManager, second_part) == 0xe0);
static_assert(offsetof(MenuManager, third_part) == 0x110);
static_assert(offsetof(MenuManager, hides_hud) == 0x1dc);
static_assert(offsetof(MenuManager, requests) == 0x1e8);
static_assert(offsetof(MenuManager, state) == 0x20c);
static_assert(offsetof(MenuManager, wanted_state) == 0x210);
static_assert(offsetof(MenuManager, wanted_state_extra) == 0x214);
static_assert(offsetof(MenuManager, lock) == 0x21c);
static_assert(offsetof(MenuManager, skip_check_once) == 0x220);
static_assert(offsetof(MenuManager, check_passed) == 0x221);
static_assert(offsetof(MenuManager, check_done) == 0x222);
static_assert(offsetof(MenuManager, paint_index) == 0x224);
static_assert(offsetof(MenuManager, paint_request_seen) == 0x230);
static_assert(offsetof(MenuManager, check_source) == 0x238);

struct PlayerSettings {
    u8 unused_000[0x33c];
    u32 trico_colour; ///< written together with the next field in one 64-bit write
    float trico_colour_level;
    float trico_shade;
};
static_assert(offsetof(PlayerSettings, trico_colour) == 0x33c);
static_assert(offsetof(PlayerSettings, trico_colour_level) == 0x340);
static_assert(offsetof(PlayerSettings, trico_shade) == 0x344);

struct PaintComponent {
    u8 unused_000[0x50];
    u8 paint_bits[4]; ///< bit 16: update, bit 17: painted; also one 32-bit field
    u8 unused_054[0xf8];
    u32 colour; ///< written together with the next field in one 64-bit write
    float colour_level;
};
static_assert(offsetof(PaintComponent, paint_bits) == 0x50);
static_assert(offsetof(PaintComponent, colour) == 0x14c);
static_assert(offsetof(PaintComponent, colour_level) == 0x150);

struct SprayMaterial {
    u8 unused_000[0x98];
    u32 colour;
    float shade;
};
static_assert(offsetof(SprayMaterial, colour) == 0x98);
static_assert(offsetof(SprayMaterial, shade) == 0x9c);

/// "what the menu asks before it runs its check"
struct MenuCheckSource {
    u8 unused_000[0x60];
    u32 ready;
};
static_assert(offsetof(MenuCheckSource, ready) == 0x60);

} // namespace Core::Binding
