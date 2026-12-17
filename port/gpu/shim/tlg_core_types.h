// SPDX-License-Identifier: GPL-2.0-or-later
// tlg (issue #169): on CPUs with fast and slow cores (Intel 12th gen and later: performance and
// efficiency cores), how much of the time our busy threads run on the fast ones. The threads
// note their own core now and then (Sample); the stats window prints one line with the shares
// and how busy each kind of core was system-wide. Nothing is printed on CPUs with one core type.

#pragma once

#include <string>

namespace TlgCoreTypes {

enum Role : unsigned {
    GpuThread,  // shadPS4:GpuCommandProcessor, per draw
    Recorder,   // tlg:VkRecorder, per command chunk
    DrawPrep,   // tlg:DrawScan / tlg:DrawPrepN, per prepared draw
    GameThread, // the game's threads, at GPU-tracked memory write faults
    RoleCount,
};

/// Notes the calling thread's core type (one call in 8 per thread asks the CPU; the rest only
/// count). Cheap enough for per-draw paths; does nothing on CPUs with one core type.
void Sample(Role role);

/// The stats window lines without the final newline ("CPU core types: ..."), or empty on CPUs
/// with one core type. Resets the counters. The first call also gives the CPU layout line.
/// Called from the stats window only (one thread).
std::string TakeWindowLine();

} // namespace TlgCoreTypes
