// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A3 (2026-11-30): the frame's scene culling done by our code. TLG_LEGACY_SCENE_CULL=1 gives it back to the
// engine; TLG_SCENE_CULL_OFF=task,body,init,planes,spawn,inline,sort,volume,settings,skin,cascades per part; TLG_SCENE_CULL_VERIFY=init,
// planes,spawn,volume,skin,cascades compares each helper with the engine's.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeSceneCull {

/// Scene_CullViews (ghidra 0x01e0eec0, rdi = scene): under the scene lock, the camera view, the extra camera views, the light shadow
/// views, the sun's cascade views, each with its cull jobs, then the wait for the jobs and the sort of every view's draw lists. Hook
/// "scene_cull_body".
u64 PS4_SYSV_ABI SceneCullBody(u64, u64, u64, u64, u64, u64, u64, u64);

/// The SceneCull task (ghidra 0x01d0cd50): the body above for the scene (App + 0xa8). Hook "scene_cull_task".
u64 PS4_SYSV_ABI SceneCullTask(u64, u64, u64, u64, u64, u64, u64, u64);

/// The shadow size the shadow shaders get for their softening (size, 1 / size): the game's own size when the shadow resolution setting enlarges the
/// maps. The filter is a fixed number of map pixels wide, so with the enlarged size its edges get 2 times narrower and shimmer; the Classic
/// renderer enlarges the images without telling the game, so its shaders keep the game's size too. `real`: the size of the maps now.
/// Toggle ShadowSoftNarrow (live): the enlarged size, as before.
u32 ShadowFilterSize(u32 real);

u64 FindHandler(const char* name);
nlohmann::json Report();
/// New engine part 4194304 (the draw lists sorted side by side): sort a copy again by itself and compare; the counters.
void SetSortsCheck(bool on);
nlohmann::json SortsReport();

} // namespace Core::NativeSceneCull
