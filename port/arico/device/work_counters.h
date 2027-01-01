// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <utility>
#include <nlohmann/json_fwd.hpp>
#include "arico/diag/trims.h"
#include "base/types.h"

/// What is counted about the game's calls on their way to the device: the work taken, the calls that asked for nothing and the ones that could not be done.
namespace Core::NativeDraw {

/// Cumulative counters of the native path (read by the debug server's /native endpoint; the log lines use their own).
struct LiveCounters {
    std::atomic<u64> mode_switch_exec{}, asc_barrier_exec{}, barrier_calls_skipped{}, calls_with_nothing_to_do{}, empty_calls{};
    std::atomic<u64> counter_readback{}, counter_value_stream{}, counter_value_not_ours{};
    std::atomic<u64> track_native{}, track_fce{};
    std::array<std::atomic<u64>, 12> fixed_null{}; ///< why Fixed::Build gave no fixed state (by exit point)
};
LiveCounters& Live();

/// The draws and the dispatches taken so far.
std::pair<u64, u64> DrawAndDispatchCounts();
/// A dispatch or copy of size zero: the game asks for no work (it does so when a list is empty). Counted, not told. Returns the "taken" answer of a hook.
u64 EmptyCall();
/// A draw, dispatch, copy, clear or fence whose object or address is missing, so that nothing can be done. It is counted and told, and the game's own function (which would only write packets
/// that nothing reads) is not run either. Returns the "taken" answer of a hook.
u64 NothingToDo(const char* call, u64 ret);

namespace Vkb {
extern Core::Trims::Tally draws, inline_draws, dispatches, indirect_dispatches; ///< the work taken from the game's calls
} // namespace Vkb

} // namespace Core::NativeDraw

namespace Core::Vkb {

/// Note 76: the game's own work below the API that is not run: its clears, its copy of a texture, the target eliminate, the clear quad, the HTILE clear and the fast clear
/// eliminate in the colour transition. They wrote command packets, the descriptor cache of the game's own internal shaders and compression states, none of which we read.
enum class EngineCall : u32 { ClearRtv, ClearDsv, CopyTexture, TargetEliminate, ClearQuad, HtileClear, FastClearEliminate, Count };
void NoteEngineCallSkipped(EngineCall call);
[[nodiscard]] nlohmann::json EngineCallsSkipped();

} // namespace Core::Vkb
