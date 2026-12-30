// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: scene. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/scene_views.h"

namespace Core::Binding {

/// the lists gathered anew every frame
struct SceneLists {
    GameArray lights;
    GameArray view_lists[0xd];
    GameArray instance_groups;
    GameArray batch_items; ///< items drawn as overlay batches
    GameArray second_instance_groups;
    GameArray skinned_objects; ///< the visible ones
    GameArray skin_job_objects; ///< skinned again every frame
    GameArray skin_setup_objects; ///< objects whose skin has to be set up; the scene draw adds to it under its lock
    GameArray custom_objects;
    u64 gathered_word;
    GameArray decal_groups;
    GameArray probe_objects;
    GameArray second_probe_objects;
    GameArray item_objects;
    GameArray volumes;
    GameArray custom_items; ///< addresses
    GameArray light_probes;
    u32 camera_cut;
    float frame_step;
};
static_assert(offsetof(SceneLists, lights) == 0x0);
static_assert(offsetof(SceneLists, view_lists) == 0x18);
static_assert(offsetof(SceneLists, instance_groups) == 0x150);
static_assert(offsetof(SceneLists, batch_items) == 0x168);
static_assert(offsetof(SceneLists, second_instance_groups) == 0x180);
static_assert(offsetof(SceneLists, skinned_objects) == 0x198);
static_assert(offsetof(SceneLists, skin_job_objects) == 0x1b0);
static_assert(offsetof(SceneLists, skin_setup_objects) == 0x1c8);
static_assert(offsetof(SceneLists, custom_objects) == 0x1e0);
static_assert(offsetof(SceneLists, gathered_word) == 0x1f8);
static_assert(offsetof(SceneLists, decal_groups) == 0x200);
static_assert(offsetof(SceneLists, probe_objects) == 0x218);
static_assert(offsetof(SceneLists, second_probe_objects) == 0x230);
static_assert(offsetof(SceneLists, item_objects) == 0x248);
static_assert(offsetof(SceneLists, volumes) == 0x260);
static_assert(offsetof(SceneLists, custom_items) == 0x278);
static_assert(offsetof(SceneLists, light_probes) == 0x290);
static_assert(offsetof(SceneLists, camera_cut) == 0x2a8);
static_assert(offsetof(SceneLists, frame_step) == 0x2ac);
static_assert(sizeof(SceneLists) == 0x2b0);

struct Scene {
    u32 lock;
    u8 unused_004[0xc];
    u64 render_target; ///< address; the target of the views without one of their own
    u8 unused_018[0x10];
    GameArray extra_views; ///< addresses of RequestedView
    GameArray added_objects; ///< addresses
    GameArray removed_objects; ///< addresses
    SceneLists lists;
    CullView views[0x40];
    u32 view_count;
    u8 unused_1bb24[0x4];
    u64 first_camera_view; ///< address of a CullView; they are chained
    u64 last_camera_view;
    u64 first_light_view;
    u64 last_light_view;
    u64 kept_shadow_lights[2]; ///< addresses of the lights whose shadow map is kept
    u32 kept_shadow_turn;
    u8 unused_1bb5c[0x4];
    u32 kept_object_count;
    u32 object_count;
    u32 kept_light_count;
    u32 light_count;
    GameArray light_statistics; ///< LightStatistic
    u8 cleared_by_cull[0x20]; ///< set to zero every frame; what it holds is not known
    u64 ripples;
    SharedFrustums frustums;
};
static_assert(offsetof(Scene, lock) == 0x0);
static_assert(offsetof(Scene, render_target) == 0x10);
static_assert(offsetof(Scene, extra_views) == 0x28);
static_assert(offsetof(Scene, added_objects) == 0x40);
static_assert(offsetof(Scene, removed_objects) == 0x58);
static_assert(offsetof(Scene, lists) == 0x70);
static_assert(offsetof(Scene, views) == 0x320);
static_assert(offsetof(Scene, view_count) == 0x1bb20);
static_assert(offsetof(Scene, first_camera_view) == 0x1bb28);
static_assert(offsetof(Scene, last_camera_view) == 0x1bb30);
static_assert(offsetof(Scene, first_light_view) == 0x1bb38);
static_assert(offsetof(Scene, last_light_view) == 0x1bb40);
static_assert(offsetof(Scene, kept_shadow_lights) == 0x1bb48);
static_assert(offsetof(Scene, kept_shadow_turn) == 0x1bb58);
static_assert(offsetof(Scene, kept_object_count) == 0x1bb60);
static_assert(offsetof(Scene, object_count) == 0x1bb64);
static_assert(offsetof(Scene, kept_light_count) == 0x1bb68);
static_assert(offsetof(Scene, light_count) == 0x1bb6c);
static_assert(offsetof(Scene, light_statistics) == 0x1bb70);
static_assert(offsetof(Scene, cleared_by_cull) == 0x1bb88);
static_assert(offsetof(Scene, ripples) == 0x1bba8);
static_assert(offsetof(Scene, frustums) == 0x1bbb0);

/// the game's list of moving objects
struct ActiveObjectList {
    u8 unused_000[0x48];
    u32 count;
    u8 unused_04c[0x4];
};
static_assert(offsetof(ActiveObjectList, count) == 0x48);
static_assert(sizeof(ActiveObjectList) == 0x50);

} // namespace Core::Binding
