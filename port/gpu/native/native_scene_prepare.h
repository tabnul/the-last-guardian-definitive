// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A1b / A1c (2026-11-30): the two render-side scene tasks no other item had, done by our code.
// A1b PrepareScene (task 0x01d0d110 -> 0x01e13e60): per-frame upkeep and the 2D overlay geometry (shapes with curved edges, quads,
// triangles into the overlay vertex buffer). A1c GatherSceneOnly (task 0x01d0cb70 -> 0x01e12130): the scene's object lists cleared,
// sized and gathered again under the scene lock.
// TLG_LEGACY_SCENE_PREPARE=1 gives both back to the engine; TLG_SCENE_PREPARE_OFF=prepare,gather per part;
// TLG_SCENE_PREPARE_VERIFY=geometry,gather checks ours against the engine's.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeScenePrepare {

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeScenePrepare
