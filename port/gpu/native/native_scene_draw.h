// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A1 (2026-11-30): the scene-to-frame snapshot done by our code. TLG_LEGACY_SCENE_DRAW=1 gives it back to the
// engine; TLG_SCENE_DRAW_OFF=task,body per part.

#pragma once
#include <array>
#include <vector>

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeSceneDraw {

/// Scene_SnapshotToFrameData (ghidra 0x01e15db0, rdi = scene, rsi = frame data): the whole snapshot (views, main view chain, spawners,
/// wind field, cascades, the frame's lists) under the scene lock. Called by the task below and by ps4render_ThreadMain. Hook
/// "scene_draw_body".
u64 PS4_SYSV_ABI SceneDrawBody(u64, u64, u64, u64, u64, u64, u64, u64);

/// The SceneDraw task (ghidra 0x01d0d4d0): flips the frame-data side (App + 0x88), waits for that side to be free (+ 0x31ef8 == 3),
/// resets it (0x01dfdea0) and snapshots the scene (App + 0xa8) into it. Hook "scene_draw_task".
u64 PS4_SYSV_ABI SceneDrawTask(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);
nlohmann::json Report();
/// New engine, part "scene": every batch is made both ways and compared
void SetBatchCheck(bool on);

/// Decoupling prototype (extra frames): the view record `rec` of frame data `fd` rebuilt as AddView does, with the camera matrix (v + 0x10, 16 floats)
/// and v + 0x100 (4 floats) replaced; the shader block too when `with_block`. False when the record has no camera.
bool RefillView(u64 fd, u64 rec, const float* matrix16, const float* p4, bool with_block);

/// Extra frames (TLG_EXTRA_FRAMES_OBJECTS): the objects' constant blocks SceneDraw made from view record `view` of frame data `fd` (logged then), made again from
/// the record as it is now (RefillView'd) and, with `move`, each model matrix moved on by `f` of its change since the tick before. The blocks' bytes before go
/// into `saved` (RestoreObjects puts them back). Returns the blocks made.
struct SavedBlock {
    u64 s;
    std::array<u8, 0x130> bytes;
};
u32 RefillObjects(u64 fd, u64 view, float f, bool move, std::vector<SavedBlock>& saved);
void RestoreObjects(std::vector<SavedBlock>& saved);

} // namespace Core::NativeSceneDraw
