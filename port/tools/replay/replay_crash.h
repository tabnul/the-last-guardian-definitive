// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"

/// A crash of the replay ends with a message that says where in the trace it was, and with exit code 1 like every other error
namespace Core::Replay::Crash {

/// From here on; once, on the main thread
void Catch();
/// What is being played now. `name`: of the block, or of the call; it has to stay alive. `call`: the number of the call, counted from 1, 0: not a call.
void At(u64 block, const char* name, u64 call);
/// What is done outside of the blocks
void At(const char* what);

} // namespace Core::Replay::Crash
