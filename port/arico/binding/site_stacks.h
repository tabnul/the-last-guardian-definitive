// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the stacks of the game's functions at the places where native_site_gen.cpp takes over. Known only from what that code does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct LightingInput {
    u64 view;
    u64 unused_08;
};
static_assert(sizeof(LightingInput) == 0x10);

/// stack of the loop that tests rays against meshes
struct RayTestStack {
    u8 unused_000[0x40];
    u64 staging;
    u64 update_source;
    u64 context;
    u8 unused_058[0x18];
    u32 test_count;
    u8 unused_074[0x14];
    u32 group_index;
    u8 unused_08c[0x4];
    u64 second_input;
    u32 first_test;
    u8 unused_09c[0x4];
    u64 mesh_node;
    u64 render_device;
    u8 unused_0b0[0x30];
    u64 input_views[3];
};
static_assert(offsetof(RayTestStack, staging) == 0x40);
static_assert(offsetof(RayTestStack, update_source) == 0x48);
static_assert(offsetof(RayTestStack, context) == 0x50);
static_assert(offsetof(RayTestStack, test_count) == 0x70);
static_assert(offsetof(RayTestStack, group_index) == 0x88);
static_assert(offsetof(RayTestStack, second_input) == 0x90);
static_assert(offsetof(RayTestStack, first_test) == 0x98);
static_assert(offsetof(RayTestStack, mesh_node) == 0xa0);
static_assert(offsetof(RayTestStack, render_device) == 0xa8);
static_assert(offsetof(RayTestStack, input_views) == 0xe0);

/// stack of the loop that tests boxes against meshes
struct BoxTestStack {
    u8 unused_000[0x40];
    u64 staging;
    u64 update_source;
    u64 context;
    u32 test_count;
    u8 unused_05c[0x4];
    u64 third_input;
    u8 unused_068[0x8];
    u64 second_input;
    u8 unused_078[0x20];
    u64 first_input;
    u32 group_index;
    u8 unused_0a4[0x4];
    u64 render_device;
    u8 unused_0b0[0x8];
    u32 first_test;
    u8 unused_0bc[0x84];
    u64 input_views[4];
};
static_assert(offsetof(BoxTestStack, staging) == 0x40);
static_assert(offsetof(BoxTestStack, update_source) == 0x48);
static_assert(offsetof(BoxTestStack, context) == 0x50);
static_assert(offsetof(BoxTestStack, test_count) == 0x58);
static_assert(offsetof(BoxTestStack, third_input) == 0x60);
static_assert(offsetof(BoxTestStack, second_input) == 0x70);
static_assert(offsetof(BoxTestStack, first_input) == 0x98);
static_assert(offsetof(BoxTestStack, group_index) == 0xa0);
static_assert(offsetof(BoxTestStack, render_device) == 0xa8);
static_assert(offsetof(BoxTestStack, first_test) == 0xb8);
static_assert(offsetof(BoxTestStack, input_views) == 0x140);

/// stack of the loops over the vertex clusters
struct ClusterLoopStack {
    u8 unused_000[0x30];
    u32 shader_index; ///< the shader the loop set last
    u8 unused_034[0x24];
    u64 write_view;
    u64 input_views[6];
    u64 constant_buffers[2];
};
static_assert(offsetof(ClusterLoopStack, shader_index) == 0x30);
static_assert(offsetof(ClusterLoopStack, write_view) == 0x58);
static_assert(offsetof(ClusterLoopStack, input_views) == 0x60);
static_assert(offsetof(ClusterLoopStack, constant_buffers) == 0x90);

/// stack of the loops over the ripple fields
struct RippleLoopStack {
    u8 unused_000[0x80];
    u64 system;
    u64 constant_table; ///< where the array of constant buffers is
    u64 write_table;
    u8 unused_098[0x10];
    u64 input_table;
    u8 unused_0b0[0x8];
    u64 constant_buffer;
    u64 input_views[4];
    u8 unused_0e0[0x10];
    u64 write_views[2];
};
static_assert(offsetof(RippleLoopStack, system) == 0x80);
static_assert(offsetof(RippleLoopStack, constant_table) == 0x88);
static_assert(offsetof(RippleLoopStack, write_table) == 0x90);
static_assert(offsetof(RippleLoopStack, input_table) == 0xa8);
static_assert(offsetof(RippleLoopStack, constant_buffer) == 0xb8);
static_assert(offsetof(RippleLoopStack, input_views) == 0xc0);
static_assert(offsetof(RippleLoopStack, write_views) == 0xf0);

/// stack of the loops that test items against meshes
struct ItemTestStack {
    u8 unused_000[0x18];
    u64 staging;
    u8 unused_020[0x8];
    u64 update_source;
    u8 unused_030[0x10];
    u64 counter;
    u64 count_c;
    u64 count_b;
    u64 count_a;
    u8 unused_060[0x20];
    u64 second_input;
    u64 context;
    u8 unused_090[0x8];
    u64 first_input;
    u64 parts;
    u64 render_device;
    u8 unused_0b0[0x10];
    u64 first_index_owner;
    u8 unused_0c8[0x38];
    u64 input_views[5];
    u8 unused_128[0x18];
    float mesh_matrix[16];
};
static_assert(offsetof(ItemTestStack, staging) == 0x18);
static_assert(offsetof(ItemTestStack, update_source) == 0x28);
static_assert(offsetof(ItemTestStack, counter) == 0x40);
static_assert(offsetof(ItemTestStack, count_c) == 0x48);
static_assert(offsetof(ItemTestStack, count_b) == 0x50);
static_assert(offsetof(ItemTestStack, count_a) == 0x58);
static_assert(offsetof(ItemTestStack, second_input) == 0x80);
static_assert(offsetof(ItemTestStack, context) == 0x88);
static_assert(offsetof(ItemTestStack, first_input) == 0x98);
static_assert(offsetof(ItemTestStack, parts) == 0xa0);
static_assert(offsetof(ItemTestStack, render_device) == 0xa8);
static_assert(offsetof(ItemTestStack, first_index_owner) == 0xc0);
static_assert(offsetof(ItemTestStack, input_views) == 0x100);
static_assert(offsetof(ItemTestStack, mesh_matrix) == 0x140);

/// stack of the loop over the levels of the bloom pictures
struct BloomLevelStack {
    u8 unused_000[0xb0];
    u64 update_source;
    u8 unused_0b8[0x8];
    u32 group_height;
    u8 unused_0c4[0x4];
    u32 group_width;
    u8 unused_0cc[0x4];
    u64 level_word;
    u64 targets;
    u64 view_offset;
    u8 unused_0e8[0x28];
    u64 view_table;
    u8 unused_118[0x28];
    u64 write_view;
    u8 unused_148[0x38];
    u64 input_views[2];
};
static_assert(offsetof(BloomLevelStack, update_source) == 0xb0);
static_assert(offsetof(BloomLevelStack, group_height) == 0xc0);
static_assert(offsetof(BloomLevelStack, group_width) == 0xc8);
static_assert(offsetof(BloomLevelStack, level_word) == 0xd0);
static_assert(offsetof(BloomLevelStack, targets) == 0xd8);
static_assert(offsetof(BloomLevelStack, view_offset) == 0xe0);
static_assert(offsetof(BloomLevelStack, view_table) == 0x110);
static_assert(offsetof(BloomLevelStack, write_view) == 0x140);
static_assert(offsetof(BloomLevelStack, input_views) == 0x180);

/// stack around the pass with one view and one input
struct SmallTargetStack {
    u8 unused_000[0x80];
    u64 owner;
    u8 unused_088[0xb8];
    u64 write_view;
    u8 unused_148[0x38];
    u64 input_view;
};
static_assert(offsetof(SmallTargetStack, owner) == 0x80);
static_assert(offsetof(SmallTargetStack, write_view) == 0x140);
static_assert(offsetof(SmallTargetStack, input_view) == 0x180);

/// stack around the two passes that put the bloom pictures together
struct BloomMixStack {
    u8 unused_000[0x38];
    u64 second_pass_input;
    u64 level_views[4];
    u8 unused_060[0x30];
    u64 first_inputs[2];
    u8 unused_0a0[0x40];
    u64 saved_first_pair[2]; ///< copies of level_views[1] and [2]
    u8 unused_0f0[0x20];
    u64 saved_second_pair[2]; ///< copies of level_views[2] and [3]
    u8 unused_120[0x20];
    u64 write_view;
    u8 unused_148[0x38];
    u64 input_views[8];
};
static_assert(offsetof(BloomMixStack, second_pass_input) == 0x38);
static_assert(offsetof(BloomMixStack, level_views) == 0x40);
static_assert(offsetof(BloomMixStack, first_inputs) == 0x90);
static_assert(offsetof(BloomMixStack, saved_first_pair) == 0xe0);
static_assert(offsetof(BloomMixStack, saved_second_pair) == 0x110);
static_assert(offsetof(BloomMixStack, write_view) == 0x140);
static_assert(offsetof(BloomMixStack, input_views) == 0x180);

/// stack around the first pass of the bloom
struct BloomStartStack {
    u8 unused_000[0xc8];
    u64 third_input;
    u64 chosen_input;
    u64 targets;
    u64 fourth_input;
    u8 unused_0e8[0x28];
    u32 flag;
    u8 unused_114[0x2c];
    u64 write_views[5];
    u8 unused_168[0x18];
    u64 input_views[5];
};
static_assert(offsetof(BloomStartStack, third_input) == 0xc8);
static_assert(offsetof(BloomStartStack, chosen_input) == 0xd0);
static_assert(offsetof(BloomStartStack, targets) == 0xd8);
static_assert(offsetof(BloomStartStack, fourth_input) == 0xe0);
static_assert(offsetof(BloomStartStack, flag) == 0x110);
static_assert(offsetof(BloomStartStack, write_views) == 0x140);
static_assert(offsetof(BloomStartStack, input_views) == 0x180);

/// stack around the two fog passes
struct FogPassStack {
    u8 unused_000[0x220];
    u32 group_height;
    u8 unused_224[0xc];
    u32 group_width;
    u8 unused_234[0xc];
    u64 owner;
    u8 unused_248[0x48];
    u64 pointer;
    u8 unused_298[0xa8];
    u64 second_input;
    u8 unused_348[0x38];
    u64 first_input;
};
static_assert(offsetof(FogPassStack, group_height) == 0x220);
static_assert(offsetof(FogPassStack, group_width) == 0x230);
static_assert(offsetof(FogPassStack, owner) == 0x240);
static_assert(offsetof(FogPassStack, pointer) == 0x290);
static_assert(offsetof(FogPassStack, second_input) == 0x340);
static_assert(offsetof(FogPassStack, first_input) == 0x380);

/// stack around the pass with three inputs
struct LookupPassStack {
    u8 unused_000[0x380];
    u64 third_input;
};
static_assert(offsetof(LookupPassStack, third_input) == 0x380);

/// stack around the two passes that smooth the fog pictures; the slots are the ones FogPassStack uses for something else
struct FogSmoothStack {
    u8 unused_000[0x230];
    u64 first_texture;
    u8 unused_238[0x8];
    u64 second_texture;
    u8 unused_248[0x8];
    u32 width;
};
static_assert(offsetof(FogSmoothStack, first_texture) == 0x230);
static_assert(offsetof(FogSmoothStack, second_texture) == 0x240);
static_assert(offsetof(FogSmoothStack, width) == 0x250);

/// the arrays of views on the stack of the scene's drawing function; most of its passes fill them again
struct ScenePassStack {
    u8 unused_000[0x7c0];
    u64 first_views[2]; ///< write views or a constant buffer, whichever the pass needs
    u8 unused_7d0[0x50];
    u64 second_views[2]; ///< constant buffers or a write view, whichever the pass needs
    u8 unused_830[0x10];
    u64 write_view;
    u8 unused_848[0x18];
    u64 input_views[12];
};
static_assert(offsetof(ScenePassStack, first_views) == 0x7c0);
static_assert(offsetof(ScenePassStack, second_views) == 0x820);
static_assert(offsetof(ScenePassStack, write_view) == 0x840);
static_assert(offsetof(ScenePassStack, input_views) == 0x860);

/// stack around the three passes over the light tiles
struct TileLightStack {
    u8 unused_000[0x38];
    u64 group_height;
    u8 unused_040[0x8];
    u64 second_input;
    u64 third_input;
    u64 first_input;
    u8 unused_060[0x80];
    u64 last_input_views[8];
    u64 last_write_views[3];
    u8 unused_138[0x8];
    u64 input_views[7];
    u8 unused_178[0x8];
    u64 write_views[3];
    u64 constant_buffer;
};
static_assert(offsetof(TileLightStack, group_height) == 0x38);
static_assert(offsetof(TileLightStack, second_input) == 0x48);
static_assert(offsetof(TileLightStack, third_input) == 0x50);
static_assert(offsetof(TileLightStack, first_input) == 0x58);
static_assert(offsetof(TileLightStack, last_input_views) == 0xe0);
static_assert(offsetof(TileLightStack, last_write_views) == 0x120);
static_assert(offsetof(TileLightStack, input_views) == 0x140);
static_assert(offsetof(TileLightStack, write_views) == 0x180);
static_assert(offsetof(TileLightStack, constant_buffer) == 0x198);

/// stack around the pass that tests points against the shadows
struct PointShadowStack {
    u8 unused_000[0xf8];
    u64 constant_buffer;
    u8 unused_100[0x18];
    u64 write_view;
    u64 input_views[6];
};
static_assert(offsetof(PointShadowStack, constant_buffer) == 0xf8);
static_assert(offsetof(PointShadowStack, write_view) == 0x118);
static_assert(offsetof(PointShadowStack, input_views) == 0x120);

/// stack around the pass at half or full width
struct HalfSizeStack {
    u8 unused_000[0xbc];
    u32 mode; ///< 3: groups of twice the size
};
static_assert(offsetof(HalfSizeStack, mode) == 0xbc);

/// stack around the first particle pass
struct ParticleStartStack {
    u8 unused_000[0x3c8];
    u64 system;
};
static_assert(offsetof(ParticleStartStack, system) == 0x3c8);

/// stack around the lighting passes; each view has sixteen bytes
struct LightingPassStack {
    u8 unused_000[0xb8];
    u64 targets;
    u8 unused_0c0[0x160];
    u64 write_view;
    u8 unused_228[0x8];
    LightingInput inputs[16];
    u8 unused_330[0x40];
    u64 second_shader; ///< an index; the first dispatch leaves the address of the tile targets here
};
static_assert(offsetof(LightingPassStack, targets) == 0xb8);
static_assert(offsetof(LightingPassStack, write_view) == 0x220);
static_assert(offsetof(LightingPassStack, inputs) == 0x230);
static_assert(offsetof(LightingPassStack, second_shader) == 0x370);

/// "stack of the game's particle dispatch loop, as far as our replacement of the loop reads it"
struct ParticleLoopStack {
    u32 stacked_argument;
    u8 unused_004[0x364];
    u64 staged_a;
    u64 staged_constants;
    u8 unused_378[0x8];
    u64 staged_b;
    u8 unused_388[0x28];
    u64 entry_list;
    u8 unused_3b8[0x10];
    u64 render_device;
    u8 unused_3d0[0x450];
    u64 views[4];
    u64 shader_key_functions;
    u32 shader_key;
    u32 shader_key_end;
};
static_assert(offsetof(ParticleLoopStack, stacked_argument) == 0x0);
static_assert(offsetof(ParticleLoopStack, staged_a) == 0x368);
static_assert(offsetof(ParticleLoopStack, staged_constants) == 0x370);
static_assert(offsetof(ParticleLoopStack, staged_b) == 0x380);
static_assert(offsetof(ParticleLoopStack, entry_list) == 0x3b0);
static_assert(offsetof(ParticleLoopStack, render_device) == 0x3c8);
static_assert(offsetof(ParticleLoopStack, views) == 0x820);
static_assert(offsetof(ParticleLoopStack, shader_key_functions) == 0x840);
static_assert(offsetof(ParticleLoopStack, shader_key) == 0x848);
static_assert(offsetof(ParticleLoopStack, shader_key_end) == 0x84c);

/// The game's copy of a probe cube into the cube array keeps the address of the array's descriptor this far below its frame pointer.
inline constexpr u64 ProbeCopyArraySlot = 0x60;

/// The pass over the volume list keeps its three view slots this far below its frame pointer.
inline constexpr u64 VolumePassConstantsSlot = 0x60;
inline constexpr u64 VolumePassWriteSlot = 0x40;
inline constexpr u64 VolumePassInputSlot = 0x68;

/// the character controller's step, at its two shape casts
struct ControllerCastStack {
    u32 mode; ///< the cast's seventh argument
    u8 unused_004[0x4];
    u32 immediate; ///< the cast's eighth argument
    u8 unused_00c[0x1f0];
    u32 kept_register; ///< what the instruction under the second cast's hook stores
    u8 first_extra[0x10]; ///< the first cast's fourth argument
};
static_assert(offsetof(ControllerCastStack, immediate) == 0x8);
static_assert(offsetof(ControllerCastStack, kept_register) == 0x1fc);
static_assert(offsetof(ControllerCastStack, first_extra) == 0x200);

} // namespace Core::Binding
