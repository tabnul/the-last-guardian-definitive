// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: spell. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct SpellLibrary {
    u8 unused_000[0x30];
    u64 settings; ///< address of the SpellSettings
    GameArray parameter_sets; ///< addresses of SpellParameters
};
static_assert(offsetof(SpellLibrary, settings) == 0x30);
static_assert(offsetof(SpellLibrary, parameter_sets) == 0x38);

struct SpellSettings {
    u8 unused_000[0x30];
    float glyph_fade;
    u8 unused_034[0x24];
    u64 voice; ///< address of the VoiceEmitter
};
static_assert(offsetof(SpellSettings, glyph_fade) == 0x30);
static_assert(offsetof(SpellSettings, voice) == 0x58);

struct VoiceEmitter {
    u8 unused_000[0x18];
    u64 class_record; ///< address
    u8 unused_020[0x4];
    u32 voice_bits; ///< bit 0: does not play itself; bit 1: not with idle parts
    GameArray parts; ///< addresses of VoicePart
};
static_assert(offsetof(VoiceEmitter, class_record) == 0x18);
static_assert(offsetof(VoiceEmitter, voice_bits) == 0x24);
static_assert(offsetof(VoiceEmitter, parts) == 0x28);

struct VoicePart {
    u8 unused_000[0x48];
    u32 busy;
};
static_assert(offsetof(VoicePart, busy) == 0x48);

struct SpellParameters {
    u8 unused_000[0xc];
    u32 name; ///< interned name
    u8 unused_010[0x18];
    u32 kind_word;
    s32 glyph_count;
    float start_speed;
    s32 take_limit; ///< most glyphs one cell gives in a step, plus one
    float slow_rate; ///< change of the speed in a second
    float fast_rate;
    float phase_times[4]; ///< seconds: speeding up, fast, slowing down, slow
    u8 unused_050[0x14];
    s32 end_rule; ///< negative: does not end by itself
    float low_brightness;
    float high_brightness;
    float opening_time; ///< seconds
    float closing_time;
    float veil_time;
    u8 unused_07c[0x14];
    float pause_after; ///< seconds until the next spell may start
};
static_assert(offsetof(SpellParameters, name) == 0xc);
static_assert(offsetof(SpellParameters, kind_word) == 0x28);
static_assert(offsetof(SpellParameters, glyph_count) == 0x2c);
static_assert(offsetof(SpellParameters, start_speed) == 0x30);
static_assert(offsetof(SpellParameters, take_limit) == 0x34);
static_assert(offsetof(SpellParameters, slow_rate) == 0x38);
static_assert(offsetof(SpellParameters, fast_rate) == 0x3c);
static_assert(offsetof(SpellParameters, phase_times) == 0x40);
static_assert(offsetof(SpellParameters, end_rule) == 0x64);
static_assert(offsetof(SpellParameters, low_brightness) == 0x68);
static_assert(offsetof(SpellParameters, high_brightness) == 0x6c);
static_assert(offsetof(SpellParameters, opening_time) == 0x70);
static_assert(offsetof(SpellParameters, closing_time) == 0x74);
static_assert(offsetof(SpellParameters, veil_time) == 0x78);
static_assert(offsetof(SpellParameters, pause_after) == 0x90);

struct GlyphLink {
    u32 kind; ///< 2: linked
    u8 unused_004[0xc];
    u64 partner; ///< address of the other glyph's link_end
    u32 partner_slot;
    u8 unused_01c[0x1c];
    float offset[2];
    u8 unused_040[0x8];
};
static_assert(offsetof(GlyphLink, kind) == 0x0);
static_assert(offsetof(GlyphLink, partner) == 0x10);
static_assert(offsetof(GlyphLink, partner_slot) == 0x18);
static_assert(offsetof(GlyphLink, offset) == 0x38);
static_assert(sizeof(GlyphLink) == 0x48);

struct GlyphPull {
    u8 unused_000[0x4];
    s32 corner;
};
static_assert(offsetof(GlyphPull, corner) == 0x4);

struct Glyph {
    u32 state; ///< 1 waits, 2 shown, 3 fades, 4 dies
    u8 unused_004[0x4];
    float show_time; ///< seconds left
    float wait_time;
    float position[2];
    u8 unused_018[0x110];
    u64 link_end; ///< what other glyphs link to
    s32 kind; ///< -1: free
    float centre[2]; ///< on the screen
    u8 unused_13c[0x54];
    float frame[9]; ///< x axis, y axis and place
    float screen_frame[9]; ///< frame in pixels
    u32 colour;
    u8 unused_1dc[0x4];
    float sheet_box[4]; ///< left, top, right, bottom in the glyph sheet
    u8 animates;
    u8 sheet_flag;
    u8 unused_1f2[0x2];
    u32 animation_kind;
    float animation_rate;
    float animation_step; ///< seconds
    float animation_clock;
    u16 sheet_frame;
    u8 has_links;
    u8 unused_207[0x1];
    u32 link_kind;
    s32 pull_count;
    u8 unused_210[0x10];
    GlyphLink links[8];
    u8 unused_460[0xa4];
    u32 style;
    u8 unused_508[0x8];
    u64 pulls[8]; ///< addresses of GlyphPull
    u8 unused_550[0x30];
    float strength; ///< 0: dead
    u8 unused_584[0x10];
    s32 place; ///< number of its screen place; -1: none
};
static_assert(offsetof(Glyph, state) == 0x0);
static_assert(offsetof(Glyph, show_time) == 0x8);
static_assert(offsetof(Glyph, wait_time) == 0xc);
static_assert(offsetof(Glyph, position) == 0x10);
static_assert(offsetof(Glyph, link_end) == 0x128);
static_assert(offsetof(Glyph, kind) == 0x130);
static_assert(offsetof(Glyph, centre) == 0x134);
static_assert(offsetof(Glyph, frame) == 0x190);
static_assert(offsetof(Glyph, screen_frame) == 0x1b4);
static_assert(offsetof(Glyph, colour) == 0x1d8);
static_assert(offsetof(Glyph, sheet_box) == 0x1e0);
static_assert(offsetof(Glyph, animates) == 0x1f0);
static_assert(offsetof(Glyph, sheet_flag) == 0x1f1);
static_assert(offsetof(Glyph, animation_kind) == 0x1f4);
static_assert(offsetof(Glyph, animation_rate) == 0x1f8);
static_assert(offsetof(Glyph, animation_step) == 0x1fc);
static_assert(offsetof(Glyph, animation_clock) == 0x200);
static_assert(offsetof(Glyph, sheet_frame) == 0x204);
static_assert(offsetof(Glyph, has_links) == 0x206);
static_assert(offsetof(Glyph, link_kind) == 0x208);
static_assert(offsetof(Glyph, pull_count) == 0x20c);
static_assert(offsetof(Glyph, links) == 0x220);
static_assert(offsetof(Glyph, style) == 0x504);
static_assert(offsetof(Glyph, pulls) == 0x510);
static_assert(offsetof(Glyph, strength) == 0x580);
static_assert(offsetof(Glyph, place) == 0x594);

struct SpellSystem {
    u8 unused_000[0x98];
    u64 effect_owner;
    u8 active;
    u8 waiting;
    u8 finished;
    u8 tinted;
    u32 state; ///< 1 and 2 opening, 3 playing, 4 ending, 5 to 8 closing
    float state_clock; ///< seconds
    u8 unused_0ac[0x4];
    u32 kind; ///< 2 and 3 end behind the veil
    u32 kind_word;
    u32 speed_phase;
    float speed;
    float phase_clock;
    float phase_time;
    float first_rate;
    float last_rate;
    u8 unused_0d0[0xc];
    s32 glyph_count;
    s32 glyph_limit;
    u8 unused_0e4[0x8];
    float low_brightness;
    float high_brightness;
    float brightness;
    float brightness_range;
    float dim_level;
    u8 unused_100[0x4];
    float background_level;
    float background_time; ///< seconds
    float veil_time;
    float pause; ///< seconds until a spell may start
    u8 unused_114[0x4];
    GameArray free_glyphs; ///< addresses of Glyph
    GameArray cells[0xc]; ///< addresses of Glyph
    u64 message_queue; ///< address
    GameArray places[0x10]; ///< addresses of Glyph, by screen place
    u8 unused_3d8[0x489f8];
    u32 step_word;
    u8 unused_48dd4[0xa0];
    u32 second_step_word;
    u8 unused_48e78[0x8];
    u64 background; ///< address
    u64 lamp; ///< address of the SpellLamp
    u8 veil_colour[4];
    float veil_scale;
    u8 unused_48e98[0x4];
    float start_delay; ///< seconds
    u32 next_name; ///< interned name
    float skin_value; ///< negative: the one of the PlayCounters counts
    u64 parameters; ///< address of the SpellParameters
};
static_assert(offsetof(SpellSystem, effect_owner) == 0x98);
static_assert(offsetof(SpellSystem, active) == 0xa0);
static_assert(offsetof(SpellSystem, waiting) == 0xa1);
static_assert(offsetof(SpellSystem, finished) == 0xa2);
static_assert(offsetof(SpellSystem, tinted) == 0xa3);
static_assert(offsetof(SpellSystem, state) == 0xa4);
static_assert(offsetof(SpellSystem, state_clock) == 0xa8);
static_assert(offsetof(SpellSystem, kind) == 0xb0);
static_assert(offsetof(SpellSystem, kind_word) == 0xb4);
static_assert(offsetof(SpellSystem, speed_phase) == 0xb8);
static_assert(offsetof(SpellSystem, speed) == 0xbc);
static_assert(offsetof(SpellSystem, phase_clock) == 0xc0);
static_assert(offsetof(SpellSystem, phase_time) == 0xc4);
static_assert(offsetof(SpellSystem, first_rate) == 0xc8);
static_assert(offsetof(SpellSystem, last_rate) == 0xcc);
static_assert(offsetof(SpellSystem, glyph_count) == 0xdc);
static_assert(offsetof(SpellSystem, glyph_limit) == 0xe0);
static_assert(offsetof(SpellSystem, low_brightness) == 0xec);
static_assert(offsetof(SpellSystem, high_brightness) == 0xf0);
static_assert(offsetof(SpellSystem, brightness) == 0xf4);
static_assert(offsetof(SpellSystem, brightness_range) == 0xf8);
static_assert(offsetof(SpellSystem, dim_level) == 0xfc);
static_assert(offsetof(SpellSystem, background_level) == 0x104);
static_assert(offsetof(SpellSystem, background_time) == 0x108);
static_assert(offsetof(SpellSystem, veil_time) == 0x10c);
static_assert(offsetof(SpellSystem, pause) == 0x110);
static_assert(offsetof(SpellSystem, free_glyphs) == 0x118);
static_assert(offsetof(SpellSystem, cells) == 0x130);
static_assert(offsetof(SpellSystem, message_queue) == 0x250);
static_assert(offsetof(SpellSystem, places) == 0x258);
static_assert(offsetof(SpellSystem, step_word) == 0x48dd0);
static_assert(offsetof(SpellSystem, second_step_word) == 0x48e74);
static_assert(offsetof(SpellSystem, background) == 0x48e80);
static_assert(offsetof(SpellSystem, lamp) == 0x48e88);
static_assert(offsetof(SpellSystem, veil_colour) == 0x48e90);
static_assert(offsetof(SpellSystem, veil_scale) == 0x48e94);
static_assert(offsetof(SpellSystem, start_delay) == 0x48e9c);
static_assert(offsetof(SpellSystem, next_name) == 0x48ea0);
static_assert(offsetof(SpellSystem, skin_value) == 0x48ea4);
static_assert(offsetof(SpellSystem, parameters) == 0x48ea8);

/// the SpellSystem as seen from its byte 0x98
struct SpellBody {
    u8 unused_000[0x44];
    s32 glyph_count;
    u8 unused_048[0x178];
    GameArray places[0x10]; ///< addresses of Glyph, by screen place
};
static_assert(offsetof(SpellBody, glyph_count) == 0x44);
static_assert(offsetof(SpellBody, places) == 0x1c0);

struct SpellLamp {
    u8 unused_000[0x28];
    float brightness;
};
static_assert(offsetof(SpellLamp, brightness) == 0x28);

struct SkinMaterial {
    u8 unused_000[0xb4];
    float skin_value;
};
static_assert(offsetof(SkinMaterial, skin_value) == 0xb4);

/// a ScriptMessage with a console command
struct ConsoleMessage {
    u8 unused_000[0x18];
    u8 text[0x400];
};
static_assert(offsetof(ConsoleMessage, text) == 0x18);

/// one entry of the table of glyph styles
struct GlyphStyle {
    float scales[8][2];
};
static_assert(sizeof(GlyphStyle) == 0x40);

} // namespace Core::Binding
