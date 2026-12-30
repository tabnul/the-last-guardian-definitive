// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <string>
#include "base/types.h"

/// The game's maps of its buffers and textures, and the hooks at its direct writes.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindMapHandler(const std::string& name);

/// The writes of this thread's open map are taken now: before the first draw, dispatch or copy that can read them.
void TakePendingDynamicMap();
/// How many maps were taken that way.
u64 MapsTakenAtWork();

} // namespace Core::NativeDraw
