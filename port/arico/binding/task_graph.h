// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the task graph of a frame. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "arico/binding/game_array.h"
#include "base/types.h"

namespace Core::Binding {

/// one task of the frame
struct TaskNode {
    u64 functions; ///< TaskNodeFunctions
    u8 unused_008[0x4];
    u32 name; ///< id in the name table
    u8 unused_010[0x10];
    u8 dependency_bits; ///< bit 0: staged_dependencies changed since they were last taken over
    u8 unused_021[0x3];
    u32 ran_well;
    GameArray staged_dependencies; ///< TaskNode addresses, taken over at the next graph run
    GameArray dependencies; ///< TaskNode addresses
    u64 completion; ///< start of the part that counts what the task waits for; handed to the engine when something is done
    u8 unused_060[0x18];
    s32 pending_jobs; ///< 0 = all of them are done
    u8 unused_07c[0x4];
    u32 state; ///< TaskEndsWithOne: done as soon as one job is left; TaskDone
    u32 flags; ///< with bit 1 or 2 set the node does not go to the done list
    u64 body_wait_word; ///< address of the sync word the job of the task's body waits for
    u64 next; ///< TaskNode address, on the list it is in
};
inline constexpr u32 TaskEndsWithOne = 3;
inline constexpr u32 TaskDone = 4;
static_assert(offsetof(TaskNode, name) == 0xc);
static_assert(offsetof(TaskNode, dependency_bits) == 0x20);
static_assert(offsetof(TaskNode, ran_well) == 0x24);
static_assert(offsetof(TaskNode, staged_dependencies) == 0x28);
static_assert(offsetof(TaskNode, dependencies) == 0x40);
static_assert(offsetof(TaskNode, completion) == 0x58);
static_assert(offsetof(TaskNode, pending_jobs) == 0x78);
static_assert(offsetof(TaskNode, state) == 0x80);
static_assert(offsetof(TaskNode, flags) == 0x84);
static_assert(offsetof(TaskNode, body_wait_word) == 0x88);
static_assert(offsetof(TaskNode, next) == 0x90);

/// the functions of a TaskNode
struct TaskNodeFunctions {
    u8 unused_000[0x30];
    u64 run; ///< (node, a, b): 0 = it failed; a and b are the two flags the graph is run with
};
static_assert(offsetof(TaskNodeFunctions, run) == 0x30);

/// a list of TaskNode: address of the first and of the last one
struct TaskList {
    u64 first;
    u64 last;
};

/// starts the tasks of a frame, on a thread of its own
struct TaskGraph {
    u64 functions; ///< TaskGraphFunctions
    u8 unused_008[0x20];
    GameArray nodes; ///< TaskNode addresses
    u8 unused_040[0x18];
    TaskList waiting; ///< nodes that wait for others
    TaskList ready; ///< nodes that can run
    TaskList done;
    u8 unused_088[0xa8];
    GameArray owned_entries; ///< addresses of TaskGraphEntry, looked through when a run is over
};
static_assert(offsetof(TaskGraph, nodes) == 0x28);
static_assert(offsetof(TaskGraph, waiting) == 0x58);
static_assert(offsetof(TaskGraph, ready) == 0x68);
static_assert(offsetof(TaskGraph, done) == 0x78);
static_assert(offsetof(TaskGraph, owned_entries) == 0x130);

/// an entry of TaskGraph::owned_entries
struct TaskGraphEntry {
    u8 unused_000[0x18];
    u32 to_delete; ///< not 0: taken off the list and deleted
};
static_assert(offsetof(TaskGraphEntry, to_delete) == 0x18);

/// the functions of the TaskGraph
struct TaskGraphFunctions {
    u8 unused_000[0x78];
    u64 poll_waiting; ///< (graph), when nothing is ready and nodes still wait
    u64 take_done; ///< (graph): one node off the list of done nodes
};
static_assert(offsetof(TaskGraphFunctions, poll_waiting) == 0x78);
static_assert(offsetof(TaskGraphFunctions, take_done) == 0x80);

} // namespace Core::Binding
