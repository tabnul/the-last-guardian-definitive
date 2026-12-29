// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"

/// Hooks around the game's job system.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindJobHandler(const std::string& name);

/// The end of a job's first callback on this thread (`job` = the job record): what the mid hooks AnimJobDone / AnimJobDonePrio do inside the engine's
/// job run. Our JobRun (native_frame.cpp) replaces that function, so the hooks never run there and it calls this itself.
void JobCallbackDone(u64 job);

} // namespace Core::NativeDraw
