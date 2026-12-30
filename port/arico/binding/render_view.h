// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: render view. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/cascade.h"
#include "arico/binding/game_array.h"
#include "arico/binding/light_volume.h"
#include "arico/binding/shader_vector.h"

namespace Core::Binding {

/// one view the scene is drawn from: the main one, a cascade or a shadow slot
struct RenderView {
    float view[0x10];
    float view_projection[0x10]; ///< with the half pixel shift of the temporal antialiasing
    float projection[0x10]; ///< with the same shift
    float jittered_view_projection[0x10];
    float previous_camera_matrix[0x10];
    float camera_position[4];
    float viewport_scale[0x10];
    float plain_view_projection[0x10]; ///< without the shift
    float plain_projection[0x10]; ///< without the shift
    float camera_matrix[0x10];
    float inverse_projection[0x10];
    u64 output; ///< the ViewOutput
    u64 camera; ///< address of a counted ViewCamera
    float forward[4];
    GameArray point_lights; ///< PointLightRecord
    GameArray lights; ///< LightVolume entries; the first is the light a shadow view belongs to
    /// LightVolume entries: shadow casting lights or decals; the second list has the lights with a second view for moving objects
    GameArray light_volumes[2];
    u32 ambient_on;
    u8 unused_314[0xc];
    float ambient_colour[4];
    SunRecord sun;
    float pin_points[0x10]; ///< four: position and value; the sky constants take them over
    GameArray instance_groups;
    GameArray items; ///< pointers to SceneItem
    u8 unused_3e0[0x18];
    GameArray occluder_triangles; ///< addresses of OccluderTriangles
    u64 sky_texture; ///< the GameTexture of the settings
    GameArray instanced_batches; ///< addresses of BatchHead
    GameArray custom_items; ///< pointers to CustomItem
    u64 environment; ///< the ViewEnvironment
    u64 previous_environment; ///< the ViewEnvironment of the last frame
    u64 extra_lighting; ///< the ExtraLighting, 0 = none
    u8 unused_460[0x18];
    GameArray draw_lists[0x11]; ///< addresses of BatchHead by category, see DrawList; the lists up to sorted_batches follow each other without a gap
    GameArray flagged_batches[3]; ///< addresses of the BatchHead of objects with draw flag 0x1000, 0x100000 and 0x20
    u8 unused_658[0x18];
    GameArray ui_batches; ///< pointers to UiBatch
    GameArray overlay_items; ///< pointers to OverlayItem
    GameArray deferred_decals; ///< addresses of DeferredDecal
    GameArray extra_vertex_batches; ///< addresses of the BatchHead with an extra vertex buffer
    GameArray near_batches; ///< addresses of BatchHead of material kind 4, closer than 200 units
    GameArray far_batches; ///< the same from 200 units on
    GameArray prepass_draws; ///< depth first
    GameArray late_draws;
    GameArray sort_keys[2]; ///< u32, one for each entry of sorted_batches
    GameArray sorted_batches[2]; ///< addresses of BatchHead, lowest material sort key first
    u32 light_name; ///< name of the first light of a shadow view
    u32 split_index; ///< place in the split_views of parent_view
    u64 parent_view; ///< address of a RenderView
    u64 extra_view; ///< address of a RenderView
    u64 cascade_views[5]; ///< addresses of RenderView, one a sun shadow cascade
    CascadeDescription cascades;
    u32 view_flags; ///< bit 3: left out, bit 8: shadow kept from before, bit 10: not a view with a shadow slot, bit 13: used by the last cascade
    u8 light_view_index[4]; ///< the shadow view of each shadowed light
    u8 shadowed_light_count;
    u8 cascade_count;
    u8 unused_a4a[0x2];
    s32 paused_index; ///< -1 = the scene runs
    u8 kept_shadow_slot;
    u8 unused_a51[0xf];
};
static_assert(offsetof(RenderView, view) == 0x0);
static_assert(offsetof(RenderView, view_projection) == 0x40);
static_assert(offsetof(RenderView, projection) == 0x80);
static_assert(offsetof(RenderView, jittered_view_projection) == 0xc0);
static_assert(offsetof(RenderView, previous_camera_matrix) == 0x100);
static_assert(offsetof(RenderView, camera_position) == 0x140);
static_assert(offsetof(RenderView, viewport_scale) == 0x150);
static_assert(offsetof(RenderView, plain_view_projection) == 0x190);
static_assert(offsetof(RenderView, plain_projection) == 0x1d0);
static_assert(offsetof(RenderView, camera_matrix) == 0x210);
static_assert(offsetof(RenderView, inverse_projection) == 0x250);
static_assert(offsetof(RenderView, output) == 0x290);
static_assert(offsetof(RenderView, camera) == 0x298);
static_assert(offsetof(RenderView, forward) == 0x2a0);
static_assert(offsetof(RenderView, point_lights) == 0x2b0);
static_assert(offsetof(RenderView, lights) == 0x2c8);
static_assert(offsetof(RenderView, light_volumes) == 0x2e0);
static_assert(offsetof(RenderView, ambient_on) == 0x310);
static_assert(offsetof(RenderView, ambient_colour) == 0x320);
static_assert(offsetof(RenderView, sun) == 0x330);
static_assert(offsetof(RenderView, pin_points) == 0x370);
static_assert(offsetof(RenderView, instance_groups) == 0x3b0);
static_assert(offsetof(RenderView, items) == 0x3c8);
static_assert(offsetof(RenderView, occluder_triangles) == 0x3f8);
static_assert(offsetof(RenderView, sky_texture) == 0x410);
static_assert(offsetof(RenderView, instanced_batches) == 0x418);
static_assert(offsetof(RenderView, custom_items) == 0x430);
static_assert(offsetof(RenderView, environment) == 0x448);
static_assert(offsetof(RenderView, previous_environment) == 0x450);
static_assert(offsetof(RenderView, extra_lighting) == 0x458);
static_assert(offsetof(RenderView, draw_lists) == 0x478);
static_assert(offsetof(RenderView, flagged_batches) == 0x610);
static_assert(offsetof(RenderView, ui_batches) == 0x670);
static_assert(offsetof(RenderView, overlay_items) == 0x688);
static_assert(offsetof(RenderView, deferred_decals) == 0x6a0);
static_assert(offsetof(RenderView, extra_vertex_batches) == 0x6b8);
static_assert(offsetof(RenderView, near_batches) == 0x6d0);
static_assert(offsetof(RenderView, far_batches) == 0x6e8);
static_assert(offsetof(RenderView, prepass_draws) == 0x700);
static_assert(offsetof(RenderView, late_draws) == 0x718);
static_assert(offsetof(RenderView, sort_keys) == 0x730);
static_assert(offsetof(RenderView, sorted_batches) == 0x760);
static_assert(offsetof(RenderView, light_name) == 0x790);
static_assert(offsetof(RenderView, split_index) == 0x794);
static_assert(offsetof(RenderView, parent_view) == 0x798);
static_assert(offsetof(RenderView, extra_view) == 0x7a0);
static_assert(offsetof(RenderView, cascade_views) == 0x7a8);
static_assert(offsetof(RenderView, cascades) == 0x7d0);
static_assert(offsetof(RenderView, view_flags) == 0xa40);
static_assert(offsetof(RenderView, light_view_index) == 0xa44);
static_assert(offsetof(RenderView, shadowed_light_count) == 0xa48);
static_assert(offsetof(RenderView, cascade_count) == 0xa49);
static_assert(offsetof(RenderView, paused_index) == 0xa4c);
static_assert(offsetof(RenderView, kept_shadow_slot) == 0xa50);
static_assert(sizeof(RenderView) == 0xa60);

/// Which entry of RenderView::draw_lists is which, as far as our code names them.
struct DrawList {
    static constexpr u32 main = 0;
    static constexpr u32 late_transparent = 4;
    static constexpr u32 object_id = 6;
    static constexpr u32 fur = 12;
    static constexpr u32 world_overlay = 14;
    static constexpr u32 other_world_overlay = 15;
    static constexpr u32 screen_overlay = 16;
};

/// an object that records its own draws
struct CustomItem {
    u8 unused_000[0x238];
    u8 stage_bits; ///< the steps of the frame it takes part in
};
static_assert(offsetof(CustomItem, stage_bits) == 0x238);

/// one drawing over the scene
struct OverlayItem {
    Float4 constants[2];
    u64 texture; ///< the GameTexture, referenced
    u64 other_texture; ///< referenced
    u64 mesh; ///< the MeshBuffer
    u32 shader_id; ///< 0 = the plain one
    u32 first_vertex;
    u32 triangle_count;
    u32 blend_kind;
};
static_assert(offsetof(OverlayItem, constants) == 0x0);
static_assert(offsetof(OverlayItem, texture) == 0x20);
static_assert(offsetof(OverlayItem, other_texture) == 0x28);
static_assert(offsetof(OverlayItem, mesh) == 0x30);
static_assert(offsetof(OverlayItem, shader_id) == 0x38);
static_assert(offsetof(OverlayItem, first_vertex) == 0x3c);
static_assert(offsetof(OverlayItem, triangle_count) == 0x40);
static_assert(offsetof(OverlayItem, blend_kind) == 0x44);

/// draws of the interface with one texture
struct UiBatch {
    u64 texture; ///< the GameTexture
    u32 first_vertex;
    u32 primitive_count;
    u64 mesh; ///< the MeshBuffer
    u8 unused_018[0x4];
    u8 primitive_kind; ///< 0 triangles, 1 strip, 2 lines, 3 points
};
static_assert(offsetof(UiBatch, texture) == 0x0);
static_assert(offsetof(UiBatch, first_vertex) == 0x8);
static_assert(offsetof(UiBatch, primitive_count) == 0xc);
static_assert(offsetof(UiBatch, mesh) == 0x10);
static_assert(offsetof(UiBatch, primitive_kind) == 0x1c);

/// where a view is shown
struct ViewOutput {
    u8 unused_000[0x40];
    u32 view_kind; ///< 0: the player's view, 2: a light's shadow
    s32 origin[2];
    u32 width;
    u32 height;
    u8 unused_054[0x404];
    u64 compute_targets; ///< the ComputeTargets, 0 = none
};
static_assert(offsetof(ViewOutput, view_kind) == 0x40);
static_assert(offsetof(ViewOutput, origin) == 0x44);
static_assert(offsetof(ViewOutput, width) == 0x4c);
static_assert(offsetof(ViewOutput, height) == 0x50);
static_assert(offsetof(ViewOutput, compute_targets) == 0x458);

/// copy of a camera's matrices and parameters, counted
struct ViewCamera {
    u64 functions; ///< address of its function table
    u32 references; ///< 0xdeadc0de once destroyed
    u8 unused_00c[0x4];
    float world_matrix[0x10];
    float view_projection[0x10];
    float inverse_view_projection[0x10];
    float projection[0x10];
    float world_to_view[0x10];
    float previous_world_matrix[0x10];
    float position[4];
    float extra_rows[0xc];
    float extra_row[4];
    float near_distance;
    float far_distance;
    u32 lens_words[2];
    u32 depth_words[2]; ///< handed to the light culling as they are
    float near_plane; ///< second copy of near_distance
    float far_plane; ///< second copy of far_distance
    float field_of_view;
    u8 unused_204[0xc];
};
static_assert(offsetof(ViewCamera, functions) == 0x0);
static_assert(offsetof(ViewCamera, references) == 0x8);
static_assert(offsetof(ViewCamera, world_matrix) == 0x10);
static_assert(offsetof(ViewCamera, view_projection) == 0x50);
static_assert(offsetof(ViewCamera, inverse_view_projection) == 0x90);
static_assert(offsetof(ViewCamera, projection) == 0xd0);
static_assert(offsetof(ViewCamera, world_to_view) == 0x110);
static_assert(offsetof(ViewCamera, previous_world_matrix) == 0x150);
static_assert(offsetof(ViewCamera, position) == 0x190);
static_assert(offsetof(ViewCamera, extra_rows) == 0x1a0);
static_assert(offsetof(ViewCamera, extra_row) == 0x1d0);
static_assert(offsetof(ViewCamera, near_distance) == 0x1e0);
static_assert(offsetof(ViewCamera, far_distance) == 0x1e4);
static_assert(offsetof(ViewCamera, lens_words) == 0x1e8);
static_assert(offsetof(ViewCamera, depth_words) == 0x1f0);
static_assert(offsetof(ViewCamera, near_plane) == 0x1f8);
static_assert(offsetof(ViewCamera, far_plane) == 0x1fc);
static_assert(offsetof(ViewCamera, field_of_view) == 0x200);
static_assert(sizeof(ViewCamera) == 0x210);

/// one decal drawn into the G-buffer
struct DeferredDecal {
    u32 object_id;
    u8 unused_004[0xc];
    Float4 rows[3];
    Matrix matrices[4];
};
static_assert(offsetof(DeferredDecal, object_id) == 0x0);
static_assert(offsetof(DeferredDecal, rows) == 0x10);
static_assert(offsetof(DeferredDecal, matrices) == 0x40);
static_assert(sizeof(DeferredDecal) == 0x140);

/// What a view draws into.
struct OutputState {
    u8 unused_000[0x40];
    s32 taken;
};
static_assert(offsetof(OutputState, taken) == 0x40);
static_assert(sizeof(OutputState) == 0x44);

} // namespace Core::Binding
