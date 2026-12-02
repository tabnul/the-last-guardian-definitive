// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A9 / A2 / A3 (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the scene's per-frame preparation tasks
// done by our code. TLG_LEGACY_ENGINE_SCENE_PREP=1 gives them back to the engine.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeScenePrep {

/// A9, the PrepareSkin task body (ghidra 0x01e13010 Scene_PrepareSkin, rdi = the scene): two registry passes (skin counts copied to the palettes, palette
/// arrays refreshed from their source), the first object of the scene's two lists without skin state (+ 0x18c) set up (0x01e28ac0, once a frame), and
/// a skin job (0x01e2c040) for each object of the second list that has work. Call hook "scene_prepare_skin".
u64 PS4_SYSV_ABI PrepareSkin(u64 scene, u64, u64, u64, u64, u64, u64, u64);

/// A2, the PrepareMaterial task body (ghidra 0x01e13270, rdi = the scene) without the PS4 heap mover (deleted: no moves, no texture detail drop, no
/// label packet or wait): heap snapshots, state word steps, the released-resource sweep, the three material registry passes. Call hook
/// "scene_prepare_material".
u64 PS4_SYSV_ABI PrepareMaterial(u64 scene, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeScenePrep
