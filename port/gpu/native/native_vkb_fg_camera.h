// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

/// F2b G2 (engine-vulkan-backend.md): the frame's camera for DLSS frame generation, as NVIDIA's DLSS-FG guide asks (section 6): 4x4 matrices row-major for row
/// vectors (clip = view * view_to_clip), without the TAA jitter; world position and unit axes; near / far, vertical field of view (radians), width / height.
///
/// Read from the engine's main view record (FrameData + 0x5d0 + 0xa60 * i; its render object + 0x40 = 0) at SceneSetup. The record is built by AddView
/// (0x01dff9a0, ours: native_scene_draw.cpp FillViewCells) from the camera object v: record + 0x00 = the view matrix (the inverse of the camera's world matrix
/// v + 0x10, kept at record + 0x210, row 3 = the position), + 0x40 / + 0x80 = projection / view-projection WITH the TAA jitter (and the main camera's clip
/// offset, flags & 0x1000), + 0x190 / + 0x1d0 = the same two WITHOUT (v + 0x50 / v + 0xd0 as they are). RenderDev_UpdateViewConstants (0x01c90e20) takes
/// + 0x190 / + 0x1d0 instead of + 0x40 / + 0x80 when its last argument is set. The forward axis is minus row 2 (the record's own + 0x2a0).
namespace Core::Vkb::FgCamera {

/// Same layout as TlgDlssFgCamera (dlss_bridge/tlg_dlss_bridge.h, ABI 3); the glue checks it
struct Camera {
    float view_to_clip[4][4];
    float clip_to_view[4][4];
    float clip_to_prev_clip[4][4];
    float prev_clip_to_clip[4][4];
    float position[3];
    float up[3];
    float right[3];
    float forward[3];
    float near_plane;
    float far_plane;
    float fov;
    float aspect;
};

struct Frame {
    Camera camera;
    bool depth_inverted; ///< depth 1 is near (from the projection)
};

/// The game's render thread, SceneSetup (native_render_scene.cpp): `view` = the view record RenderScene draws. Only the main view is kept; only with DLSS FG on.
void NoteView(u64 view);
/// The game's render thread, at the combine's capture (with the jitter and the cut, in game order): this frame's camera. `cut`: the engine's camera cut (the
/// previous frame is not used). Null: FG off, no main view since the last call, or its matrices did not pass the checks (the bridge then uses its stand-in).
[[nodiscard]] std::shared_ptr<const Frame> Take(bool cut);
/// stats: vkb.aa.frame_generation.camera
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::FgCamera
