// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A14 rest part 2 (2026-11-30, documents/tlg/native plan/engine/engine-ownership-plan.md): the camera manager, its after-animation
// step, Ai2PhysicsTick, Ai2PlayerEntityBridgeTick and the Sensor* tasks done by our code (call hooks, native_camera.cpp).
//
// Off: TLG_LEGACY_ENGINE_AI=1 (all of A14) or TLG_LEGACY_ENGINE_CAMERA=1 (this part), or per part TLG_CAMERA_OFF=manager,after,physics,bridge,sensors.
// Verify (ours against the engine's function, same state): TLG_VKB_CAMERA_VERIFY=manager,after,physics,bridge,sensors (or all). The engine runs; for the
// camera manager and its after step ours then runs dry on a copy of the camera object taken before the engine's run (external objects as they were before
// the run, every external write logged, the engine helpers' own effects replayed) and the copy and the log are compared with what the engine left; for
// the dispatch tasks the objects ours would call are compared with the ones the engine called (mid hooks at the engine's call sites).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeCamera {

/// CameraManager's run (ghidra 0x01679e70; the camera manager task, rdi = the manager *(0x06832568) + 0x40).
u64 PS4_SYSV_ABI Manager(u64 cam, u64, u64, u64, u64, u64, u64, u64);
/// CameraManagerAfterAnimeTick's body (ghidra 0x01697800, from the task 0x0125cdd0).
u64 PS4_SYSV_ABI AfterAnime(u64 cam, u64, u64, u64, u64, u64, u64, u64);
/// Ai2PhysicsTick (0x01247b80), Ai2PlayerEntityBridgeTick (0x01247de0).
u64 PS4_SYSV_ABI Ai2Physics(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI Ai2Bridge(u64, u64, u64, u64, u64, u64, u64, u64);
/// SensorPrepareTick (0x01246850), SensorPrePhysicsTick's body (0x0184fc30), SensorPostPhysicsTick (0x01246c60), DelaySensorPostPhysicsTick (0x01256c30).
u64 PS4_SYSV_ABI SensorPrepare(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI SensorPrePhysics(u64 set, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI SensorPost(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI SensorDelayPost(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeCamera
