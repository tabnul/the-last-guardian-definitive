// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: render device. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/mesh_tests.h"
#include "arico/binding/scene_constants.h"
#include "arico/binding/shader_tables.h"
#include "arico/binding/shader_vector.h"

namespace Core::Binding {

/// the buffers of the frame's ray tests on the async queue
struct RayTests {
    MeshTestConstants constants;
    u64 constant_buffer;
    u8 unused_068[0x8];
    u64 input_buffer; ///< mapped, takes the TestRay entries
    u64 hit_buffer;
    u64 hit_readback; ///< the copy of hit_buffer the CPU reads
    u64 hit_count_readback;
    u64 input_view;
    u64 hit_view; ///< a GpuOutputView with the count of hits
    u32 dispatched; ///< not 0: the running frame has ray tests
    u8 unused_0a4[0x4];
};
static_assert(offsetof(RayTests, constants) == 0x0);
static_assert(offsetof(RayTests, constant_buffer) == 0x60);
static_assert(offsetof(RayTests, input_buffer) == 0x70);
static_assert(offsetof(RayTests, hit_buffer) == 0x78);
static_assert(offsetof(RayTests, hit_readback) == 0x80);
static_assert(offsetof(RayTests, hit_count_readback) == 0x88);
static_assert(offsetof(RayTests, input_view) == 0x90);
static_assert(offsetof(RayTests, hit_view) == 0x98);
static_assert(offsetof(RayTests, dispatched) == 0xa0);
static_assert(sizeof(RayTests) == 0xa8);

/// boxes against meshes, tested by a compute shader
struct BoxTests {
    MeshTestConstants constants;
    u64 constant_buffer;
    u8 unused_068[0x8];
    u64 input_buffer;
    u64 hit_buffer;
    u64 hit_readback;
    u64 hit_count_readback;
    u64 input_view;
    u64 hit_view;
};
static_assert(offsetof(BoxTests, constants) == 0x0);
static_assert(offsetof(BoxTests, constant_buffer) == 0x60);
static_assert(offsetof(BoxTests, input_buffer) == 0x70);
static_assert(offsetof(BoxTests, hit_buffer) == 0x78);
static_assert(offsetof(BoxTests, hit_readback) == 0x80);
static_assert(offsetof(BoxTests, hit_count_readback) == 0x88);
static_assert(offsetof(BoxTests, input_view) == 0x90);
static_assert(offsetof(BoxTests, hit_view) == 0x98);
static_assert(sizeof(BoxTests) == 0xa0);

/// one counted result buffer of the item tests
struct TestOutput {
    u64 buffer;
    u64 readback; ///< the copy of buffer the CPU reads
    u64 count_readback;
    u64 view; ///< a GpuOutputView
};
static_assert(offsetof(TestOutput, buffer) == 0x0);
static_assert(offsetof(TestOutput, readback) == 0x8);
static_assert(offsetof(TestOutput, count_readback) == 0x10);
static_assert(offsetof(TestOutput, view) == 0x18);
static_assert(sizeof(TestOutput) == 0x20);

/// items against meshes, tested in two passes
struct ItemTests {
    MeshTestConstants constants;
    u64 constant_buffer;
    u8 unused_068[0x8];
    u64 input_buffer;
    u64 first_pass_buffer;
    u64 first_pass_readback;
    u64 input_view;
    u64 first_pass_view; ///< a GpuOutputView
    u64 later_pass_input_view; ///< read by the second and third pass
    TestOutput outputs[3]; ///< the nearest hits, the box hits, the list of moved items
};
static_assert(offsetof(ItemTests, constants) == 0x0);
static_assert(offsetof(ItemTests, constant_buffer) == 0x60);
static_assert(offsetof(ItemTests, input_buffer) == 0x70);
static_assert(offsetof(ItemTests, first_pass_buffer) == 0x78);
static_assert(offsetof(ItemTests, first_pass_readback) == 0x80);
static_assert(offsetof(ItemTests, input_view) == 0x88);
static_assert(offsetof(ItemTests, first_pass_view) == 0x90);
static_assert(offsetof(ItemTests, later_pass_input_view) == 0x98);
static_assert(offsetof(ItemTests, outputs) == 0xa0);
static_assert(sizeof(ItemTests) == 0x100);

/// a compute dispatch asked for outside the frame's own passes
struct DirectDispatch {
    u64 first_value; ///< the three values the game's own dispatch function is called with
    u64 second_value;
    u32 third_value;
    u8 unused_014[0x4];
};
static_assert(offsetof(DirectDispatch, first_value) == 0x0);
static_assert(offsetof(DirectDispatch, second_value) == 0x8);
static_assert(offsetof(DirectDispatch, third_value) == 0x10);
static_assert(sizeof(DirectDispatch) == 0x18);

/// a light with a shadow picture, by the place of its view
struct ShadowedLight {
    u64 light_view; ///< the RenderView of its shadow pass
    u32 atlas_slot; ///< 0xffffffff = none
    u32 first_vertex; ///< where its volume starts in light_volume_vertices
};
static_assert(offsetof(ShadowedLight, light_view) == 0x0);
static_assert(offsetof(ShadowedLight, atlas_slot) == 0x8);
static_assert(offsetof(ShadowedLight, first_vertex) == 0xc);
static_assert(sizeof(ShadowedLight) == 0x10);

/// one shadow-caster list, filled from the view
struct ShadowCasters {
    u8 unused_000[0x8];
    u64 view;
    u8 unused_010[0x18];
};
static_assert(offsetof(ShadowCasters, view) == 0x8);
static_assert(sizeof(ShadowCasters) == 0x28);

/// one of the two reduced copies of the scene
struct SmallTarget {
    u32 width;
    u32 height;
    u8 unused_008[0x8];
    u64 target_view;
    u8 unused_018[0x8];
    u64 shader_view;
    u64 depth_write_view; ///< bound while the depth is being reduced
    u64 depth_view; ///< bound while drawing
    u64 depth_shader_view;
    u32 shadow_map_size; ///< only known in the second entry
    u8 unused_044[0x4];
};
static_assert(offsetof(SmallTarget, width) == 0x0);
static_assert(offsetof(SmallTarget, height) == 0x4);
static_assert(offsetof(SmallTarget, target_view) == 0x10);
static_assert(offsetof(SmallTarget, shader_view) == 0x20);
static_assert(offsetof(SmallTarget, depth_write_view) == 0x28);
static_assert(offsetof(SmallTarget, depth_view) == 0x30);
static_assert(offsetof(SmallTarget, depth_shader_view) == 0x38);
static_assert(offsetof(SmallTarget, shadow_map_size) == 0x40);
static_assert(sizeof(SmallTarget) == 0x48);

/// One back buffer of the swap chain.
struct SwapImage {
    u64 texture;
    u64 view;
    u64 shader_view;
    u8 unused_018[0x30];
};
static_assert(offsetof(SwapImage, texture) == 0x0);
static_assert(offsetof(SwapImage, view) == 0x8);
static_assert(offsetof(SwapImage, shader_view) == 0x10);
static_assert(sizeof(SwapImage) == 0x48);

/// the contexts and images the frames take turns with
struct SwapChain {
    u8 unused_000[0x38];
    u32 context_index; ///< the entry of contexts and async_contexts of this frame
    u8 unused_03c[0x4];
    u64 contexts[7]; ///< addresses of GraphicsContext; how many there are is not sure
    u64 async_contexts[3]; ///< of the async compute queue
    SwapImage images[3]; ///< how many there are is not sure
    u8 unused_168[0x3b8];
    u32 video_handle; ///< of the video output
    u8 unused_524[0xc];
    u32 image_index; ///< the entry of images this frame draws to
};
static_assert(offsetof(SwapChain, context_index) == 0x38);
static_assert(offsetof(SwapChain, contexts) == 0x40);
static_assert(offsetof(SwapChain, async_contexts) == 0x78);
static_assert(offsetof(SwapChain, images) == 0x90);
static_assert(offsetof(SwapChain, video_handle) == 0x520);
static_assert(offsetof(SwapChain, image_index) == 0x530);

/// the display settings block of the render device
struct DeviceSettings {
    u8 unused_000[0x20];
    u32 pending_changes; ///< not 0: a change that makes the game rebuild its samplers
    u8 unused_024[0x20];
    u32 shadow_map_size;
};
static_assert(offsetof(DeviceSettings, pending_changes) == 0x20);
static_assert(offsetof(DeviceSettings, shadow_map_size) == 0x44);

/// The render targets of one post-processing slot.
struct PostTargetSlot {
    u8 unused_000[0x60];
};
static_assert(sizeof(PostTargetSlot) == 0x60);

/// An entry of RenderDevice.release_list is the address of a counted object or one of these ids.
constexpr u64 FirstPostTargetsId = 0x110; ///< the targets of post_targets[0]
constexpr u64 LastPostTargetsId = 0x114; ///< of the last slot
constexpr u64 HighestReleaseId = 0x200; ///< above it: an address

/// the game's render device (the global at RenderDevice)
struct RenderDevice {
    u8 unused_000[0xc];
    u32 frame_flags; ///< flags of the running frame
    s32 draw_count; ///< draws of this frame
    s32 triangle_count; ///< triangles of this frame
    u32 frame_probe_count;
    u32 frame_light_count;
    u32 frame_masked_light_count;
    u32 frame_item_count;
    u8 reset_wanted; ///< cleared at every frame start
    u8 unused_029[0xff];
    u32 debug_view; ///< not 0: a debug picture instead of the normal one
    u8 debug_switches; ///< bit 5: a debug picture of the probes
    u8 unused_12d[0x3];
    u64 settings; ///< the DeviceSettings
    u8 unused_138[0x8];
    GameArray release_list; ///< objects (or small ids of post target slots) to let go at the next frame start
    u8 command_queue[0x20];
    u32 queued_commands; ///< entries waiting in command_queue
    u8 unused_17c[0x12c];
    GameArray direct_dispatches; ///< DirectDispatch entries, run at the frame start
    u64 frame_label; ///< address of the GPU label of the running frame, 0 = none yet
    u64 graphics_device; ///< the GraphicsDevice
    u64 swap_chain; ///< the SwapChain
    u64 context; ///< the GraphicsContext of the running frame
    u64 lit_export_view;
    u64 lighting_view;
    u64 back_buffer_texture;
    u64 back_buffer_view;
    u64 other_back_buffer_view; ///< shader view of the image two on in the swap chain
    u8 unused_308[0xa0];
    u64 scene_depth; ///< the DepthTarget the scene is drawn with
    u64 depth_copy; ///< the DepthTarget that gets a copy of scene_depth for the shaders
    u8 unused_3b8[0x8];
    u32 frame_counter;
    u8 unused_3c4[0x4];
    u32 scene_in_back_buffer; ///< not 0: the back buffer has the scene already
    u8 unused_3cc[0x1c];
    u8 shader_variants[0x10]; ///< shaders found by a key, made when first needed
    ShaderSlot vertex_shaders[0x4f];
    ShaderSlot pixel_shaders[0x72];
    ShaderSlot compute_shaders[0x8a]; ///< how many there are is not known; the next known field starts at 0x18a8 or later
    u8 unused_18a8[0x8];
    ShaderVariantList post_shader_variants[4]; ///< one per post-processing mode
    GameArray cached_compute_shaders; ///< pointers to ShaderEntry
    u32 default_compute_shader; ///< the entry of compute_shaders used when a listed one is not ready
    u8 unused_19ac[0x2b4];
    GameArray stored_shader_variants;
    u8 unused_1c78[0x68];
    u8 skinning_state[1]; ///< more follows; how much is not known here
    u8 unused_1ce1[0x38f];
    u8 instance_buffer_state[1]; ///< what the instance buffer compute works on; more follows, how much is not known here
    u8 unused_2071[0x5ff];
    RayTests ray_tests;
    u8 unused_2718[0x8];
    BoxTests box_tests;
    ItemTests item_tests;
    u8 unused_28c0[0x20];
    Float4 overlay_constants[2]; ///< the first two rows of the OverlayItem being drawn
    u64 overlay_constant_buffer;
    u8 unused_2908[0x8];
    u8 frame_constants[0x2b0]; ///< the view and the jitter of the pass that runs
    u64 frame_constant_buffer;
    u8 unused_2bc8[0x138];
    u64 object_constant_buffer; ///< bound to vertex shader slot 1
    u8 unused_2d08[0x8];
    float colour_constant[4];
    u8 unused_2d20[0x90];
    u64 colour_constant_buffer;
    u8 unused_2db8[0x8];
    float light_mask_matrix[0x10];
    float light_mask_filter_size;
    float light_mask_inverse_filter_size;
    u32 light_mask_words[2]; ///< copied from the ShadowHolder
    u64 light_mask_buffer;
    u8 unused_2e18[0x8];
    CascadeConstants cascade_constants;
    u64 cascade_constant_buffer;
    u8 unused_3178[0x8];
    SceneConstants scene_constants;
    u64 scene_constant_buffer;
    u8 unused_3248[0x28];
    float bloom_values[4]; ///< copied into the bloom constants
    u8 unused_3280[0x230];
    u64 sky_constant_buffer;
    u8 unused_34b8[0x8];
    Matrix screen_to_clip;
    u64 screen_constant_buffer; ///< gets screen_to_clip; the sprite pass uses it too
    u8 unused_3508[0x8];
    DecalConstants decal_constants;
    u64 decal_constant_buffer;
    u8 unused_3648[0x8];
    float light_volume_projector[0x10]; ///< the matrix of the light's projector picture
    Float4 light_volume_vectors[5];
    float light_volume_shadow_weights[4];
    u32 light_volume_shadowed;
    u32 light_volume_zero; ///< always written as 0
    u32 light_volume_shadow_slot;
    u32 light_volume_zero_after_slot; ///< always written as 0
    Float4 light_volume_rows[3]; ///< the first Light::shader_rows
    u32 light_volume_words[3]; ///< Light::shader_words
    u32 light_volume_zero_after_words; ///< always written as 0
    Float4 light_volume_fifth_row; ///< the fifth of Light::shader_rows
    Float4 light_volume_fourth_row; ///< the fourth of Light::shader_rows
    u8 light_volume_object_output[0x20]; ///< filled in by the light object
    u64 light_volume_buffer;
    u8 unused_3788[0x88];
    AtmosphereConstants atmosphere_constants;
    u64 atmosphere_constant_buffer;
    u8 unused_38d8[0x8];
    s32 indirect_draws_wanted[2]; ///< for view type 0, and for the others
    u8 unused_38e8[0x8];
    float fur_layer_matrix[0x10];
    float fur_layer_row[4];
    u32 fur_layer_words[2];
    u64 fur_layer_zero;
    float fur_layer_position[4];
    float fur_wave_start;
    float fur_wave_inverse_length;
    u32 fur_shape_word;
    float fur_layer_strength;
    u32 fur_layer_index[4];
    u64 fur_layer_buffer;
    u8 unused_3988[0x8];
    u32 volume_colour_words[4]; ///< the constants of the particle and fur volumes start here, up to volume_constant_buffer
    u32 volume_noise_pair[2];
    float volume_noise_value; ///< the noise holder's number, 0 without a holder
    u32 volume_density_word;
    u32 volume_noise_words[3]; ///< of the EnvironmentSettings
    u32 volume_step_word;
    float volume_colour[4];
    float volume_slice_count;
    float volume_texture_width;
    float volume_texture_height;
    u32 volume_zero;
    u32 volume_fade_words[3];
    float volume_part_start_number;
    Float4 volume_camera_rows[3];
    float volume_near_plane;
    float volume_far_plane;
    float volume_inverse_near;
    float volume_depth_scale; ///< (near - far) / (far * near)
    float fur_half_target_size[2];
    float fur_inverse_target_size[2];
    u32 particle_step_number;
    float particle_alive_count; ///< of the group that runs
    float particle_radius_squared;
    u32 particle_seed;
    float particle_values[4];
    u32 particle_words[2];
    u64 particle_zero;
    u32 particle_scroll_words[2];
    u32 particle_other_scroll_words[2];
    float particle_scaled_values[2];
    u32 particle_end_words[2];
    float particle_matrix[0x10];
    u32 particle_light_words[4];
    u32 particle_second_light_words[4];
    float particle_second_matrix[0x10];
    u32 volume_count; ///< the number of particles, or the first fur part
    u32 particle_live_count;
    u32 particle_group_word;
    u32 particle_zero_at_end;
    float volume_view_matrix[0x10]; ///< camera_matrix of the RenderView
    u64 volume_constant_buffer;
    u8 unused_3b88[0x8];
    u64 fur_blend_state;
    u64 other_fur_blend_state;
    u64 fog_sampler; ///< also the second sampler of the edge smoothing
    u8 unused_3ba8[0x8];
    u64 bloom_sampler; ///< also the first sampler of the edge smoothing
    u8 unused_3bb8[0x38];
    u64 rasterizer_states[4];
    u64 depth_stencil_states[0xf];
    u8 unused_3c88[0x20];
    u64 blend_states[0x18];
    u64 vertex_layouts[9];
    u8 unused_3db0[0x48];
    u64 three_readbacks[3]; ///< what "map read three buffers" hands out, in the order 0, 2, 1
    PostTargetSlot post_targets[5];
    u32 decal_vertex_count; ///< vertices written to decal_vertex_buffer in this frame
    u8 unused_3ff4[0x4];
    u64 light_volume_vertices; ///< address of the VolumeVertices: one for each shadowed light first, then the decals
    u8 unused_4000[0x18];
    u64 quad_vertex_buffer;
    u64 sky_box_vertices;
    u64 sky_box_indices;
    u64 sky_dome_vertices;
    u64 sky_dome_indices;
    u64 cloud_resource; ///< the picture the cloud target is filled from
    u64 cloud_dome; ///< the MeshBuffer, used while there is no cloud_resource
    u64 cloud_target; ///< the RenderTexture
    u64 light_source_buffer; ///< LightSourceRecord entries
    u64 shared_input_view; ///< read by the lighting, the ambient occlusion and the fog
    u32 spare_target_width;
    u32 spare_target_height;
    u64 spare_target_texture;
    u64 scene_copy_target; ///< the target view of the scene copy
    u64 scene_copy_view; ///< the same texture for shaders
    u8 unused_4088[0x8];
    SmallTarget small_targets[2]; ///< the second one shows the shadow map in the fog passes
    u64 projector_textures[4]; ///< referenced
    u32 projector_count; ///< taken in this frame
    u8 unused_4144[0x24];
    u64 shadow_slot_views[4]; ///< GraphicsView, the depth view of each slot for a light's shadow
    u64 shadow_views[4];
    u8 unused_41a8[0x8];
    u64 cascade_shadow_view; ///< shader view
    u64 cascade_depth_views[4]; ///< GraphicsView, one a cascade
    u8 unused_41d8[0x18];
    ShadowedLight shadowed_lights[0x20];
    u32 shadowed_light_ids[4]; ///< which entries of shadowed_lights this frame uses
    u32 shadowed_light_count;
    u32 shadow_slot_mask; ///< the slots whose light asks for it (LightVolume::flags, bit 10)
    u32 volume_first_vertex[2]; ///< the first vertex of each list of light volumes (or decals)
    u32 masked_light_count;
    u32 decal_light_count;
    u64 light_buffer;
    u64 masked_light_buffer; ///< the lights with a texture that have a shadow slot or a projector
    u64 probe_buffer;
    u64 item_buffers[2];
    u64 decal_light_buffer;
    u64 light_buffer_view; ///< shader view
    u64 masked_light_buffer_view;
    u64 other_light_buffer_view;
    u64 item_buffer_views[2];
    u64 decal_light_buffer_view;
    u8 unused_4478[0x118];
    float quad_constants[8]; ///< of a quad drawn in debug pictures and around a shrunk shadow picture
    u32 debug_quad_first_zero;
    float debug_quad_level;
    u32 debug_quad_zeros[2];
    float debug_quad_matrix[0x10];
    float debug_quad_rect[4];
    u64 quad_constant_buffer;
    u8 unused_4618[0x41a8];
    u64 forward_view; ///< bound for the forward pass
    u8 unused_87c8[0x18];
    ShadowCasters caster_lists[2];
    u64 pair_readback; ///< each of the pair_sources is copied here and read
    u64 pair_sources[2];
    u64 dispatch_inputs[2]; ///< the views the 512K dispatch reads
    u8 unused_8858[0x20];
    u32 dispatch_width; ///< size of the picture the 512K dispatch works on
    u32 dispatch_height;
    u64 object_id_buffers[3];
    u64 volume_views[3]; ///< bound for the volume pass
    u8 unused_88b0[0x68];
    u32 velocity_index; ///< the entry of velocity_targets and exposure_textures of this frame; the frame turns it over
    u8 unused_891c[0x4];
    u64 velocity_targets[2]; ///< the RenderTextures; the exposure pass reads them as well
    u64 checkerboard_targets[2]; ///< the same, two samples a pixel; only made (not 0) for checkerboard rendering
    u64 double_width_targets[4]; ///< the same, twice as wide; only made for checkerboard rendering
    u8 unused_8960[0x8000];
    GameArray free_queries; ///< PendingQuery records to use again
    u32 query_frame; ///< the entry of pending_queries and delayed_releases of this frame
    u8 unused_1097c[0x4];
    GameArray pending_queries[3]; ///< pointers to PendingQuery
    GameArray delayed_releases[3]; ///< counted objects let go two frames later
    u8 unused_10a10[0x8041];
    u8 hdr_output; ///< wanted
    u8 hdr_active; ///< what the targets were made for
    u8 rebuild_wanted; ///< the targets are made again
};
static_assert(offsetof(RenderDevice, frame_flags) == 0xc);
static_assert(offsetof(RenderDevice, draw_count) == 0x10);
static_assert(offsetof(RenderDevice, triangle_count) == 0x14);
static_assert(offsetof(RenderDevice, frame_probe_count) == 0x18);
static_assert(offsetof(RenderDevice, frame_light_count) == 0x1c);
static_assert(offsetof(RenderDevice, frame_masked_light_count) == 0x20);
static_assert(offsetof(RenderDevice, frame_item_count) == 0x24);
static_assert(offsetof(RenderDevice, reset_wanted) == 0x28);
static_assert(offsetof(RenderDevice, debug_view) == 0x128);
static_assert(offsetof(RenderDevice, debug_switches) == 0x12c);
static_assert(offsetof(RenderDevice, settings) == 0x130);
static_assert(offsetof(RenderDevice, release_list) == 0x140);
static_assert(offsetof(RenderDevice, command_queue) == 0x158);
static_assert(offsetof(RenderDevice, queued_commands) == 0x178);
static_assert(offsetof(RenderDevice, direct_dispatches) == 0x2a8);
static_assert(offsetof(RenderDevice, frame_label) == 0x2c0);
static_assert(offsetof(RenderDevice, graphics_device) == 0x2c8);
static_assert(offsetof(RenderDevice, swap_chain) == 0x2d0);
static_assert(offsetof(RenderDevice, context) == 0x2d8);
static_assert(offsetof(RenderDevice, lit_export_view) == 0x2e0);
static_assert(offsetof(RenderDevice, lighting_view) == 0x2e8);
static_assert(offsetof(RenderDevice, back_buffer_texture) == 0x2f0);
static_assert(offsetof(RenderDevice, back_buffer_view) == 0x2f8);
static_assert(offsetof(RenderDevice, other_back_buffer_view) == 0x300);
static_assert(offsetof(RenderDevice, scene_depth) == 0x3a8);
static_assert(offsetof(RenderDevice, depth_copy) == 0x3b0);
static_assert(offsetof(RenderDevice, frame_counter) == 0x3c0);
static_assert(offsetof(RenderDevice, scene_in_back_buffer) == 0x3c8);
static_assert(offsetof(RenderDevice, shader_variants) == 0x3e8);
static_assert(offsetof(RenderDevice, vertex_shaders) == 0x3f8);
static_assert(offsetof(RenderDevice, pixel_shaders) == 0x8e8);
static_assert(offsetof(RenderDevice, compute_shaders) == 0x1008);
static_assert(offsetof(RenderDevice, post_shader_variants) == 0x18b0);
static_assert(offsetof(RenderDevice, cached_compute_shaders) == 0x1990);
static_assert(offsetof(RenderDevice, default_compute_shader) == 0x19a8);
static_assert(offsetof(RenderDevice, stored_shader_variants) == 0x1c60);
static_assert(offsetof(RenderDevice, skinning_state) == 0x1ce0);
static_assert(offsetof(RenderDevice, instance_buffer_state) == 0x2070);
static_assert(offsetof(RenderDevice, ray_tests) == 0x2670);
static_assert(offsetof(RenderDevice, box_tests) == 0x2720);
static_assert(offsetof(RenderDevice, item_tests) == 0x27c0);
static_assert(offsetof(RenderDevice, overlay_constants) == 0x28e0);
static_assert(offsetof(RenderDevice, overlay_constant_buffer) == 0x2900);
static_assert(offsetof(RenderDevice, frame_constants) == 0x2910);
static_assert(offsetof(RenderDevice, frame_constant_buffer) == 0x2bc0);
static_assert(offsetof(RenderDevice, object_constant_buffer) == 0x2d00);
static_assert(offsetof(RenderDevice, colour_constant) == 0x2d10);
static_assert(offsetof(RenderDevice, colour_constant_buffer) == 0x2db0);
static_assert(offsetof(RenderDevice, light_mask_matrix) == 0x2dc0);
static_assert(offsetof(RenderDevice, light_mask_filter_size) == 0x2e00);
static_assert(offsetof(RenderDevice, light_mask_inverse_filter_size) == 0x2e04);
static_assert(offsetof(RenderDevice, light_mask_words) == 0x2e08);
static_assert(offsetof(RenderDevice, light_mask_buffer) == 0x2e10);
static_assert(offsetof(RenderDevice, cascade_constants) == 0x2e20);
static_assert(offsetof(RenderDevice, cascade_constant_buffer) == 0x3170);
static_assert(offsetof(RenderDevice, scene_constants) == 0x3180);
static_assert(offsetof(RenderDevice, scene_constant_buffer) == 0x3240);
static_assert(offsetof(RenderDevice, bloom_values) == 0x3270);
static_assert(offsetof(RenderDevice, sky_constant_buffer) == 0x34b0);
static_assert(offsetof(RenderDevice, screen_to_clip) == 0x34c0);
static_assert(offsetof(RenderDevice, screen_constant_buffer) == 0x3500);
static_assert(offsetof(RenderDevice, decal_constants) == 0x3510);
static_assert(offsetof(RenderDevice, decal_constant_buffer) == 0x3640);
static_assert(offsetof(RenderDevice, light_volume_projector) == 0x3650);
static_assert(offsetof(RenderDevice, light_volume_vectors) == 0x3690);
static_assert(offsetof(RenderDevice, light_volume_shadow_weights) == 0x36e0);
static_assert(offsetof(RenderDevice, light_volume_shadowed) == 0x36f0);
static_assert(offsetof(RenderDevice, light_volume_zero) == 0x36f4);
static_assert(offsetof(RenderDevice, light_volume_shadow_slot) == 0x36f8);
static_assert(offsetof(RenderDevice, light_volume_zero_after_slot) == 0x36fc);
static_assert(offsetof(RenderDevice, light_volume_rows) == 0x3700);
static_assert(offsetof(RenderDevice, light_volume_words) == 0x3730);
static_assert(offsetof(RenderDevice, light_volume_zero_after_words) == 0x373c);
static_assert(offsetof(RenderDevice, light_volume_fifth_row) == 0x3740);
static_assert(offsetof(RenderDevice, light_volume_fourth_row) == 0x3750);
static_assert(offsetof(RenderDevice, light_volume_object_output) == 0x3760);
static_assert(offsetof(RenderDevice, light_volume_buffer) == 0x3780);
static_assert(offsetof(RenderDevice, atmosphere_constants) == 0x3810);
static_assert(offsetof(RenderDevice, atmosphere_constant_buffer) == 0x38d0);
static_assert(offsetof(RenderDevice, indirect_draws_wanted) == 0x38e0);
static_assert(offsetof(RenderDevice, fur_layer_matrix) == 0x38f0);
static_assert(offsetof(RenderDevice, fur_layer_row) == 0x3930);
static_assert(offsetof(RenderDevice, fur_layer_words) == 0x3940);
static_assert(offsetof(RenderDevice, fur_layer_zero) == 0x3948);
static_assert(offsetof(RenderDevice, fur_layer_position) == 0x3950);
static_assert(offsetof(RenderDevice, fur_wave_start) == 0x3960);
static_assert(offsetof(RenderDevice, fur_wave_inverse_length) == 0x3964);
static_assert(offsetof(RenderDevice, fur_shape_word) == 0x3968);
static_assert(offsetof(RenderDevice, fur_layer_strength) == 0x396c);
static_assert(offsetof(RenderDevice, fur_layer_index) == 0x3970);
static_assert(offsetof(RenderDevice, fur_layer_buffer) == 0x3980);
static_assert(offsetof(RenderDevice, volume_colour_words) == 0x3990);
static_assert(offsetof(RenderDevice, volume_noise_pair) == 0x39a0);
static_assert(offsetof(RenderDevice, volume_noise_value) == 0x39a8);
static_assert(offsetof(RenderDevice, volume_density_word) == 0x39ac);
static_assert(offsetof(RenderDevice, volume_noise_words) == 0x39b0);
static_assert(offsetof(RenderDevice, volume_step_word) == 0x39bc);
static_assert(offsetof(RenderDevice, volume_colour) == 0x39c0);
static_assert(offsetof(RenderDevice, volume_slice_count) == 0x39d0);
static_assert(offsetof(RenderDevice, volume_texture_width) == 0x39d4);
static_assert(offsetof(RenderDevice, volume_texture_height) == 0x39d8);
static_assert(offsetof(RenderDevice, volume_zero) == 0x39dc);
static_assert(offsetof(RenderDevice, volume_fade_words) == 0x39e0);
static_assert(offsetof(RenderDevice, volume_part_start_number) == 0x39ec);
static_assert(offsetof(RenderDevice, volume_camera_rows) == 0x39f0);
static_assert(offsetof(RenderDevice, volume_near_plane) == 0x3a20);
static_assert(offsetof(RenderDevice, volume_far_plane) == 0x3a24);
static_assert(offsetof(RenderDevice, volume_inverse_near) == 0x3a28);
static_assert(offsetof(RenderDevice, volume_depth_scale) == 0x3a2c);
static_assert(offsetof(RenderDevice, fur_half_target_size) == 0x3a30);
static_assert(offsetof(RenderDevice, fur_inverse_target_size) == 0x3a38);
static_assert(offsetof(RenderDevice, particle_step_number) == 0x3a40);
static_assert(offsetof(RenderDevice, particle_alive_count) == 0x3a44);
static_assert(offsetof(RenderDevice, particle_radius_squared) == 0x3a48);
static_assert(offsetof(RenderDevice, particle_seed) == 0x3a4c);
static_assert(offsetof(RenderDevice, particle_values) == 0x3a50);
static_assert(offsetof(RenderDevice, particle_words) == 0x3a60);
static_assert(offsetof(RenderDevice, particle_zero) == 0x3a68);
static_assert(offsetof(RenderDevice, particle_scroll_words) == 0x3a70);
static_assert(offsetof(RenderDevice, particle_other_scroll_words) == 0x3a78);
static_assert(offsetof(RenderDevice, particle_scaled_values) == 0x3a80);
static_assert(offsetof(RenderDevice, particle_end_words) == 0x3a88);
static_assert(offsetof(RenderDevice, particle_matrix) == 0x3a90);
static_assert(offsetof(RenderDevice, particle_light_words) == 0x3ad0);
static_assert(offsetof(RenderDevice, particle_second_light_words) == 0x3ae0);
static_assert(offsetof(RenderDevice, particle_second_matrix) == 0x3af0);
static_assert(offsetof(RenderDevice, volume_count) == 0x3b30);
static_assert(offsetof(RenderDevice, particle_live_count) == 0x3b34);
static_assert(offsetof(RenderDevice, particle_group_word) == 0x3b38);
static_assert(offsetof(RenderDevice, particle_zero_at_end) == 0x3b3c);
static_assert(offsetof(RenderDevice, volume_view_matrix) == 0x3b40);
static_assert(offsetof(RenderDevice, volume_constant_buffer) == 0x3b80);
static_assert(offsetof(RenderDevice, fur_blend_state) == 0x3b90);
static_assert(offsetof(RenderDevice, other_fur_blend_state) == 0x3b98);
static_assert(offsetof(RenderDevice, fog_sampler) == 0x3ba0);
static_assert(offsetof(RenderDevice, bloom_sampler) == 0x3bb0);
static_assert(offsetof(RenderDevice, rasterizer_states) == 0x3bf0);
static_assert(offsetof(RenderDevice, depth_stencil_states) == 0x3c10);
static_assert(offsetof(RenderDevice, blend_states) == 0x3ca8);
static_assert(offsetof(RenderDevice, vertex_layouts) == 0x3d68);
static_assert(offsetof(RenderDevice, three_readbacks) == 0x3df8);
static_assert(offsetof(RenderDevice, post_targets) == 0x3e10);
static_assert(offsetof(RenderDevice, decal_vertex_count) == 0x3ff0);
static_assert(offsetof(RenderDevice, light_volume_vertices) == 0x3ff8);
static_assert(offsetof(RenderDevice, quad_vertex_buffer) == 0x4018);
static_assert(offsetof(RenderDevice, sky_box_vertices) == 0x4020);
static_assert(offsetof(RenderDevice, sky_box_indices) == 0x4028);
static_assert(offsetof(RenderDevice, sky_dome_vertices) == 0x4030);
static_assert(offsetof(RenderDevice, sky_dome_indices) == 0x4038);
static_assert(offsetof(RenderDevice, cloud_resource) == 0x4040);
static_assert(offsetof(RenderDevice, cloud_dome) == 0x4048);
static_assert(offsetof(RenderDevice, cloud_target) == 0x4050);
static_assert(offsetof(RenderDevice, light_source_buffer) == 0x4058);
static_assert(offsetof(RenderDevice, shared_input_view) == 0x4060);
static_assert(offsetof(RenderDevice, spare_target_width) == 0x4068);
static_assert(offsetof(RenderDevice, spare_target_height) == 0x406c);
static_assert(offsetof(RenderDevice, spare_target_texture) == 0x4070);
static_assert(offsetof(RenderDevice, scene_copy_target) == 0x4078);
static_assert(offsetof(RenderDevice, scene_copy_view) == 0x4080);
static_assert(offsetof(RenderDevice, small_targets) == 0x4090);
static_assert(offsetof(RenderDevice, projector_textures) == 0x4120);
static_assert(offsetof(RenderDevice, projector_count) == 0x4140);
static_assert(offsetof(RenderDevice, shadow_slot_views) == 0x4168);
static_assert(offsetof(RenderDevice, shadow_views) == 0x4188);
static_assert(offsetof(RenderDevice, cascade_shadow_view) == 0x41b0);
static_assert(offsetof(RenderDevice, cascade_depth_views) == 0x41b8);
static_assert(offsetof(RenderDevice, shadowed_lights) == 0x41f0);
static_assert(offsetof(RenderDevice, shadowed_light_ids) == 0x43f0);
static_assert(offsetof(RenderDevice, shadowed_light_count) == 0x4400);
static_assert(offsetof(RenderDevice, shadow_slot_mask) == 0x4404);
static_assert(offsetof(RenderDevice, volume_first_vertex) == 0x4408);
static_assert(offsetof(RenderDevice, masked_light_count) == 0x4410);
static_assert(offsetof(RenderDevice, decal_light_count) == 0x4414);
static_assert(offsetof(RenderDevice, light_buffer) == 0x4418);
static_assert(offsetof(RenderDevice, masked_light_buffer) == 0x4420);
static_assert(offsetof(RenderDevice, probe_buffer) == 0x4428);
static_assert(offsetof(RenderDevice, item_buffers) == 0x4430);
static_assert(offsetof(RenderDevice, decal_light_buffer) == 0x4440);
static_assert(offsetof(RenderDevice, light_buffer_view) == 0x4448);
static_assert(offsetof(RenderDevice, masked_light_buffer_view) == 0x4450);
static_assert(offsetof(RenderDevice, other_light_buffer_view) == 0x4458);
static_assert(offsetof(RenderDevice, item_buffer_views) == 0x4460);
static_assert(offsetof(RenderDevice, decal_light_buffer_view) == 0x4470);
static_assert(offsetof(RenderDevice, quad_constants) == 0x4590);
static_assert(offsetof(RenderDevice, debug_quad_first_zero) == 0x45b0);
static_assert(offsetof(RenderDevice, debug_quad_level) == 0x45b4);
static_assert(offsetof(RenderDevice, debug_quad_zeros) == 0x45b8);
static_assert(offsetof(RenderDevice, debug_quad_matrix) == 0x45c0);
static_assert(offsetof(RenderDevice, debug_quad_rect) == 0x4600);
static_assert(offsetof(RenderDevice, quad_constant_buffer) == 0x4610);
static_assert(offsetof(RenderDevice, forward_view) == 0x87c0);
static_assert(offsetof(RenderDevice, caster_lists) == 0x87e0);
static_assert(offsetof(RenderDevice, pair_readback) == 0x8830);
static_assert(offsetof(RenderDevice, pair_sources) == 0x8838);
static_assert(offsetof(RenderDevice, dispatch_inputs) == 0x8848);
static_assert(offsetof(RenderDevice, dispatch_width) == 0x8878);
static_assert(offsetof(RenderDevice, dispatch_height) == 0x887c);
static_assert(offsetof(RenderDevice, object_id_buffers) == 0x8880);
static_assert(offsetof(RenderDevice, volume_views) == 0x8898);
static_assert(offsetof(RenderDevice, velocity_index) == 0x8918);
static_assert(offsetof(RenderDevice, velocity_targets) == 0x8920);
static_assert(offsetof(RenderDevice, checkerboard_targets) == 0x8930);
static_assert(offsetof(RenderDevice, double_width_targets) == 0x8940);
static_assert(offsetof(RenderDevice, free_queries) == 0x10960);
static_assert(offsetof(RenderDevice, query_frame) == 0x10978);
static_assert(offsetof(RenderDevice, pending_queries) == 0x10980);
static_assert(offsetof(RenderDevice, delayed_releases) == 0x109c8);
static_assert(offsetof(RenderDevice, hdr_output) == 0x18a51);
static_assert(offsetof(RenderDevice, hdr_active) == 0x18a52);
static_assert(offsetof(RenderDevice, rebuild_wanted) == 0x18a53);

/// Which entry of RenderDevice::vertex_shaders is which, as far as our code names them.
struct VertexShader {
    static constexpr u32 shadow_slot = 3;
    static constexpr u32 debug_quad = 48;
    static constexpr u32 light_volume = 59;
    static constexpr u32 light_mask = 60;
    static constexpr u32 light_volume_quad = 62;
    static constexpr u32 fullscreen = 68;
    static constexpr u32 fur_volume = 72;
};

/// what the draw of one list is asked for
struct DrawListPass {
    u64 list; ///< a draw list of a RenderView
    u32 kind; ///< 0, or 5 and up for the shadow cascades
    u8 is_cached; ///< the cascade starts from its static depth
    u8 shadow_only;
    u8 unused_00e[0x2];
    u32 first_draw;
    u8 skip_state;
    u8 unused_015[0x3];
    u32 shadow_mask; ///< CascadeDescription::shadow_mask
    u8 keep_order;
    u8 is_reversed; ///< from LightVolume::flags, bit 15
    u8 unused_01e[0x2];
    u32 mode;
    u8 unused_024[0x4];
    u64 view;
};
static_assert(offsetof(DrawListPass, list) == 0x0);
static_assert(offsetof(DrawListPass, kind) == 0x8);
static_assert(offsetof(DrawListPass, is_cached) == 0xc);
static_assert(offsetof(DrawListPass, shadow_only) == 0xd);
static_assert(offsetof(DrawListPass, first_draw) == 0x10);
static_assert(offsetof(DrawListPass, skip_state) == 0x14);
static_assert(offsetof(DrawListPass, shadow_mask) == 0x18);
static_assert(offsetof(DrawListPass, keep_order) == 0x1c);
static_assert(offsetof(DrawListPass, is_reversed) == 0x1d);
static_assert(offsetof(DrawListPass, mode) == 0x20);
static_assert(offsetof(DrawListPass, view) == 0x28);
static_assert(sizeof(DrawListPass) == 0x30);

/// the box around a light
struct VolumeVertices {
    float vertices[0x90]; ///< 36 of four numbers
};
static_assert(offsetof(VolumeVertices, vertices) == 0x0);
static_assert(sizeof(VolumeVertices) == 0x240);

/// an occlusion query whose answer has not been read
struct PendingQuery {
    u64 query;
    u64 owner; ///< the QueryOwner
    u32 id; ///< the name number of what was asked about
};
static_assert(offsetof(PendingQuery, query) == 0x0);
static_assert(offsetof(PendingQuery, owner) == 0x8);
static_assert(offsetof(PendingQuery, id) == 0x10);

struct QueryOwner {
    u8 unused_000[0x68];
    u64 chains[8]; ///< QueryAnswer, by the lowest three bits of the id
};
static_assert(offsetof(QueryOwner, chains) == 0x68);

struct QueryAnswer {
    u32 id;
    u32 second_id; ///< the same number again
    u32 state; ///< 1 = visible, 2 = hidden
    u8 unused_00c[0x4];
    u64 next;
};
static_assert(offsetof(QueryAnswer, id) == 0x0);
static_assert(offsetof(QueryAnswer, second_id) == 0x4);
static_assert(offsetof(QueryAnswer, state) == 0x8);
static_assert(offsetof(QueryAnswer, next) == 0x10);

/// what the shaders get of a light source
struct LightSourceRecord {
    u32 head_words[5];
    float colour[3]; ///< red, green, blue, with the intensity in it
    u32 tail_words[8];
};
static_assert(offsetof(LightSourceRecord, head_words) == 0x0);
static_assert(offsetof(LightSourceRecord, colour) == 0x14);
static_assert(offsetof(LightSourceRecord, tail_words) == 0x20);
static_assert(sizeof(LightSourceRecord) == 0x40);

struct LightSource {
    u8 unused_000[0x28];
    u32 position_words[3];
    u8 colour[4]; ///< blue, green, red
    float intensity;
    u32 value_words[7];
};
static_assert(offsetof(LightSource, position_words) == 0x28);
static_assert(offsetof(LightSource, colour) == 0x34);
static_assert(offsetof(LightSource, intensity) == 0x38);
static_assert(offsetof(LightSource, value_words) == 0x3c);

/// The block the game's function that binds a material's resources works on.
struct ResourceBindings {
    u8 unused_000[0xe80];
    float rows[0x1c];
    u64 buffer;
};
static_assert(offsetof(ResourceBindings, rows) == 0xe80);
static_assert(offsetof(ResourceBindings, buffer) == 0xef0);
static_assert(sizeof(ResourceBindings) == 0xef8);

/// the block volume_constant_buffer is filled from
inline constexpr u32 VolumeConstantsStart = offsetof(RenderDevice, volume_colour_words);
inline constexpr u32 VolumeConstantsBytes = offsetof(RenderDevice, volume_constant_buffer) - VolumeConstantsStart;
static_assert(VolumeConstantsBytes == 0x1f0);

/// How much of a RenderDevice our pass workers copy: everything our draw path reads (the last ones are the pending_queries), rounded up.
inline constexpr size_t RenderDeviceCopyBytes = 0x11000;
/// how many lists of the size of pending_queries' would fit in such a copy; the limit for query_frame there
inline constexpr size_t RenderDeviceCopyQueryLists = (RenderDeviceCopyBytes - offsetof(RenderDevice, pending_queries[0].count)) / sizeof(GameArray);

} // namespace Core::Binding
