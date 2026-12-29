// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"

/// The labels the game signals and waits for.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindFenceHandler(const std::string& name);

} // namespace Core::NativeDraw
