// SPDX-License-Identifier: GPL-2.0-or-later
// The frame's scene culling done by our code.
// TLG_SCENE_CULL_VERIFY=init,planes,spawn,volume,skin,cascades compares each helper with the engine's.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeSceneCull {

/// CullViews (rdi = scene): under the scene lock, the camera view, the extra camera views, the light shadow
/// views, the sun's cascade views, each with its cull jobs, then the wait for the jobs and the sort of every view's draw lists. Hook
/// "scene_cull_body".
u64 PS4_SYSV_ABI SceneCullBody(u64, u64, u64, u64, u64, u64, u64, u64);

/// The SceneCull task: the body above for the scene (App + 0xa8). Hook "scene_cull_task".
u64 PS4_SYSV_ABI SceneCullTask(u64, u64, u64, u64, u64, u64, u64, u64);

/// The shadow size the shadow shaders get for their softening (size, 1 / size): the game's own size when the shadow resolution setting enlarges the
/// maps. The filter is a fixed number of map pixels wide, so with the enlarged size its edges get 2 times narrower and shimmer.
/// `real`: the size of the maps now.
/// Toggle ShadowSoftNarrow (live): the enlarged size, as before.
u32 ShadowFilterSize(u32 real);

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeSceneCull
