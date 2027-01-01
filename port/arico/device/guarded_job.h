// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Core::Device {

/// Runs `job(argument)` on a thread of ours that reads the game's objects: a fault inside it (an object that is gone) ends the job instead of the program. False when it faulted.
bool RunGuardedJob(void (*job)(void*), void* argument);

} // namespace Core::Device
