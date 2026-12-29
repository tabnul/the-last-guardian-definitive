// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/native_sync.h"
#include "base/types.h"

/// A label the graphics queue signals when its work so far is done.
namespace Core::NativeDraw {

/// V1b: an end-of-pipe store of 0x10 at `address` on the graphics queue (the FenceEop idiom), with no interrupt
void VkbGraphicsFence(u64 address, u64 value, bool interrupt, Core::NativeSync::Source source = Core::NativeSync::Source::Immediate64);

/// RenderScene rewrite (engine ownership A6b): the engine's inline graphics end-of-pipe label (the store of 0x10 at `address` when the graphics work so far is done),
/// without its PS4 packet: under the backend the same fence the InlineFence hooks record. False when the backend is off (the caller keeps the engine's code).
bool GraphicsLabelFence(u64 address);

} // namespace Core::NativeDraw
