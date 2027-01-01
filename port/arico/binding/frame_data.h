// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: frame data. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/render_view.h"
#include "arico/binding/scene_views.h"

namespace Core::Binding {

/// what one frame is drawn from
struct FrameData {
    SharedFrustums frustums; ///< copied from the Scene
    u8 unused_5b0[0x8];
    u64 next_free; ///< address of the next free byte of the frame's own memory
    u8 unused_5c0[0x10];
    RenderView views[0x40];
    u32 view_count;
    u32 batch_count;
    u8 unused_29dd8[0x4];
    u32 decal_count;
    u8 unused_29de0[0x4];
    u32 instance_count;
    u64 particle_buffers; ///< the MeshBuffer with the particle work buffers
    u64 particle_groups; ///< the GameArray of ParticleGroupSlot
    u32 particle_count; ///< simulated particles
    u8 unused_29dfc[0x4];
    u64 first_skinned_object;
    u8 unused_29e08[0x8];
    u64 first_shared_node; ///< address of a SharedObjectNode
    u64 last_shared_node; ///< address of a SharedObjectNode
    u8 skin_slot_values[0x8000]; ///< 16 bytes for each skin slot
    u64 current_view; ///< the RenderView main_view_constants belongs to
    u64 outer_view; ///< address of the RenderView that is current again after an extra or split view
    GameArray ray_test_groups; ///< pointers to RayTestGroup
    GameArray item_test_groups; ///< pointers to ItemTestGroup
    GameArray box_test_groups; ///< pointers to BoxTestGroup
    GameArray compute_items; ///< pointers to ComputeItem
    u64 test_results; ///< the TestResults
    u8 unused_31e98[0xc];
    u32 used_slot_count; ///< scene slots
    u32 camera_cut; ///< not 0: nothing of the previous frame may be reused
    float frame_step;
    float far_box_low[4]; ///< the camera's position minus and plus its far range
    float far_box_high[4];
    u64 particle_index_buffer; ///< the wet surfaces use it as their water
    GameArray dynamic_buffers; ///< also handed to the job that makes the view's jobs
    u64 view_values; ///< address of the FogBlockData made for the current view
    u32 state; ///< 0: free, 1: being filled, 3: filled
    u32 cleared_at_post; ///< set to 0 just before the frame is handed to the render thread
};
static_assert(offsetof(FrameData, frustums) == 0x0);
static_assert(offsetof(FrameData, next_free) == 0x5b8);
static_assert(offsetof(FrameData, views) == 0x5d0);
static_assert(offsetof(FrameData, view_count) == 0x29dd0);
static_assert(offsetof(FrameData, batch_count) == 0x29dd4);
static_assert(offsetof(FrameData, decal_count) == 0x29ddc);
static_assert(offsetof(FrameData, instance_count) == 0x29de4);
static_assert(offsetof(FrameData, particle_buffers) == 0x29de8);
static_assert(offsetof(FrameData, particle_groups) == 0x29df0);
static_assert(offsetof(FrameData, particle_count) == 0x29df8);
static_assert(offsetof(FrameData, first_skinned_object) == 0x29e00);
static_assert(offsetof(FrameData, first_shared_node) == 0x29e10);
static_assert(offsetof(FrameData, last_shared_node) == 0x29e18);
static_assert(offsetof(FrameData, skin_slot_values) == 0x29e20);
static_assert(offsetof(FrameData, current_view) == 0x31e20);
static_assert(offsetof(FrameData, outer_view) == 0x31e28);
static_assert(offsetof(FrameData, ray_test_groups) == 0x31e30);
static_assert(offsetof(FrameData, item_test_groups) == 0x31e48);
static_assert(offsetof(FrameData, box_test_groups) == 0x31e60);
static_assert(offsetof(FrameData, compute_items) == 0x31e78);
static_assert(offsetof(FrameData, test_results) == 0x31e90);
static_assert(offsetof(FrameData, used_slot_count) == 0x31ea4);
static_assert(offsetof(FrameData, camera_cut) == 0x31ea8);
static_assert(offsetof(FrameData, frame_step) == 0x31eac);
static_assert(offsetof(FrameData, far_box_low) == 0x31eb0);
static_assert(offsetof(FrameData, far_box_high) == 0x31ec0);
static_assert(offsetof(FrameData, particle_index_buffer) == 0x31ed0);
static_assert(offsetof(FrameData, dynamic_buffers) == 0x31ed8);
static_assert(offsetof(FrameData, view_values) == 0x31ef0);
static_assert(offsetof(FrameData, state) == 0x31ef8);
static_assert(offsetof(FrameData, cleared_at_post) == 0x31efc);
static_assert(sizeof(FrameData) == 0x31f00);

struct ComputeTargets {
    u8 unused_000[0x250];
    u64 textures; ///< the seven game textures the compute items write
};
static_assert(offsetof(ComputeTargets, textures) == 0x250);

/// one job of the main view's compute list
struct ComputeItem {
    u8 unused_000[0x240];
    u64 buffers[2]; ///< GpuBufferObject, used in turn
    u8 unused_250[0x18];
    s32 count;
    s32 first_index; ///< the entry of buffers bound first
    s32 second_index;
    u8 unused_274[0x14];
    u64 constant_holder; ///< the ConstantHolder
};
static_assert(offsetof(ComputeItem, buffers) == 0x240);
static_assert(offsetof(ComputeItem, count) == 0x268);
static_assert(offsetof(ComputeItem, first_index) == 0x26c);
static_assert(offsetof(ComputeItem, second_index) == 0x270);
static_assert(offsetof(ComputeItem, constant_holder) == 0x288);

/// a texture the processor fills
struct DynamicTexture {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0xa];
    u16 state_bits; ///< bit 1 = has to be filled
    u8 unused_018[0x20];
    u64 fill_source;
};
static_assert(offsetof(DynamicTexture, references) == 0x8);
static_assert(offsetof(DynamicTexture, state_bits) == 0x16);
static_assert(offsetof(DynamicTexture, fill_source) == 0x38);

/// the game object with the scene's default surroundings
struct EnvironmentObject {
    u8 unused_000[0x294];
    float exposure;
};
static_assert(offsetof(EnvironmentObject, exposure) == 0x294);

} // namespace Core::Binding
