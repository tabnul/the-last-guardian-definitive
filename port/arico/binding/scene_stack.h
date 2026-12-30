// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: scene stack. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// What the game's scene function keeps on its stack while it draws one view: our passes read and write the same places
struct SceneStack {
    u8 unused_000[0x4c];
    u32 features; ///< Scene::feature_flags as the passes read them
    u64 prepass_draws; ///< address of RenderView::prepass_draws; later a depth view handed on
    u64 motion_texture; ///< ViewEnvironment::textures[1]
    u64 caster_lists; ///< address of RenderDevice::caster_lists
    u64 output; ///< the ViewOutput
    u64 frame_constants; ///< address of RenderDevice::frame_constants
    u8 unused_078[0x4];
    u32 fixed_exposure; ///< not 0: the exposure is set by hand
    u64 sorted_batches; ///< address of RenderView::sorted_batches
    u64 environment; ///< the ViewEnvironment
    u8 unused_090[0x4];
    u32 forced_mode; ///< 4: nothing forced
    u8 unused_098[0x3];
    u8 has_late_draws; ///< not 0: there are late transparent draws
    u32 no_async_filter;
    u64 main_targets; ///< the TargetSet of the G-buffer
    u64 feature_bits;
    u8 unused_0b0[0x4];
    u32 debug_picture; ///< not 0: a debug picture is shown
    u64 light_targets; ///< the TargetSet of the lighting
    u64 settings; ///< the EnvironmentSettings
    u64 frame; ///< the FrameData
    u64 tile_targets; ///< the TileTargets
    u64 async_context;
    u8 unused_0e0[0x78];
    u64 projected_decals; ///< count
    u8 unused_160[0x4];
    u32 probe_count;
    u64 volume_decals; ///< count
    u8 unused_170[0x18];
    u64 light_count;
    u8 unused_190[0x90];
    u32 tiles_down;
    u8 unused_224[0xc];
    u32 tiles_across;
    u8 unused_234[0xc];
    u64 fog_write_view; ///< address of PostTargets::fog_tile_write_view
    u8 unused_248[0x8];
    u64 first_target_view; ///< address of GraphicsContext::target_views
    u8 unused_258[0x8];
    s32 samples;
    u8 unused_264[0xc];
    u64 pass_index; ///< small counter of the pass under way
    u8 unused_278[0x8];
    u64 pass_view; ///< depth view or counter of the pass under way
    u8 unused_288[0x8];
    u64 projector_count;
    u8 unused_298[0x8];
    u64 second_target_view; ///< address of the second entry of GraphicsContext::target_views
    u8 unused_2a8[0x8];
    u64 input_view_a; ///< input of the lighting pass: first texture of the output targets
    u8 unused_2b8[0x8];
    u64 light_buffer_view;
    u8 unused_2c8[0x8];
    u64 shared_input_view;
    u8 unused_2d8[0x8];
    u64 input_view_b; ///< input of the lighting pass: fourth G-buffer texture
    u8 unused_2e8[0x28];
    u64 scene_depth_view;
    u8 unused_318[0x8];
    u64 pass_value_a; ///< the pass under way keeps a pointer, a flag or a number here
    u8 unused_328[0x8];
    u64 pass_value_b; ///< the same
    u8 unused_338[0x8];
    u64 pass_value_c; ///< the same
    u8 unused_348[0x20];
    u64 pass_value_d; ///< the same
    u64 pass_value_e; ///< the same
    u8 unused_378[0x8];
    u64 pass_value_f; ///< the same
    u64 depth_view;
    u8 clear_value[0x10];
    u8 unused_3a0[0x10];
    u64 pass_value_g; ///< like pass_value_a
    u8 unused_3b8[0x8];
    u64 view; ///< the RenderView
    u64 render_device; ///< the RenderDevice
    u8 output_clear_value[0x10];
    u8 unused_3e0[0x100];
    u8 copy_offset[0x10];
    u8 light_clear_value[0x10];
    float pin_row_a[4]; ///< RenderView::pin_points, first four; the async filter keeps its label here
    u64 filter_label;
    u8 unused_518[0x8];
    u64 variant_callback; ///< key of a shader variant: the callback, its features and a count of 1
    u32 variant_features;
    u32 variant_count;
    u8 unused_530[0x10];
    u64 mapped_decals; ///< answer of the Map call
    u8 unused_548[0x8];
    u64 mapped_lights; ///< answer of the Map call
    u8 unused_558[0x8];
    float pin_row_d[4];
    float pin_row_c[4];
    u8 unused_580[0x200];
    u8 copy_matrix[0x40];
    u32 scratch_a[0x10]; ///< views, numbers or a description the pass under way hands on
    u8 unused_800[0x20];
    u32 scratch_b[8]; ///< the same
    u32 scratch_c[8]; ///< the same
    u32 scratch_d[0x18]; ///< the same
};
static_assert(offsetof(SceneStack, features) == 0x4c);
static_assert(offsetof(SceneStack, prepass_draws) == 0x50);
static_assert(offsetof(SceneStack, motion_texture) == 0x58);
static_assert(offsetof(SceneStack, caster_lists) == 0x60);
static_assert(offsetof(SceneStack, output) == 0x68);
static_assert(offsetof(SceneStack, frame_constants) == 0x70);
static_assert(offsetof(SceneStack, fixed_exposure) == 0x7c);
static_assert(offsetof(SceneStack, sorted_batches) == 0x80);
static_assert(offsetof(SceneStack, environment) == 0x88);
static_assert(offsetof(SceneStack, forced_mode) == 0x94);
static_assert(offsetof(SceneStack, has_late_draws) == 0x9b);
static_assert(offsetof(SceneStack, no_async_filter) == 0x9c);
static_assert(offsetof(SceneStack, main_targets) == 0xa0);
static_assert(offsetof(SceneStack, feature_bits) == 0xa8);
static_assert(offsetof(SceneStack, debug_picture) == 0xb4);
static_assert(offsetof(SceneStack, light_targets) == 0xb8);
static_assert(offsetof(SceneStack, settings) == 0xc0);
static_assert(offsetof(SceneStack, frame) == 0xc8);
static_assert(offsetof(SceneStack, tile_targets) == 0xd0);
static_assert(offsetof(SceneStack, async_context) == 0xd8);
static_assert(offsetof(SceneStack, projected_decals) == 0x158);
static_assert(offsetof(SceneStack, probe_count) == 0x164);
static_assert(offsetof(SceneStack, volume_decals) == 0x168);
static_assert(offsetof(SceneStack, light_count) == 0x188);
static_assert(offsetof(SceneStack, tiles_down) == 0x220);
static_assert(offsetof(SceneStack, tiles_across) == 0x230);
static_assert(offsetof(SceneStack, fog_write_view) == 0x240);
static_assert(offsetof(SceneStack, first_target_view) == 0x250);
static_assert(offsetof(SceneStack, samples) == 0x260);
static_assert(offsetof(SceneStack, pass_index) == 0x270);
static_assert(offsetof(SceneStack, pass_view) == 0x280);
static_assert(offsetof(SceneStack, projector_count) == 0x290);
static_assert(offsetof(SceneStack, second_target_view) == 0x2a0);
static_assert(offsetof(SceneStack, input_view_a) == 0x2b0);
static_assert(offsetof(SceneStack, light_buffer_view) == 0x2c0);
static_assert(offsetof(SceneStack, shared_input_view) == 0x2d0);
static_assert(offsetof(SceneStack, input_view_b) == 0x2e0);
static_assert(offsetof(SceneStack, scene_depth_view) == 0x310);
static_assert(offsetof(SceneStack, pass_value_a) == 0x320);
static_assert(offsetof(SceneStack, pass_value_b) == 0x330);
static_assert(offsetof(SceneStack, pass_value_c) == 0x340);
static_assert(offsetof(SceneStack, pass_value_d) == 0x368);
static_assert(offsetof(SceneStack, pass_value_e) == 0x370);
static_assert(offsetof(SceneStack, pass_value_f) == 0x380);
static_assert(offsetof(SceneStack, depth_view) == 0x388);
static_assert(offsetof(SceneStack, clear_value) == 0x390);
static_assert(offsetof(SceneStack, pass_value_g) == 0x3b0);
static_assert(offsetof(SceneStack, view) == 0x3c0);
static_assert(offsetof(SceneStack, render_device) == 0x3c8);
static_assert(offsetof(SceneStack, output_clear_value) == 0x3d0);
static_assert(offsetof(SceneStack, copy_offset) == 0x4e0);
static_assert(offsetof(SceneStack, light_clear_value) == 0x4f0);
static_assert(offsetof(SceneStack, pin_row_a) == 0x500);
static_assert(offsetof(SceneStack, filter_label) == 0x510);
static_assert(offsetof(SceneStack, variant_callback) == 0x520);
static_assert(offsetof(SceneStack, variant_features) == 0x528);
static_assert(offsetof(SceneStack, variant_count) == 0x52c);
static_assert(offsetof(SceneStack, mapped_decals) == 0x540);
static_assert(offsetof(SceneStack, mapped_lights) == 0x550);
static_assert(offsetof(SceneStack, pin_row_d) == 0x560);
static_assert(offsetof(SceneStack, pin_row_c) == 0x570);
static_assert(offsetof(SceneStack, copy_matrix) == 0x780);
static_assert(offsetof(SceneStack, scratch_a) == 0x7c0);
static_assert(offsetof(SceneStack, scratch_b) == 0x820);
static_assert(offsetof(SceneStack, scratch_c) == 0x840);
static_assert(offsetof(SceneStack, scratch_d) == 0x860);
static_assert(sizeof(SceneStack) == 0x8c0);

} // namespace Core::Binding
