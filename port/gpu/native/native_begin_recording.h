// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A8b (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the render device's BeginRecording (ghidra 0x01c49540,
// `RenderDev_vfn18_BeginRecording`) done by our code in stages (mid hooks), like RenderScene in A6b. TLG_LEGACY_ENGINE_BEGIN_RECORDING=1 gives it back to the engine.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeBeginRecording {

/// B1, the start of the first call of the frame: the pending direct dispatches on the async context and the skinning compute (pass 1). Mid hook at 0x01c49584,
/// continues at 0x01c496bf.
u64 PS4_SYSV_ABI FrameStart(GuestHooks::MidContext* context);

/// B2, the ray-cast readback group (FrameData + 0x31e30): one compute dispatch per mesh against the frame's rays, the hit counter and hit buffer copied for the
/// CPU. Mid hook at 0x01c496bf, continues at 0x01c4a211.
u64 PS4_SYSV_ABI RayGroup(GuestHooks::MidContext* context);

/// B3, the AABB readback group (FrameData + 0x31e60): boxes against each mesh (skinned meshes with their current and previous vertices), the hit counter and
/// buffer copied for the CPU. Mid hook at 0x01c4a211, continues at 0x01c4add8.
u64 PS4_SYSV_ABI BoxGroup(GuestHooks::MidContext* context);

/// B4, readback group C (FrameData + 0x31e48): the entries' items packed into the async buffer, a pass over each entry's skinned mesh, then per mesh the kind-1 /
/// kind-2 tests, the item buffer and three counters copied for the CPU. Mid hook at 0x01c4add8 (also the B3 verify end), continues at 0x01c4c2f8.
u64 PS4_SYSV_ABI ItemGroup(GuestHooks::MidContext* context);

/// B5, the end: the device's label word taken from its 2048-slot pool when it has none (render device + 0x2c0), the async compute queue submitted, the
/// "recording began" flag set. Mid hook at 0x01c4c2f8, continues at the epilogue (0x01c4c415).
u64 PS4_SYSV_ABI Finish(GuestHooks::MidContext* context);

/// Verify mode (TLG_VKB_BR_VERIFY=b3): the engine's AABB dispatch site (0x01c4a9c9) and the group's end (0x01c4add8, our dispatch list from the same state).
u64 PS4_SYSV_ABI BoxProbe(GuestHooks::MidContext* context);
u64 PS4_SYSV_ABI BoxVerifyEnd(GuestHooks::MidContext* context);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeBeginRecording
