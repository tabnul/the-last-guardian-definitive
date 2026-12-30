// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A16 (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the game's frame structure (main loop, task graph,
// job system) done by our code. TLG_LEGACY_ENGINE_FRAME=1 gives it back to the engine.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeFrame {

/// A16a, the task graph run (ghidra 0x01e4b3d0, rdi = the task manager, esi / edx = two flags passed to every task's run): every node reset (state + 0x80,
/// and + 0x24 "ran" unless the second flag is set) and announced (0x01e4a5d0); then the ready list (+ 0x68 / + 0x70, linked by + 0x90) is run one node at a
/// time (0x01e4a6f0 marks it running, its run slot + 0x30 unless it already ran, done state 4, its dependants released 0x01e4a8a0, a node without flags
/// + 0x84 & 6 appended to the done list + 0x78 / + 0x80); with nothing ready the manager polls (slot + 0x78) while nodes wait (+ 0x58), then drains the done
/// list (slot + 0x80) and finishes (0x01e49580). Returns 1 when every run returned non-zero. Call hook "frame_graph_run".
u64 PS4_SYSV_ABI TaskGraphRun(u64 manager, u64 flag_a, u64 flag_b, u64, u64, u64, u64, u64);

/// A16b, the job system's worker thread body (ghidra 0x01e4c420, rdi = its start record, kind + 8): its sleep queue, start hook, then until the system
/// stops (+ 0x118): kind 7 syncs with the app lock, kind 1 polls app + 0x48; a job from the main ring (kinds 0-5 first), the blocked ring, the second,
/// third and main rings; a job whose sync word still masks is parked on the blocked ring, else run (0x01e4baf0); with nothing, asleep on the system's
/// semaphore. Call hook "frame_worker_main".
/// The game posts a job (0x01e4ac30: job system, job). True: the new engine's scheduler has it (TLG_NEW_ENGINE=1), false: the game goes on
bool PostJob(u64 system, u64 job);
u64 PS4_SYSV_ABI WorkerMain(u64 start, u64, u64, u64, u64, u64, u64, u64);

/// A16c, the game's main loop (the loop at the end of the app's run 0x01d169b0, mid hook at its top 0x01d1828c, r12 = the app, r13 = the TCB): while not
/// quitting or a restart is pending, per frame: objects gathered, marked and updated; the world step under the object lock; frame events; restart end;
/// the app's pending callbacks; the frame's update (app slot + 0xc0) and render submission (+ 0xb8); the two frame records flipped and their targets
/// reset; end of frame (+ 0x80). Then the engine's shutdown path 0x01d17b61. Mid hook "frame_main_loop".
u64 PS4_SYSV_ABI MainLoop(GuestHooks::MidContext* c);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeFrame
