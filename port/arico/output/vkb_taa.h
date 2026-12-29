// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "arico/output/output_frame.h"

namespace Core::Vk {
class Context;
}

/// Issue 57: TAA as in the Classic Engine, the renderer up to v0.99.3 (its TemporalUpscaler::RecordTaa with taa.comp): two histories (scene colour and depth, RGBA32F) alternate between
/// read and write. It has no sharpening of its own (the RCAS passes after it do that, vkb_rcas.h). Recording thread only.
namespace Core::Vkb::Output::Taa {

/// The pipeline (once) and the two histories at this size (after Destroy, so the first frame is a reset). False: `why` says what failed; Destroy frees the rest
bool Create(const Core::Vk::Context& instance, u32 width, u32 height, std::string& why);
/// The histories exist
bool Ready();
/// Frees the histories; the caller has made sure that no frame in flight uses them
void Destroy(const Core::Vk::Context& instance);
/// Reads color, depth and motion (views), jitter and reset; writes output. The images are in GENERAL; the caller places the barriers around it
void Record(vk::CommandBuffer cmd, const Frame& frame);
/// Frames recorded (any thread)
u64 Runs();

} // namespace Core::Vkb::Output::Taa
