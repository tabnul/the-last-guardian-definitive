// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A14 (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the game's AI, input and camera tasks done by our code.
// TLG_LEGACY_ENGINE_AI=1 gives them back to the engine.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeAi {

/// Debug census (TLG_VKB_TASK_RUN_CENSUS=1): the task scheduler's run step (ghidra 0x01e4a840: the current task, TCB - 0x18, its slot + 0x28) noted by task
/// name and run function, to find the task runs this plan takes over. Mid hook "task_run_census" at 0x01e4a857 (the engine always runs).
u64 PS4_SYSV_ABI TaskRunCensus(GuestHooks::MidContext* context);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeAi
