// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/device/frame_features.h"
#include "arico/output/output_frame.h"

/// The frame's camera for DLSS frame generation, as NVIDIA's DLSS-FG guide asks (section 6): 4x4 matrices row-major for row
/// vectors (clip = view * view_to_clip), without the TAA jitter; world position and unit axes; near / far, vertical field of view (radians), width / height.
///
/// Read from the game's main view record when a scene is set up (device/view_camera.cpp). The record is built by AddView (native_scene_draw.cpp FillViewCells)
/// from the camera object; it holds the view matrix (the inverse of the camera's world matrix, which it also holds: row 3 = the position), and the projection
/// and the view-projection twice: once WITH the TAA jitter (and the main camera's clip offset), once WITHOUT. The pair without is what frame generation wants.
/// The forward axis is minus row 2 of the world matrix.
namespace Core::Vkb::FgCamera {

using Camera = Output::Camera;
using Frame = Output::CameraFrame;

using Device::ViewMatrices;
/// The camera is read for DLSS or FSR frame generation and for the AAs (FSR 3.1 / FSR 4 take its near, far and field of view)
[[nodiscard]] bool Wanted();
/// Keeps the main view's matrices for the next Take
void Note(const ViewMatrices& matrices);
/// A shadow, reflection or secondary view came by: only counted
void CountOtherView();
/// The game's render thread, at the combine's capture (with the jitter and the cut, in game order): this frame's camera. `cut`: the engine's camera cut (the
/// previous frame is not used). Null: FG off, no main view since the last call, or its matrices did not pass the checks (the bridge then uses its stand-in).
[[nodiscard]] std::shared_ptr<const Frame> Take(bool cut);
/// stats: vkb.aa.frame_generation.camera
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::FgCamera
