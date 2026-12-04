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
/// Job CPU census (/test_delay?job_times=1): the task the scheduler's run step ran last on this thread (its run function, ghidra; 0: none), cleared by the call;
/// `name` gets the task's name from the engine's name table when it has one
u64 TakeTaskRun(std::string* name);

/// A14a, an Ai2 task's step (ghidra 0x01295ff0) on the AI manager: the entities' updates, the Condor's Lua prepare tick, the enemy Condor Lua tick.
u64 PS4_SYSV_ABI CondorTick(u64 manager, u64, u64, u64, u64, u64, u64, u64);
/// A14b, an Ai2 task's step (ghidra 0x01296260): the manager's job and the active character entities' jobs, chained one after the other.
u64 PS4_SYSV_ABI EntityJobs(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14c, an Ai2 task's step (ghidra 0x01296750): entity slot + 0x60 updates, then the world's probe grids laid out and their ray probes queued.
u64 PS4_SYSV_ABI ProbeGrids(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14d, an Ai2 task's step (ghidra 0x01294860): the AI manager's entity lists and array kept, then each active character's update and job.
u64 PS4_SYSV_ABI ManagerTick(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14 rest, the Ai2 prepare step (ghidra 0x012950d0, task Ai2PrepareTick): contact kinds reset, the contact decisions per entity name (contact
/// component, filters, the "Condor" chain body, distance, holder lookup), the prepared entities' updates, the probe results applied to grid cells.
/// TLG_LEGACY_AI_PREPARE=1 gives it back to the engine; TLG_VKB_AI_PREPARE_VERIFY=1 runs the engine's with same-state checks (mid hooks inside it).
u64 PS4_SYSV_ABI PrepareTick(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// A14 rest, the controller tasks: ControllerPrepareTick (ghidra 0x01246ea0, each awake controller's slot + 0x50) and ControllerTick's body
/// (0x0176ecb0: woken / sleeping controllers moved between the set's two arrays, a job for each awake one). TLG_LEGACY_AI_CONTROLLER=1 gives them back;
/// TLG_VKB_AI_CONTROLLER_VERIFY=1 works ControllerTick out on a model, runs the engine's and compares the arrays, places and jobs.
u64 PS4_SYSV_ABI ControllerPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI ControllerTick(u64 set, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeAi
