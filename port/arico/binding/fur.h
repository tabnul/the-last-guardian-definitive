// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: fur. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct FurMaterial {
    u8 unused_000[0x40];
    u32 material_bits;
    u8 unused_044[0xdc];
    u64 strands; ///< address of the FurStrands
    u64 shape; ///< address of the FurShape
    u8 unused_130[0xa8];
    u64 fur_control;
    u8 unused_1e0[0x8];
    u64 textures; ///< array of Texture addresses, one per part
    u8 unused_1f0[0x28];
    u64 other_textures; ///< array of Texture addresses, one per part
    u8 unused_220[0xb8];
    float shares[2];
    u8 unused_2e0[0xc];
    float falloff_inverse;
    u8 unused_2f0[0x10];
    float skin_colour[4];
    u8 layer_state[0x30]; ///< handed on as a whole; the length is not known
    float weights[0x17];
    float damping;
    float third_colour[4];
    float fourth_colour[4];
    float first_colour[4];
    float second_colour[4];
    u32 pattern_words[4];
    u8 unused_3f0[0x50];
    float last_damping;
    u8 unused_444[0x8];
    float wave;
    float sway;
};
static_assert(offsetof(FurMaterial, material_bits) == 0x40);
static_assert(offsetof(FurMaterial, strands) == 0x120);
static_assert(offsetof(FurMaterial, shape) == 0x128);
static_assert(offsetof(FurMaterial, fur_control) == 0x1d8);
static_assert(offsetof(FurMaterial, textures) == 0x1e8);
static_assert(offsetof(FurMaterial, other_textures) == 0x218);
static_assert(offsetof(FurMaterial, shares) == 0x2d8);
static_assert(offsetof(FurMaterial, falloff_inverse) == 0x2ec);
static_assert(offsetof(FurMaterial, skin_colour) == 0x300);
static_assert(offsetof(FurMaterial, layer_state) == 0x310);
static_assert(offsetof(FurMaterial, weights) == 0x340);
static_assert(offsetof(FurMaterial, damping) == 0x39c);
static_assert(offsetof(FurMaterial, third_colour) == 0x3a0);
static_assert(offsetof(FurMaterial, fourth_colour) == 0x3b0);
static_assert(offsetof(FurMaterial, first_colour) == 0x3c0);
static_assert(offsetof(FurMaterial, second_colour) == 0x3d0);
static_assert(offsetof(FurMaterial, pattern_words) == 0x3e0);
static_assert(offsetof(FurMaterial, last_damping) == 0x440);
static_assert(offsetof(FurMaterial, wave) == 0x44c);
static_assert(offsetof(FurMaterial, sway) == 0x450);

struct FurControl {
    u8 unused_000[0x28];
    u64 owner_node; ///< address of the SceneNode
    u8 unused_030[0x8];
    GameArray parts; ///< addresses of FurPart
    u8 fur_bits[4]; ///< byte 0, bit 0: shown; bit 3: Trico's; bit 4: the bird's; bit 5: owner looked up
    u32 carried_bits; ///< fur_bits kept for the next frame
    s32 wanted_look; ///< which slots show
    s32 shown_look;
    GameArray slots; ///< addresses of the wing and tail nodes
    float weights[0x15];
    u8 unused_0cc[0x4];
    u64 weight_scales; ///< address of one float for each weight
    u8 unused_0d8[0x10];
    u8 first_colour[4];
    float first_strength;
    u8 second_colour[4];
    float second_strength;
    float wave;
    u8 third_colour[4];
    float third_strength;
    u8 fourth_colour[4];
    float fourth_strength;
    float sway;
    float falloff;
    float share_percents[2];
    float shape_scale;
    float shape_weights[2];
    u32 state_words[4];
    u32 layer_word;
    s32 layer_count;
    u32 layer_words[3];
    u8 skin_colour[4];
    float skin_strength;
    u32 wind_word;
    u32 pattern_word;
    u32 kind_hash;
    GameArray shells; ///< addresses of nodes; only the first shows
    GameArray params; ///< addresses of FurParam, one for each part
    u64 shape_component; ///< address of the FurShapeComponent
    u64 first_weight_source; ///< address of the FurWeightSource
    u64 second_weight_source; ///< address of the FurWeightSource
    u64 skin_set; ///< address of the SkinSet
    u64 wind; ///< address
    u8 unused_1b8[0x18];
    u32 restore_frames; ///< frames the restoring still blocks the saving
    u32 save_frames; ///< frames until the fur is saved
    s32 skin_frames; ///< frames until the fur and the skin are written out
};
static_assert(offsetof(FurControl, owner_node) == 0x28);
static_assert(offsetof(FurControl, parts) == 0x38);
static_assert(offsetof(FurControl, fur_bits) == 0x50);
static_assert(offsetof(FurControl, carried_bits) == 0x54);
static_assert(offsetof(FurControl, wanted_look) == 0x58);
static_assert(offsetof(FurControl, shown_look) == 0x5c);
static_assert(offsetof(FurControl, slots) == 0x60);
static_assert(offsetof(FurControl, weights) == 0x78);
static_assert(offsetof(FurControl, weight_scales) == 0xd0);
static_assert(offsetof(FurControl, first_colour) == 0xe8);
static_assert(offsetof(FurControl, first_strength) == 0xec);
static_assert(offsetof(FurControl, second_colour) == 0xf0);
static_assert(offsetof(FurControl, second_strength) == 0xf4);
static_assert(offsetof(FurControl, wave) == 0xf8);
static_assert(offsetof(FurControl, third_colour) == 0xfc);
static_assert(offsetof(FurControl, third_strength) == 0x100);
static_assert(offsetof(FurControl, fourth_colour) == 0x104);
static_assert(offsetof(FurControl, fourth_strength) == 0x108);
static_assert(offsetof(FurControl, sway) == 0x10c);
static_assert(offsetof(FurControl, falloff) == 0x110);
static_assert(offsetof(FurControl, share_percents) == 0x114);
static_assert(offsetof(FurControl, shape_scale) == 0x11c);
static_assert(offsetof(FurControl, shape_weights) == 0x120);
static_assert(offsetof(FurControl, state_words) == 0x128);
static_assert(offsetof(FurControl, layer_word) == 0x138);
static_assert(offsetof(FurControl, layer_count) == 0x13c);
static_assert(offsetof(FurControl, layer_words) == 0x140);
static_assert(offsetof(FurControl, skin_colour) == 0x14c);
static_assert(offsetof(FurControl, skin_strength) == 0x150);
static_assert(offsetof(FurControl, wind_word) == 0x154);
static_assert(offsetof(FurControl, pattern_word) == 0x158);
static_assert(offsetof(FurControl, kind_hash) == 0x15c);
static_assert(offsetof(FurControl, shells) == 0x160);
static_assert(offsetof(FurControl, params) == 0x178);
static_assert(offsetof(FurControl, shape_component) == 0x190);
static_assert(offsetof(FurControl, first_weight_source) == 0x198);
static_assert(offsetof(FurControl, second_weight_source) == 0x1a0);
static_assert(offsetof(FurControl, skin_set) == 0x1a8);
static_assert(offsetof(FurControl, wind) == 0x1b0);
static_assert(offsetof(FurControl, restore_frames) == 0x1d0);
static_assert(offsetof(FurControl, save_frames) == 0x1d4);
static_assert(offsetof(FurControl, skin_frames) == 0x1d8);

struct FurPart {
    u8 unused_000[0x28];
    u64 owner_node; ///< address of the SceneNode
    u8 unused_030[0x8];
    u32 part_bits; ///< bit 0: shown
    u8 unused_03c[0x64];
    u64 material; ///< address of the FurMaterial
    u8 unused_0a8[0x18];
    float bounds_low[4];
    float bounds_high[4];
};
static_assert(offsetof(FurPart, owner_node) == 0x28);
static_assert(offsetof(FurPart, part_bits) == 0x38);
static_assert(offsetof(FurPart, material) == 0xa0);
static_assert(offsetof(FurPart, bounds_low) == 0xc0);
static_assert(offsetof(FurPart, bounds_high) == 0xd0);

struct FurParam {
    u8 unused_000[0x28];
    u64 strands; ///< address of the FurStrands
    u64 shape; ///< address of the FurShape
    u32 name_hash;
};
static_assert(offsetof(FurParam, strands) == 0x28);
static_assert(offsetof(FurParam, shape) == 0x30);
static_assert(offsetof(FurParam, name_hash) == 0x38);

struct FurStrands {
    u8 unused_000[0x28];
    GameArray strands; ///< addresses
    u8 unused_040[0x168];
    u32 wind_word;
};
static_assert(offsetof(FurStrands, strands) == 0x28);
static_assert(offsetof(FurStrands, wind_word) == 0x1a8);

struct FurShape {
    u8 unused_000[0x3c];
    float scale;
};
static_assert(offsetof(FurShape, scale) == 0x3c);

struct FurShapeComponent {
    u8 unused_000[0x598];
    GameArray weights; ///< one float each
    float shape_weights[2];
};
static_assert(offsetof(FurShapeComponent, weights) == 0x598);
static_assert(offsetof(FurShapeComponent, shape_weights) == 0x5b0);

struct FurWeightSource {
    u8 unused_000[0x100];
    float weight;
};
static_assert(offsetof(FurWeightSource, weight) == 0x100);

/// says which node fills a slot
struct FurSlotItem {
    u8 unused_000[0x28];
    u64 owner_node; ///< address of the SceneNode
    u32 active;
    u8 unused_034[0x24];
    u32 slot_name; ///< interned name
};
static_assert(offsetof(FurSlotItem, owner_node) == 0x28);
static_assert(offsetof(FurSlotItem, active) == 0x30);
static_assert(offsetof(FurSlotItem, slot_name) == 0x58);

struct FurRecord {
    u32 kind; ///< 0 and 1: a fur part; 2: the skin bits
    u32 byte_count;
    u32 start; ///< from the start of the buffer
};
static_assert(offsetof(FurRecord, kind) == 0x0);
static_assert(offsetof(FurRecord, byte_count) == 0x4);
static_assert(offsetof(FurRecord, start) == 0x8);
static_assert(sizeof(FurRecord) == 0xc);

struct FurRecordList {
    u32 count;
    FurRecord records[1];
};
static_assert(offsetof(FurRecordList, count) == 0x0);
static_assert(offsetof(FurRecordList, records) == 0x4);

struct SkinSet {
    u8 unused_000[0x1a0];
    GameArray entries; ///< SkinEntry entries
    u32 skin_bits;
    u8 unused_1bc[0x98];
    u8 colour[4];
    float strength;
};
static_assert(offsetof(SkinSet, entries) == 0x1a0);
static_assert(offsetof(SkinSet, skin_bits) == 0x1b8);
static_assert(offsetof(SkinSet, colour) == 0x254);
static_assert(offsetof(SkinSet, strength) == 0x258);

struct SkinEntry {
    u64 owner; ///< address of a named object
    u8 unused_008[0x8];
    u64 bits; ///< address of a u32 for each bit
    u32 bit_count;
    u8 unused_01c[0x4];
};
static_assert(offsetof(SkinEntry, owner) == 0x0);
static_assert(offsetof(SkinEntry, bits) == 0x10);
static_assert(offsetof(SkinEntry, bit_count) == 0x18);
static_assert(sizeof(SkinEntry) == 0x20);

/// "one strand of fur, as far as our code reads it"
struct FurStrand {
    u8 unused_000[0x50];
    float push;
    u8 unused_054[0xc];
    float lift;
};
static_assert(offsetof(FurStrand, push) == 0x50);
static_assert(offsetof(FurStrand, lift) == 0x60);

} // namespace Core::Binding
