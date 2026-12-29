// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

/// CPU port of the game's ray against triangle compute shader (program hash 0xe15f3156, 112 byte hit records), the first target of "compute the readback on the CPU"
///. The GPU shader tests every triangle of a mesh against up to 128 rays and appends a hit record with an atomic
/// counter; the game's worker reads the records and the counter one frame later through a staging copy. The port does the same work from the same guest
/// memory, so the answer no longer has to come back from the GPU.
///
/// Step 1 (this file): SHADOW only, switch `TLG_RAYCAST_SHADOW=1`, default off. The GPU dispatch still runs. The CPU result of every dispatch is kept; when the engine's
/// copy of the output buffer is executed the list of the frame is closed, and when the game's worker has read the landed staging copy the two are compared (the records as
/// a set, keyed by ray and triangle; floats within a few ulp because the GPU's inverse square root is not bit exact). Counters on the debug server endpoint /raycast.
namespace Core::NativeRaycast {

/// True when `TLG_RAYCAST_SHADOW=1`.
[[nodiscard]] bool ShadowOn() noexcept;

/// Game worker thread, after its read function returned (the landed staging data is there): compares the landed counter and list with the closed lists.
void CompareAfterRead();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeRaycast
