// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "arico/output/output_frame.h"

namespace Core::Vk {
class Context;
}

/// Issue 42 (part s): RCAS passes after the anti-aliasing, as ExtraSharpen / DlssSharpen in the Classic Engine (the renderer up to v0.99.3). The result ping-pongs between the frame's
/// output and an image of our own. Recording thread only.
namespace Core::Vkb::Output::Rcas {

/// Our image, with the size, format and use of the output (after DestroyImage). False: not made
bool CreateImage(const Core::Vk::Context& instance, u32 width, u32 height);
/// The caller has made sure that no frame in flight uses it
void DestroyImage(const Core::Vk::Context& instance);
/// The image exists and the pipeline could be made (on the first call; a failure is logged once)
bool Ready(const Core::Vk::Context& instance);
/// The pipeline could not be made: the anti-aliasing's own sharpening only
bool Broken();
/// One pass per strength on the frame's output (RGBA16F, GENERAL); returns the image that holds the result: the output, or ours after an odd number of passes
Image Record(vk::CommandBuffer cmd, const Frame& frame, std::span<const float> strengths);
/// Passes recorded (any thread)
u64 Passes();

} // namespace Core::Vkb::Output::Rcas
