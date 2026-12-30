// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"

/// The names of the game's shaders.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindShaderNameHandler(const std::string& name);

} // namespace Core::NativeDraw
