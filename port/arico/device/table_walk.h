// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The small machine code functions that copy a shader's resource tables out of the game's memory into one flat list of words. The shader
// tool makes them (tools/shader-build), the shader store keeps their bytes, and the game runs them once per draw that needs its tables.

#include <span>
#include <vector>

#include "base/types.h"

namespace Core::Program::TableWalk {

/// Reads the tables behind the stage's user data and writes the flat list (both as 32-bit words)
using Function = void PS4_SYSV_ABI (*)(const u32* user_data, u32* flat);

/// A copy of the code that can be run, for the rest of the session. Null when there is no room or no code.
Function Keep(std::span<const u8> code);

/// The code as it was handed to Keep: a read that failed changes the running copy (OnFault), so the store and the tool take these bytes.
/// Empty for a function that Keep did not make.
std::vector<u8> CodeOf(Function function);

/// A table that is not there makes its read fail. True when the failed instruction is one of ours: it is changed, in place and for good, to
/// give zero, and the thread can go on at the same instruction. `context` is what the system handed the fault handler.
bool OnFault(void* context, void* fault_address);

/// How many bytes the reading instruction at `at` has, and the instruction that gives zero instead (0: not one a walk can fail in)
u32 ZeroInstead(const u8* at, u8 (&zero)[8]);

} // namespace Core::Program::TableWalk
