// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "base/types.h"

/// What a draw or a dispatch leaves in the game's objects.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindTrackingHandler(const std::string& name);

struct ContextState {
    u64 ctx{};
    u64 target_pointers{}; ///< the views whose bind side effects were applied
};
/// What is known of the graphics context `ctx` on this thread.
ContextState& ContextStateOf(u64 ctx);
/// A value over the bound target views: another value, other targets.
u64 TargetPointers(u64 ctx);
void ApplyTargetSideEffects(u64 ctx);
void PrepareDrawSideEffects(u64 ctx);
void ExecSideEffects(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3);
void ComputeSideEffects(u64 ctx);

} // namespace Core::NativeDraw
