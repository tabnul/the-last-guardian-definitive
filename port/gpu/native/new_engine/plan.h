// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's plan (see engine.h): the tasks of one step and which waits for which.
//
// The game's task objects stay: their run function, their counters and states (the game's code looks at them), their flags. What is ours is the order between them (plan_table.inc: 120 tasks
// and the orders reading found to be needed) and how it goes on: each task counts how many it still waits for; the thread that ends the last of these starts it. Nobody goes through lists.
// A task that is not in our table keeps the inputs the game gave it. Outside normal play the game's inputs count for all.

#pragma once

#include <string>

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Plan {

/// A step begins (main thread): the plan made or made again when the game's tasks changed, every task announced, those that wait for nothing started
void Begin(u64 system);
/// The game runs the next step itself (start-up, a change of scene): not before every task of our last one has ended. Its own run never meets one that still goes on: a start froze at a change of
/// scene once in twelve (27 December 2026, laptop), all threads asleep, the jobs that wait for the card's answer aside
void HandOver(u64 system);
/// Everything that belongs to the step is over
[[nodiscard]] bool Over();
/// The step is over (main thread)
void End(u64 system);
/// A job of `task` has run (any thread, after the game's counting down): the tasks behind it start when it was the last one
void JobEnded(u64 task);
/// How urgent the jobs of `task` are (Workers::Levels)
[[nodiscard]] u32 LevelOf(u64 task);

[[nodiscard]] nlohmann::json Report();
/// A piece inside a task ran from `from` to now (engine.h: Piece)
[[nodiscard]] u64 PieceNow();
void NotePiece(const char* what, u64 object, u32 stage, u32 flags, u64 from);
/// The tasks of the last step: when each started, how long until its last job was over
[[nodiscard]] nlohmann::json LastStep();
/// Every task with something open, whoever runs the step (for a hang)
[[nodiscard]] nlohmann::json OpenTasks();
/// For the log when a step hangs: which tasks are started and not over, which wait
[[nodiscard]] std::string WhatIsOpen();

} // namespace Core::NewEngine::Plan
