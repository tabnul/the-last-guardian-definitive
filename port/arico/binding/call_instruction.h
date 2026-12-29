// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// A call instruction in the game's code, as our own code reads one to see where it goes.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a call instruction of the game's code (x86-64): one operation byte and the distance from the end of the instruction to the function
struct CallInstruction {
    static constexpr u8 Operation = 0xe8;
    static constexpr u64 DistanceAt = 1; ///< the distance is an s32 right behind the operation byte
    static constexpr u64 Size = 5;
};

} // namespace Core::Binding
