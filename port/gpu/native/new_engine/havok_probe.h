// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "HavokProbe" (262144): which tasks Havok's task queue runs inside a physics step, on which thread, how long, and which
// tasks wait for each. Only looks; the queue and its tasks are untouched. tools/havok_show.py works out the critical path from the dump.
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "common/types.h"

namespace Core::NewEngine::HavokProbe {

void Switch(bool wanted);
/// The physics step (PhysicsUpdatePhase0) begins / ends on this thread
void StepBegin();
void StepEnd();
/// Forget the rows, collect again
void Restart();
[[nodiscard]] u64 FindHandler(const char* name);
/// {"tsc_per_us", "steps": [[thread, t0, t1]], "rows": [[thread, t0, t1, run function, task record, [records that wait for it]]]}
[[nodiscard]] nlohmann::json Dump();

} // namespace Core::NewEngine::HavokProbe
