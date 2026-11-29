// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A13 (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the game's script tasks done by our code (call hooks).
// TLG_LEGACY_ENGINE_SCRIPTS=1 gives them back to the engine.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeScripts {

/// A13a, `Task:ScriptMgrGc`'s run (ghidra 0x01d12950): under the script manager's recursive lock, the Lua heap size (KB), the collector restarted, steps of
/// a sixteenth of the heap until the cycle ends or the frame's time budget (heap KB x the constant at 0x024f17e0 / the TSC rate) is spent, the collector
/// stopped again. Call hook "script_gc".
u64 PS4_SYSV_ABI ScriptGc(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeScripts
