// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"
#include "arico/output/output_frame.h"
#include "arico/vk/vk_common.h"

namespace Core::Vk {
class Context;
}

/// FSR 4 native AA for Arico Engine (TLG_VKB_AA=fsr4, switch TLG_VKB_FSR4). The same provider, model files and inputs as FSR 4 in the Classic Engine
/// (the renderer up to v0.99.3; the v07 INT8 path): the HDR scene colour, the scene depth, the motion in render pixels (previous - current)
/// and the jitter. Only the native model (render size = output size) is loaded: Arico Engine's AA is native AA only. Its frames are retired on the new
/// engine's timeline (Core::Vkb::Stream) instead of a scheduler. Recording thread only.
namespace Core::Vkb::Fsr4 {

enum class Start : u32 {
    Ok,
    NoModel, ///< the model files (TLG_FSR4_DIR or fsr4_shaders) are missing: the one case the caller may fall back quietly (owner, pull request 51)
    Fault,   ///< anything else: the device lacks a feature, the backend or provider could not be made
};

/// Makes the provider for a `w` x `h` frame (native model). Problem() says why when not Ok.
Start Create(const Core::Vk::Context& instance, u32 w, u32 h);
/// Copies color and depth into images of its own, then runs FSR 4 on them, motion (view), jitter, reset, frame_ms, sharpness (its own RCAS) and the camera;
/// writes output (view). The images are in GENERAL. False: Problem() says why (the caller treats it as a fault).
bool Record(vk::CommandBuffer cmd, const Output::Frame& frame);
/// Frees the provider; the caller has made the device idle first
void Destroy();
[[nodiscard]] const std::string& Problem();

} // namespace Core::Vkb::Fsr4
