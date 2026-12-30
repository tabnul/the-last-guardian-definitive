// SPDX-License-Identifier: GPL-2.0-or-later
// The game's AI, input and camera tasks done by our code.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeAi {

/// Debug census (TLG_VKB_TASK_RUN_CENSUS=1): the task scheduler's run step (the current task, TCB - 0x18, its slot + 0x28) noted by task
/// name and run function, to find the task runs this plan takes over. Mid hook "task_run_census" (the engine always runs).
u64 PS4_SYSV_ABI TaskRunCensus(GuestHooks::MidContext* context);
/// Job CPU census (/test_delay?job_times=1): the task the scheduler's run step ran last on this thread (its run function as an address in the game program; 0: none), cleared by the call;
/// `name` gets the task's name from the engine's name table when it has one
u64 TakeTaskRun(std::string* name);

/// A14a, an Ai2 task's step on the AI manager: the entities' updates, the Condor's Lua prepare tick, the enemy Condor Lua tick.
u64 PS4_SYSV_ABI CondorTick(u64 manager, u64, u64, u64, u64, u64, u64, u64);
/// A14b, an Ai2 task's step: the manager's job and the active character entities' jobs, chained one after the other.
u64 PS4_SYSV_ABI EntityJobs(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14c, an Ai2 task's step: entity slot + 0x60 updates, then the world's probe grids laid out and their ray probes queued.
u64 PS4_SYSV_ABI ProbeGrids(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14d, an Ai2 task's step: the AI manager's entity lists and array kept, then each active character's update and job.
u64 PS4_SYSV_ABI ManagerTick(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14 rest, the Ai2 prepare step (task Ai2PrepareTick): contact kinds reset, the contact decisions per entity name (contact
/// component, filters, the "Condor" chain body, distance, holder lookup), the prepared entities' updates, the probe results applied to grid cells.
/// TLG_VKB_AI_PREPARE_VERIFY=1 runs the engine's with same-state checks (mid hooks inside it).
u64 PS4_SYSV_ABI PrepareTick(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14 rest, the controller tasks: ControllerPrepareTick (each awake controller's slot + 0x50) and ControllerTick's body
/// (woken / sleeping controllers moved between the set's two arrays, a job for each awake one).
/// TLG_VKB_AI_CONTROLLER_VERIFY=1 works ControllerTick out on a model, runs the engine's and compares the arrays, places and jobs.
u64 PS4_SYSV_ABI ControllerPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI ControllerTick(u64 set, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeAi
