// SPDX-License-Identifier: GPL-2.0-or-later
// Ray tracing on the card: keeps the trees of the scene's shapes and records the passes that shoot rays at them. What takes part is decided in ray_cache.h.
#pragma once

#include <vector>

#include "arico/device/ray_lighting.h"
#include "arico/device/scene_objects.h"
#include "arico/vk/ray_lamps.h"

namespace Core::Vk::RayRecorder {

/// Both are for the render thread, and one object behind the scenes: the list of a frame is used by the passes of that frame
[[nodiscard]] Device::SceneReader& Objects();
[[nodiscard]] Device::RayLighting& Lighting();
/// The lamps that take part in the last picture, for the menu. From any thread
[[nodiscard]] std::vector<RayLamps::SeenLamp> SeenLamps();

} // namespace Core::Vk::RayRecorder
