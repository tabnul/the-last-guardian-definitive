// SPDX-License-Identifier: GPL-2.0-or-later
// The delayed post-physics tasks: DelayPostPhysicsComputeGather, DelayPostPhysicsComputeFrame
// DelayPostPhysicsCollectComputeResults, DelayAnimPostPhysicsTick, DelayProxyPostPhysicsTick,
// all on the delayed post-physics block (*(Game) + 0x98).
// TLG_PHYSICS_VERIFY=delay_gather runs the engine's
// gather and checks its three lock lists against our prediction.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativePhysicsDelay {

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativePhysicsDelay
