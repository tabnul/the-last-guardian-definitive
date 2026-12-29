// SPDX-License-Identifier: GPL-2.0-or-later
// The camera manager, its after-animation
// step, Ai2PhysicsTick, Ai2PlayerEntityBridgeTick and the Sensor* tasks done by our code (call hooks, native_camera.cpp).
//
// Verify (ours against the engine's function, same state): TLG_VKB_CAMERA_VERIFY=manager,after,physics,bridge,sensors (or all). The engine runs; for the
// camera manager and its after step ours then runs dry on a copy of the camera object taken before the engine's run (external objects as they were before
// the run, every external write logged, the engine helpers' own effects replayed) and the copy and the log are compared with what the engine left; for
// the dispatch tasks the objects ours would call are compared with the ones the engine called (mid hooks at the engine's call sites).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeCamera {

/// CameraManager's run (the camera manager task, rdi = the manager *(Game) + 0x40).
u64 PS4_SYSV_ABI Manager(u64 cam, u64, u64, u64, u64, u64, u64, u64);
/// CameraManagerAfterAnimeTick's body (from its task).
u64 PS4_SYSV_ABI AfterAnime(u64 cam, u64, u64, u64, u64, u64, u64, u64);
/// Ai2PhysicsTick, Ai2PlayerEntityBridgeTick.
u64 PS4_SYSV_ABI Ai2Physics(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI Ai2Bridge(u64, u64, u64, u64, u64, u64, u64, u64);
/// SensorPrepareTick, SensorPrePhysicsTick's body, SensorPostPhysicsTick, DelaySensorPostPhysicsTick.
u64 PS4_SYSV_ABI SensorPrepare(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI SensorPrePhysics(u64 set, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI SensorPost(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI SensorDelayPost(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeCamera
