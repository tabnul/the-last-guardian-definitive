// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: scene views. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/cascade.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// frustums that everything in the scene can test against; copied whole into the frame data
struct SharedFrustums {
    u32 used_bits;
    u8 unused_004[0xc];
    float planes[0xd8]; ///< nine sets of six planes
    float matrices[0x90]; ///< nine: the inverse of the camera, then one a shadow view
};
static_assert(offsetof(SharedFrustums, used_bits) == 0x0);
static_assert(offsetof(SharedFrustums, planes) == 0x10);
static_assert(offsetof(SharedFrustums, matrices) == 0x370);
static_assert(sizeof(SharedFrustums) == 0x5b0);
/// one set of six planes, in SharedFrustums and in every view
inline constexpr u64 FrustumPlanesBytes = 6 * 4 * sizeof(float);
static_assert(FrustumPlanesBytes == 0x60);

/// one view of the scene; the first is the main one
struct CullView {
    u64 next; ///< address of the next view in its chain
    u8 unused_008[0x8];
    float view_projection[0x10];
    float light_view[0x10];
    float light_projection[0x10];
    float frustum_planes[0x18];
    u64 caster_list;
    u64 render_target; ///< address
    u64 camera; ///< address of a counted ViewCamera
    u8 unused_148[0x8];
    float eye[4];
    GameArray volumes; ///< OccluderVolume
    u8 unused_178[0x18];
    u32 used_volume_count;
    u32 used_opening_count;
    GameArray lights; ///< addresses of Light
    GameArray draw_lists[0xd]; ///< DrawListEntry by category
    u64 sun; ///< address of its Light
    u64 shadowed_lights[4]; ///< addresses of Light
    u32 light_view_index[4]; ///< the shadow view of each, ~0 = none
    u32 shadowed_light_count;
    u8 unused_324[0x4];
    u64 first_cascade_view; ///< address of a CullView; they are chained
    u64 last_cascade_view;
    u8 unused_338[0x8];
    CascadeDescription cascades;
    u64 moving_view; ///< address of the second view that holds only the moving objects
    u32 view_flags; ///< bit 7: no shadows, 0x100: shadow map kept, 0x200: drawn for the first time
    u32 paused_index; ///< ~0 while the view runs
    u8 kept_shadow_slot; ///< 0xff = none
    u8 unused_5c1[0x3];
    u32 cleared_words[3];
    u32 pending_jobs[0x15]; ///< by category
    u32 kept_objects[0x15]; ///< by category
    s32 job_categories[0x15];
    u32 job_category_count;
    u32 view_kind; ///< 1: extra or light, 2: camera, 3: cascade
    u8 unused_6d4[0xc];
};
static_assert(offsetof(CullView, next) == 0x0);
static_assert(offsetof(CullView, view_projection) == 0x10);
static_assert(offsetof(CullView, light_view) == 0x50);
static_assert(offsetof(CullView, light_projection) == 0x90);
static_assert(offsetof(CullView, frustum_planes) == 0xd0);
static_assert(offsetof(CullView, caster_list) == 0x130);
static_assert(offsetof(CullView, render_target) == 0x138);
static_assert(offsetof(CullView, camera) == 0x140);
static_assert(offsetof(CullView, eye) == 0x150);
static_assert(offsetof(CullView, volumes) == 0x160);
static_assert(offsetof(CullView, used_volume_count) == 0x190);
static_assert(offsetof(CullView, used_opening_count) == 0x194);
static_assert(offsetof(CullView, lights) == 0x198);
static_assert(offsetof(CullView, draw_lists) == 0x1b0);
static_assert(offsetof(CullView, sun) == 0x2e8);
static_assert(offsetof(CullView, shadowed_lights) == 0x2f0);
static_assert(offsetof(CullView, light_view_index) == 0x310);
static_assert(offsetof(CullView, shadowed_light_count) == 0x320);
static_assert(offsetof(CullView, first_cascade_view) == 0x328);
static_assert(offsetof(CullView, last_cascade_view) == 0x330);
static_assert(offsetof(CullView, cascades) == 0x340);
static_assert(offsetof(CullView, moving_view) == 0x5b0);
static_assert(offsetof(CullView, view_flags) == 0x5b8);
static_assert(offsetof(CullView, paused_index) == 0x5bc);
static_assert(offsetof(CullView, kept_shadow_slot) == 0x5c0);
static_assert(offsetof(CullView, cleared_words) == 0x5c4);
static_assert(offsetof(CullView, pending_jobs) == 0x5d0);
static_assert(offsetof(CullView, kept_objects) == 0x624);
static_assert(offsetof(CullView, job_categories) == 0x678);
static_assert(offsetof(CullView, job_category_count) == 0x6cc);
static_assert(offsetof(CullView, view_kind) == 0x6d0);
static_assert(sizeof(CullView) == 0x6e0);

struct LightStatistic {
    u32 kept_count;
    u32 scene_count;
};
static_assert(offsetof(LightStatistic, kept_count) == 0x0);
static_assert(offsetof(LightStatistic, scene_count) == 0x4);
static_assert(sizeof(LightStatistic) == 0x8);

/// a view another part of the game asked for
struct RequestedView {
    u8 unused_000[0x60];
    u64 render_target; ///< address
    u64 camera; ///< address of a SceneCamera
    u8 unused_070[0x30];
    u8 flags; ///< bit 1: off, bit 2: no shadows
};
static_assert(offsetof(RequestedView, render_target) == 0x60);
static_assert(offsetof(RequestedView, camera) == 0x68);
static_assert(offsetof(RequestedView, flags) == 0xa0);

} // namespace Core::Binding
