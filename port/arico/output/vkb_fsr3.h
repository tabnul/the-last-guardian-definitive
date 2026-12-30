// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/output/output_frame.h"

namespace Core::Vk {
class Context;
}

/// FSR 3.1 (the portable Vulkan API of UniversalScalers-Vulkan by @FireBurn, ffx_vk_portable.h): native anti-aliasing when the render and output size are equal,
/// else the upscale. Recording thread only.
namespace Core::Vkb::Output::Fsr3 {

/// The context for these sizes (after Destroy). `hdr`: it reads the HDR scene colour (native anti-aliasing), with its own auto exposure; false: the game's
/// finished 8-bit frame, neither. False: failed, the log says how
bool Create(const Core::Vk::Context& instance, u32 width, u32 height, u32 output_width, u32 output_height, bool hdr);
/// The context exists
bool Ready();
/// Frees the context; the caller has made sure that no frame in flight uses it
void Destroy();
/// Reads color, depth and motion_uv (each with its usage), jitter, reset, hdr, frame_ms, sharpness and the camera; writes output. The images are in GENERAL; the
/// caller places the barriers around it. False: nothing was recorded, the log says why
bool Record(vk::CommandBuffer cmd, const Frame& frame);

} // namespace Core::Vkb::Output::Fsr3
