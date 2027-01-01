// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <vector>
#include "base/types.h"

/// The memory of the scene constants, a new block for each rewrite.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindSlotRingHandler(const std::string& name);

/// Runs `body(ctx)`, which writes the scene constants of `frame`, with the slots on new blocks.
void SlotRingAround(u64 frame, void (*body)(void*), void* ctx);
/// The new blocks of slots `first` to `upto` - 1, after they were written (any thread).
void SlotRingRange(u64 frame, u32 first, u32 upto);
/// Every matrix the scene slot writer is called with goes to `log` until the next call (null: off).
void SetMatrixCallLog(std::vector<std::array<u64, 6>>* log);

} // namespace Core::NativeDraw
