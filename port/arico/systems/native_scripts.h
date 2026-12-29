// SPDX-License-Identifier: GPL-2.0-or-later
// The game's script tasks done by our code (call hooks).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeScripts {

/// A13a, `Task:ScriptMgrGc`'s run: under the script manager's recursive lock, the Lua heap size (KB), the collector restarted, steps of
/// a sixteenth of the heap until the cycle ends or the frame's time budget (heap KB x the constant / the TSC rate) is spent, the collector
/// stopped again. Call hook "script_gc".
u64 PS4_SYSV_ABI ScriptGc(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeScripts
