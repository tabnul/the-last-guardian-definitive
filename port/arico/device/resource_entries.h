// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"

/// The game's buffers and textures: made, deleted, given memory.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindResourceHandler(const std::string& name);

/// The usage the texture was made with (3: for reading back on the processor).
u32 TextureUsage(u64 resource);

} // namespace Core::NativeDraw
