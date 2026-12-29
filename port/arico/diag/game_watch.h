// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"

/// Debug readings of single game objects.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindWatchHandler(const std::string& name);

} // namespace Core::NativeDraw
