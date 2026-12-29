// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: loading overlay. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct FadePicture {
    float delay;
    float fade_in;
    float hold;
    float fade_out;
    float wait;
    u8 unused_014[0x4];
    u64 texture; ///< address of the Texture
    s32 step; ///< 0 start, 1 delay, 101 fade in, 200 hold, 300 fade out, 400 wait
    u8 unused_024[0x4];
};
static_assert(offsetof(FadePicture, delay) == 0x0);
static_assert(offsetof(FadePicture, fade_in) == 0x4);
static_assert(offsetof(FadePicture, hold) == 0x8);
static_assert(offsetof(FadePicture, fade_out) == 0xc);
static_assert(offsetof(FadePicture, wait) == 0x10);
static_assert(offsetof(FadePicture, texture) == 0x18);
static_assert(offsetof(FadePicture, step) == 0x20);
static_assert(sizeof(FadePicture) == 0x28);

struct LoadingOverlay {
    u8 unused_000[0x10];
    u64 spinner; ///< address of the Texture with the spinner's frames
    GameArray fades; ///< FadePicture entries
    s32 fade_index;
    u8 unused_034[0x4];
    u64 single_picture; ///< address of the Texture of the title or the end picture
    u64 roll_frame; ///< address of the Texture with the film picture beside the staff roll
    u64 roll_page; ///< address of the Texture
    u64 next_roll_page; ///< address of the Texture
    u8 unused_058[0x8];
    s32 roll_page_index;
    float roll_page_y;
    float roll_distance; ///< lines rolled so far
    float roll_wait; ///< seconds until the rolling starts
    float roll_end; ///< roll_distance at which the fade to black starts
    u32 roll_event; ///< interned name of the script's order
    u32 fades_roll;
    u32 hides_roll_frame;
    GameArray picture_names; ///< interned names
    s32 picture_index;
    s32 picture_step; ///< 0 start, 100 first fade, 200 show, 201 cross-fade, 300 to 303 the end
    u64 mask; ///< address of the Texture with the hole
    u8 unused_0a8[0x8];
    u64 old_picture; ///< address of the Texture
    u64 new_picture; ///< address of the Texture
    float old_start;
    float new_start;
    float old_motion[5];
    float new_motion[5];
    float picture_clock;
    u8 unused_0f4[0x4];
    float fade_clock;
    u32 state; ///< 1 fading pictures, 2 loading screen
    u8 reset_wanted;
    u8 end_wanted;
};
static_assert(offsetof(LoadingOverlay, spinner) == 0x10);
static_assert(offsetof(LoadingOverlay, fades) == 0x18);
static_assert(offsetof(LoadingOverlay, fade_index) == 0x30);
static_assert(offsetof(LoadingOverlay, single_picture) == 0x38);
static_assert(offsetof(LoadingOverlay, roll_frame) == 0x40);
static_assert(offsetof(LoadingOverlay, roll_page) == 0x48);
static_assert(offsetof(LoadingOverlay, next_roll_page) == 0x50);
static_assert(offsetof(LoadingOverlay, roll_page_index) == 0x60);
static_assert(offsetof(LoadingOverlay, roll_page_y) == 0x64);
static_assert(offsetof(LoadingOverlay, roll_distance) == 0x68);
static_assert(offsetof(LoadingOverlay, roll_wait) == 0x6c);
static_assert(offsetof(LoadingOverlay, roll_end) == 0x70);
static_assert(offsetof(LoadingOverlay, roll_event) == 0x74);
static_assert(offsetof(LoadingOverlay, fades_roll) == 0x78);
static_assert(offsetof(LoadingOverlay, hides_roll_frame) == 0x7c);
static_assert(offsetof(LoadingOverlay, picture_names) == 0x80);
static_assert(offsetof(LoadingOverlay, picture_index) == 0x98);
static_assert(offsetof(LoadingOverlay, picture_step) == 0x9c);
static_assert(offsetof(LoadingOverlay, mask) == 0xa0);
static_assert(offsetof(LoadingOverlay, old_picture) == 0xb0);
static_assert(offsetof(LoadingOverlay, new_picture) == 0xb8);
static_assert(offsetof(LoadingOverlay, old_start) == 0xc0);
static_assert(offsetof(LoadingOverlay, new_start) == 0xc4);
static_assert(offsetof(LoadingOverlay, old_motion) == 0xc8);
static_assert(offsetof(LoadingOverlay, new_motion) == 0xdc);
static_assert(offsetof(LoadingOverlay, picture_clock) == 0xf0);
static_assert(offsetof(LoadingOverlay, fade_clock) == 0xf8);
static_assert(offsetof(LoadingOverlay, state) == 0xfc);
static_assert(offsetof(LoadingOverlay, reset_wanted) == 0x100);
static_assert(offsetof(LoadingOverlay, end_wanted) == 0x101);

struct ParameterHolder {
    u8 unused_000[0x238];
    u64 parameters; ///< address of the TitleParameters
};
static_assert(offsetof(ParameterHolder, parameters) == 0x238);

struct TitleParameters {
    u8 unused_000[0x70];
    u64 staff_roll; ///< address of the StaffRoll
    float title_fade_in; ///< seconds
    float title_hold;
    float title_fade_out;
};
static_assert(offsetof(TitleParameters, staff_roll) == 0x70);
static_assert(offsetof(TitleParameters, title_fade_in) == 0x78);
static_assert(offsetof(TitleParameters, title_hold) == 0x7c);
static_assert(offsetof(TitleParameters, title_fade_out) == 0x80);

struct StaffRoll {
    u8 unused_000[0x28];
    GameArray pages; ///< interned names of the page pictures
    s32 height; ///< in lines
    float duration; ///< seconds
};
static_assert(offsetof(StaffRoll, pages) == 0x28);
static_assert(offsetof(StaffRoll, height) == 0x40);
static_assert(offsetof(StaffRoll, duration) == 0x44);

/// from one name of a loading picture to the next in the game's texts
inline constexpr u32 LoadingPictureNameBytes = 0x24;

} // namespace Core::Binding
