// SPDX-License-Identifier: GPL-2.0-or-later
// The render device's BeginRecording
// done by our code in stages (mid hooks), like RenderScene in A6b.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeBeginRecording {

/// B1, the start of the first call of the frame: the pending direct dispatches on the async context and the skinning compute (pass 1). Mid hook,
/// continues at FrameStartEnd.
u64 PS4_SYSV_ABI FrameStart(GuestHooks::MidContext* context);

/// B2, the ray-cast readback group (FrameData + 0x31e30): one compute dispatch per mesh against the frame's rays, the hit counter and hit buffer copied for the
/// CPU. Mid hook at FrameStartEnd, continues at RayGroupEnd.
u64 PS4_SYSV_ABI RayGroup(GuestHooks::MidContext* context);

/// B3, the AABB readback group (FrameData + 0x31e60): boxes against each mesh (skinned meshes with their current and previous vertices), the hit counter and
/// buffer copied for the CPU. Mid hook at RayGroupEnd, continues at BoxEntryDispatchesEnd.
u64 PS4_SYSV_ABI BoxGroup(GuestHooks::MidContext* context);

/// B4, readback group C (FrameData + 0x31e48): the entries' items packed into the async buffer, a pass over each entry's skinned mesh, then per mesh the kind-1 /
/// kind-2 tests, the item buffer and three counters copied for the CPU. Mid hook at BoxEntryDispatchesEnd (also the B3 verify end), continues at ItemGroupEnd.
u64 PS4_SYSV_ABI ItemGroup(GuestHooks::MidContext* context);

/// B5, the end: the device's label word taken from its 2048-slot pool when it has none (render device + 0x2c0), the async compute queue submitted, the
/// "recording began" flag set. Mid hook at ItemGroupEnd, continues at the epilogue (FinishEnd).
u64 PS4_SYSV_ABI Finish(GuestHooks::MidContext* context);

/// Verify mode (TLG_VKB_BR_VERIFY=b3): the engine's AABB dispatch site and the group's end (BoxEntryDispatchesEnd, our dispatch list from the same state).
u64 PS4_SYSV_ABI BoxProbe(GuestHooks::MidContext* context);
u64 PS4_SYSV_ABI BoxVerifyEnd(GuestHooks::MidContext* context);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeBeginRecording
