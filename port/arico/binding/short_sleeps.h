// SPDX-License-Identifier: GPL-2.0-or-later
// The places of the game program that sleep for a short time on a timer.

#pragma once

#include <array>

#include "base/types.h"

namespace Core::Binding::At {

/// 1,647 calls of the game set the short timer. At 1,617 of them the game tries for a spin lock again and again and sleeps 100 us between two tries. These are the other 30: where
/// their calls return to, in order.
inline constexpr std::array<u64, 30> AfterSleepsWithoutALock{
    0x01230a56, // reading the saved data at the start: until it is free
    0x0125324e, // three tasks of a step that can be told to wait a number of milliseconds
    0x01255de0,
    0x012569ca,
    0x0125e250, // a bird's head: until its jobs are done
    0x01c9c676, // a resource that is wanted now: until it is loaded
    0x01dd3fd9, // the restart of the program: until the saved data is closed
    0x01dd40ff,
    0x01e11acf, // the culling of the views: until its jobs are done
    0x01e1f8fa, // a resource somebody else is loading: until it is there
    0x01e204ed, // writing the saved data: until it is free
    0x01e45e33, // a new group of jobs: until one is free
    0x01e46393, // a new job: until one is free
    0x01e46673, // the end of a task object: until nobody runs it
    0x01e46f33,
    0x01e49174, // the end of the job system
    0x01e49273,
    0x01e49a14,
    0x01e4a240, // the run of the task graph: until a task has ended
    0x01e4a7aa, // the start of a task: until its last run has ended
    0x01e4c4ba, // a worker without work
    0x01e6e934, // the volumes of the world: until their jobs are done
    0x01e6ea24,
    0x01f7f874, // the loader's thread without work
    0x01f9deab, // the start and the end of the sound
    0x01f9e12c,
    0x01fa4d5a,
    0x01fa4e45,
    0x01fa4f35,
    0x01fa6382, // the release of a sound
};

} // namespace Core::Binding::At
