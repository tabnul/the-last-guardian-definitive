// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan (2026-11-29): a check for engine functions that our code replaces whole (call hooks). The engine's run is recorded through a swapped
// virtual table of its device context (every call forwarded); then our function runs against the same context with a recording table that forwards nothing and
// answers each call with the value the engine's run got, and the two lists of calls are compared (slot, plain arguments, the arrays and constant bytes they point to).

#pragma once

#include <functional>
#include <string>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeCtxTrace {

/// At the start of the engine's function (its call hook, returning 0): the context's calls are recorded and forwarded until Finish.
void BeginEngine(u64 ctx);

/// At the end of the engine's function (a mid hook before its epilogue): the engine's record closes, `ours` runs against the dry table, the lists are compared
/// under `name`. False when no engine record was open.
bool Finish(const char* name, const std::function<void()>& ours);

/// True while a record is open on this thread.
bool Active();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeCtxTrace
