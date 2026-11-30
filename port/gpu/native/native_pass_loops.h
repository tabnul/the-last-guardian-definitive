// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A5b (2026-11-30): the engine's draw-pass functions that our RenderScene still called, written as our code (call hooks on
// each). TLG_LEGACY_PASS_LOOPS=1 gives them all back to the engine; TLG_PASS_LOOPS_OFF=<name>,... one each. TLG_PASS_LOOPS_VERIFY=<name>,...
// runs the engine's function (its context calls recorded, the context state at each draw kept), puts the context back to how it was at the
// start, runs ours dry (calls answered from the engine's record, draws recorded instead of made) and compares.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativePassLoops {

/// Set on the render thread while the engine's function runs under a verify: the backend's draw hooks report each draw.
inline thread_local bool engine_recording = false;
/// From the backend's draw hooks (TagAuto / TagIndexed) while engine_recording: the context state at an engine draw.
bool EngineDraw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3); ///< true: our dry run's draw (recorded, not drawn)

u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativePassLoops
