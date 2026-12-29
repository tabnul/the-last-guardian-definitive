// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"

/// How long each job ran.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindSpanHandler(const std::string& name);

} // namespace Core::NativeDraw
