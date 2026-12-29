// SPDX-License-Identifier: GPL-2.0-or-later
// The two render-side scene tasks no other item had, done by our code.
// A1b PrepareScene : per-frame upkeep and the 2D overlay geometry (shapes with curved edges, quads,
// triangles into the overlay vertex buffer). A1c GatherSceneOnly : the scene's object lists cleared,
// sized and gathered again under the scene lock.
// TLG_SCENE_PREPARE_VERIFY=geometry,gather checks ours against the engine's.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeScenePrepare {

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeScenePrepare
