// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: environment. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct EnvironmentManager {
    u8 unused_000[0x98];
    GameArray volumes; ///< addresses of the volumes the camera is in
    u64 area; ///< address of the EnvironmentArea
    u8 unused_0b8[0x10];
    u64 default_component; ///< address of an EnvironmentComponent
    u64 live_component; ///< address of an EnvironmentComponent
    u64 current_volume;
    u64 events; ///< address of the list of volume events (ScriptMessage)
    u8 unused_0e8[0x8];
    float blend_time;
    float last_blend_time;
    u64 blended_block; ///< address of an EnvironmentBlock
    u8 unused_100[0x8];
    u32 skips_blend;
    u32 adapts; ///< the eye level eases to its target
};
static_assert(offsetof(EnvironmentManager, volumes) == 0x98);
static_assert(offsetof(EnvironmentManager, area) == 0xb0);
static_assert(offsetof(EnvironmentManager, default_component) == 0xc8);
static_assert(offsetof(EnvironmentManager, live_component) == 0xd0);
static_assert(offsetof(EnvironmentManager, current_volume) == 0xd8);
static_assert(offsetof(EnvironmentManager, events) == 0xe0);
static_assert(offsetof(EnvironmentManager, blend_time) == 0xf0);
static_assert(offsetof(EnvironmentManager, last_blend_time) == 0xf4);
static_assert(offsetof(EnvironmentManager, blended_block) == 0xf8);
static_assert(offsetof(EnvironmentManager, skips_blend) == 0x108);
static_assert(offsetof(EnvironmentManager, adapts) == 0x10c);

struct EnvironmentArea {
    u8 unused_000[0x294];
    float adaptation_level;
    u8 unused_298[0x18];
    u64 defaults; ///< address of the EnvironmentDefaults
};
static_assert(offsetof(EnvironmentArea, adaptation_level) == 0x294);
static_assert(offsetof(EnvironmentArea, defaults) == 0x2b0);

struct EnvironmentDefaults {
    u8 unused_000[0x50];
    u32 first_words[2]; ///< these and the other words: what an EnvironmentBlock holds, for places without a volume
    u8 unused_058[0x8];
    float eye_level;
    u32 eye_level_fixed;
    float eye_scale;
    float lowest_eye_level;
    float highest_eye_level;
    float speed_up;
    float speed_down;
    u8 unused_07c[0x14];
    u32 second_words[4];
    u8 unused_0a0[0x54];
    u32 more_second_words[2];
    u8 unused_0fc[0x54];
    u32 later_words[0x10];
    u32 last_word;
    u8 unused_194[0xc];
    u32 third_words[4];
    u8 unused_1b0[0x30];
    u32 middle_word;
    u8 unused_1e4[0x84];
    u32 last_second_word;
    u8 unused_26c[0xc];
    float player_factor; ///< the two environment factors of the player manager multiplied
};
static_assert(offsetof(EnvironmentDefaults, first_words) == 0x50);
static_assert(offsetof(EnvironmentDefaults, eye_level) == 0x60);
static_assert(offsetof(EnvironmentDefaults, eye_level_fixed) == 0x64);
static_assert(offsetof(EnvironmentDefaults, eye_scale) == 0x68);
static_assert(offsetof(EnvironmentDefaults, lowest_eye_level) == 0x6c);
static_assert(offsetof(EnvironmentDefaults, highest_eye_level) == 0x70);
static_assert(offsetof(EnvironmentDefaults, speed_up) == 0x74);
static_assert(offsetof(EnvironmentDefaults, speed_down) == 0x78);
static_assert(offsetof(EnvironmentDefaults, second_words) == 0x90);
static_assert(offsetof(EnvironmentDefaults, more_second_words) == 0xf4);
static_assert(offsetof(EnvironmentDefaults, later_words) == 0x150);
static_assert(offsetof(EnvironmentDefaults, last_word) == 0x190);
static_assert(offsetof(EnvironmentDefaults, third_words) == 0x1a0);
static_assert(offsetof(EnvironmentDefaults, middle_word) == 0x1e0);
static_assert(offsetof(EnvironmentDefaults, last_second_word) == 0x268);
static_assert(offsetof(EnvironmentDefaults, player_factor) == 0x278);

struct EnvironmentComponent {
    u8 unused_000[0x38];
    u64 block; ///< address of the EnvironmentBlock
    float blend_length;
};
static_assert(offsetof(EnvironmentComponent, block) == 0x38);
static_assert(offsetof(EnvironmentComponent, blend_length) == 0x40);

struct EnvironmentBlock {
    u8 unused_000[0x24];
    u32 first_words[2];
    u8 unused_02c[0x4];
    u32 second_words[7];
    u8 unused_04c[0x4];
    u32 third_words[4];
    u32 middle_word;
    u8 unused_064[0xc];
    u32 later_words[0x10];
    u32 last_word; ///< cleared together with the flags after it
    u32 override_flags; ///< one bit for each parameter the volume sets itself
};
static_assert(offsetof(EnvironmentBlock, first_words) == 0x24);
static_assert(offsetof(EnvironmentBlock, second_words) == 0x30);
static_assert(offsetof(EnvironmentBlock, third_words) == 0x50);
static_assert(offsetof(EnvironmentBlock, middle_word) == 0x60);
static_assert(offsetof(EnvironmentBlock, later_words) == 0x70);
static_assert(offsetof(EnvironmentBlock, last_word) == 0xb0);
static_assert(offsetof(EnvironmentBlock, override_flags) == 0xb4);

/// one parameter of the environment: its bit in EnvironmentBlock::override_flags and where it stands in both records
struct EnvironmentParameter {
    u32 bit;
    u32 in_defaults; ///< offset in EnvironmentDefaults
    u32 in_block; ///< offset in EnvironmentBlock
    u32 size;
};
inline constexpr EnvironmentParameter EnvironmentParameters[] = {
    {0x1, offsetof(EnvironmentDefaults, first_words[0]), offsetof(EnvironmentBlock, first_words[0]), 4},
    {0x2, offsetof(EnvironmentDefaults, first_words[1]), offsetof(EnvironmentBlock, first_words[1]), 4},
    {0x4, offsetof(EnvironmentDefaults, second_words[0]), offsetof(EnvironmentBlock, second_words[0]), 16},
    {0x8, offsetof(EnvironmentDefaults, more_second_words[0]), offsetof(EnvironmentBlock, second_words[4]), 4},
    {0x10, offsetof(EnvironmentDefaults, more_second_words[1]), offsetof(EnvironmentBlock, second_words[5]), 4},
    {0x2000, offsetof(EnvironmentDefaults, last_second_word), offsetof(EnvironmentBlock, second_words[6]), 4},
    {0x20, offsetof(EnvironmentDefaults, later_words[0]), offsetof(EnvironmentBlock, later_words[0]), 16},
    {0x40, offsetof(EnvironmentDefaults, later_words[4]), offsetof(EnvironmentBlock, later_words[4]), 16},
    {0x80, offsetof(EnvironmentDefaults, later_words[8]), offsetof(EnvironmentBlock, later_words[8]), 8},
    {0x100, offsetof(EnvironmentDefaults, later_words[10]), offsetof(EnvironmentBlock, later_words[10]), 8},
    {0x200, offsetof(EnvironmentDefaults, later_words[12]), offsetof(EnvironmentBlock, later_words[12]), 8},
    {0x400, offsetof(EnvironmentDefaults, later_words[14]), offsetof(EnvironmentBlock, later_words[14]), 4},
    {0x800, offsetof(EnvironmentDefaults, later_words[15]), offsetof(EnvironmentBlock, later_words[15]), 4},
    {0x1000, offsetof(EnvironmentDefaults, last_word), offsetof(EnvironmentBlock, last_word), 4},
    {0x4000, offsetof(EnvironmentDefaults, third_words[0]), offsetof(EnvironmentBlock, third_words[0]), 16},
    {0x8000, offsetof(EnvironmentDefaults, middle_word), offsetof(EnvironmentBlock, middle_word), 4},
};

/// the numbers the shaders of a frame share, as the game writes them before the frame's passes
struct EnvironmentConstants {
    u8 unused_000[0xb00];
    float motion_blur_length;
};
static_assert(offsetof(EnvironmentConstants, motion_blur_length) == 0xb00);

} // namespace Core::Binding
