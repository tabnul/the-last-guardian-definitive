// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A15, the delayed post-physics tasks (2026-11-30): DelayPostPhysicsComputeGather 0x01254880, DelayPostPhysicsComputeFrame
// 0x01255570, DelayPostPhysicsCollectComputeResults 0x012558a0, DelayAnimPostPhysicsTick 0x01255c50, DelayProxyPostPhysicsTick 0x01256850,
// all on the delayed post-physics block (*(0x06832568) + 0x98). TLG_LEGACY_PHYSICS=1 or TLG_PHYSICS_OFF=delay gives all five back to the engine;
// TLG_PHYSICS_OFF=delay_gather,delay_frame,delay_collect,delay_anim,delay_proxy per task; TLG_PHYSICS_VERIFY=delay_gather runs the engine's
// gather and checks its three lock lists against our prediction.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativePhysicsDelay {

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativePhysicsDelay
