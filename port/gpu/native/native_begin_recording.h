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

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeBeginRecording
