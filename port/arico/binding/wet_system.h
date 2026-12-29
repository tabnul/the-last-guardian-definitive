// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: wet system. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct WetStepConstants {
    u32 step_number;
    float frame_step;
    u8 unused_008[0x8];
};
static_assert(offsetof(WetStepConstants, step_number) == 0x0);
static_assert(offsetof(WetStepConstants, frame_step) == 0x4);
static_assert(sizeof(WetStepConstants) == 0x10);

struct WetBox {
    float low[3];
    u8 unused_00c[0x4];
    float high[3];
    u8 unused_01c[0x4];
};
static_assert(offsetof(WetBox, low) == 0x0);
static_assert(offsetof(WetBox, high) == 0x10);
static_assert(sizeof(WetBox) == 0x20);

/// the systems that keep surfaces wet
struct WetSystemList {
    u8 unused_000[0x50];
    GameArray systems; ///< WetSystem addresses
    s32 update_wanted;
    u8 unused_06c[0x4];
    s32 lock;
    s32 update_state;
    s32 ring_index;
    u8 unused_07c[0x4];
    WetStepConstants step_constants;
    u64 step_constant_buffer;
    u8 unused_098[0x8];
    GameArray surfaces[2]; ///< two lists, used in turn
};
static_assert(offsetof(WetSystemList, systems) == 0x50);
static_assert(offsetof(WetSystemList, update_wanted) == 0x68);
static_assert(offsetof(WetSystemList, lock) == 0x70);
static_assert(offsetof(WetSystemList, update_state) == 0x74);
static_assert(offsetof(WetSystemList, ring_index) == 0x78);
static_assert(offsetof(WetSystemList, step_constants) == 0x80);
static_assert(offsetof(WetSystemList, step_constant_buffer) == 0x90);
static_assert(offsetof(WetSystemList, surfaces) == 0xa0);

/// what a surface's step is worked out with
struct WetIntersectConstants {
    u32 step_word;
    float fade_share;
    u32 paired_word; ///< the second half of WetSystem.paired_words
    u32 zero[5];
    float inverse_size[2]; ///< 1 / WetSurface.size
    u32 surface_words[2];
    float matrix[0x10]; ///< the box's matrix times the placement's
    u64 paired_words[4]; ///< of the WetBoxRecord, like the next two
    u64 other_paired_words[4];
    u32 box_words[4];
};
static_assert(offsetof(WetIntersectConstants, step_word) == 0x0);
static_assert(offsetof(WetIntersectConstants, fade_share) == 0x4);
static_assert(offsetof(WetIntersectConstants, paired_word) == 0x8);
static_assert(offsetof(WetIntersectConstants, zero) == 0xc);
static_assert(offsetof(WetIntersectConstants, inverse_size) == 0x20);
static_assert(offsetof(WetIntersectConstants, surface_words) == 0x28);
static_assert(offsetof(WetIntersectConstants, matrix) == 0x30);
static_assert(offsetof(WetIntersectConstants, paired_words) == 0x70);
static_assert(offsetof(WetIntersectConstants, other_paired_words) == 0x90);
static_assert(offsetof(WetIntersectConstants, box_words) == 0xb0);
static_assert(sizeof(WetIntersectConstants) == 0xc0);

struct WetForceConstants {
    float placement_matrix[0x10];
    float colour[4];
    u32 water_count; ///< entries in use in the water's buffer
};
static_assert(offsetof(WetForceConstants, placement_matrix) == 0x0);
static_assert(offsetof(WetForceConstants, colour) == 0x40);
static_assert(offsetof(WetForceConstants, water_count) == 0x50);
static_assert(sizeof(WetForceConstants) == 0x54);

struct WetSystem {
    u8 unused_000[0x28];
    u64 placement; ///< address of a WetPlacement
    s32 active;
    u8 unused_034[0x20];
    s32 box_index; ///< the box in use
    u8 unused_058[0x8];
    WetIntersectConstants intersect_constants;
    u64 intersect_constant_buffer;
    u8 unused_128[0x8];
    WetForceConstants force_constants;
    u8 unused_184[0xc];
    u64 force_constant_buffer;
    u8 unused_198[0x8];
    GameArray jobs; ///< WetJob entries
    u8 readback_flags; ///< bit 2: a copy for the processor is wanted
    u8 unused_1b9[0x3];
    u32 step_word;
    u64 paired_words;
    u32 step_number;
    u8 unused_1cc[0x8];
    s32 jobs_wanted;
    u8 unused_1d8[0x38];
    WetBox boxes[2];
    s32 user_count;
    u8 colour[4];
    float brightness;
};
static_assert(offsetof(WetSystem, placement) == 0x28);
static_assert(offsetof(WetSystem, active) == 0x30);
static_assert(offsetof(WetSystem, box_index) == 0x54);
static_assert(offsetof(WetSystem, intersect_constants) == 0x60);
static_assert(offsetof(WetSystem, intersect_constant_buffer) == 0x120);
static_assert(offsetof(WetSystem, force_constants) == 0x130);
static_assert(offsetof(WetSystem, force_constant_buffer) == 0x190);
static_assert(offsetof(WetSystem, jobs) == 0x1a0);
static_assert(offsetof(WetSystem, readback_flags) == 0x1b8);
static_assert(offsetof(WetSystem, step_word) == 0x1bc);
static_assert(offsetof(WetSystem, paired_words) == 0x1c0);
static_assert(offsetof(WetSystem, step_number) == 0x1c8);
static_assert(offsetof(WetSystem, jobs_wanted) == 0x1d4);
static_assert(offsetof(WetSystem, boxes) == 0x210);
static_assert(offsetof(WetSystem, user_count) == 0x250);
static_assert(offsetof(WetSystem, colour) == 0x254);
static_assert(offsetof(WetSystem, brightness) == 0x258);

/// one mesh to make wet
struct WetJob {
    u8 unused_000[0x8];
    u64 staging_buffer; ///< a GpuBufferObject
    u64 destination; ///< where the processor's copy goes
    s32 value_count; ///< values of four bytes to work on
    u8 unused_01c[0x4];
};
static_assert(offsetof(WetJob, staging_buffer) == 0x8);
static_assert(offsetof(WetJob, destination) == 0x10);
static_assert(offsetof(WetJob, value_count) == 0x18);
static_assert(sizeof(WetJob) == 0x20);

/// an object that can touch a WetSystem
struct WetSurface {
    u8 unused_000[0x38];
    u64 box_holder;
    u64 wetness_texture;
    u8 unused_048[0x18];
    u32 first_word;
    u8 unused_064[0x4];
    u32 second_word;
    u8 unused_06c[0x34];
    float size[2];
    u8 unused_0a8[0x48];
    u64 default_texture;
};
static_assert(offsetof(WetSurface, box_holder) == 0x38);
static_assert(offsetof(WetSurface, wetness_texture) == 0x40);
static_assert(offsetof(WetSurface, first_word) == 0x60);
static_assert(offsetof(WetSurface, second_word) == 0x68);
static_assert(offsetof(WetSurface, size) == 0xa0);
static_assert(offsetof(WetSurface, default_texture) == 0xf0);

struct WetBoxHolder {
    u8 unused_000[0x28];
    u64 box_record;
    s32 in_use;
};
static_assert(offsetof(WetBoxHolder, box_record) == 0x28);
static_assert(offsetof(WetBoxHolder, in_use) == 0x30);

struct WetBoxRecord {
    u8 unused_000[0x24];
    u8 box_flags;
    u8 unused_025[0x4b];
    u64 paired_words[4];
    u64 other_paired_words[4];
    float matrix[0x10];
    u8 unused_0f0[0x60];
    u32 first_word;
    u8 unused_154[0x4];
    u32 third_word;
    u8 unused_15c[0x4];
    u32 second_word;
    u8 unused_164[0x4];
    u32 fourth_word;
    u8 unused_16c[0x4];
    float box_low[3];
    u8 unused_17c[0x4];
    float box_high[3];
};
static_assert(offsetof(WetBoxRecord, box_flags) == 0x24);
static_assert(offsetof(WetBoxRecord, paired_words) == 0x70);
static_assert(offsetof(WetBoxRecord, other_paired_words) == 0x90);
static_assert(offsetof(WetBoxRecord, matrix) == 0xb0);
static_assert(offsetof(WetBoxRecord, first_word) == 0x150);
static_assert(offsetof(WetBoxRecord, third_word) == 0x158);
static_assert(offsetof(WetBoxRecord, second_word) == 0x160);
static_assert(offsetof(WetBoxRecord, fourth_word) == 0x168);
static_assert(offsetof(WetBoxRecord, box_low) == 0x170);
static_assert(offsetof(WetBoxRecord, box_high) == 0x180);

/// The texture a wet surface draws into.
struct WetnessTexture {
    u8 unused_000[0x30];
    s32 made;
    u8 unused_034[0x1c];
    u32 size_words[2];
    s32 ready;
    u8 unused_05c[0xac];
    u64 render_texture;
};
static_assert(offsetof(WetnessTexture, made) == 0x30);
static_assert(offsetof(WetnessTexture, size_words) == 0x50);
static_assert(offsetof(WetnessTexture, ready) == 0x58);
static_assert(offsetof(WetnessTexture, render_texture) == 0x108);
static_assert(sizeof(WetnessTexture) == 0x110);

/// The picture behind a wet surface's texture.
struct WetnessTarget {
    u8 unused_000[0x108];
    u64 view;
};
static_assert(offsetof(WetnessTarget, view) == 0x108);
static_assert(sizeof(WetnessTarget) == 0x110);

/// Where a WetSystem stands in the world. Our code only reads its matrix.
struct WetPlacement {
    u8 unused_000[0x70];
    float matrix[0x10];
};
static_assert(offsetof(WetPlacement, matrix) == 0x70);

/// one entry of WetSystemList::surfaces
struct WetSurfaceEntry {
    u64 surface; ///< address of the WetSurface
    u8 unused_008[0x8];
};
static_assert(offsetof(WetSurfaceEntry, surface) == 0x0);
static_assert(sizeof(WetSurfaceEntry) == 0x10);

} // namespace Core::Binding
