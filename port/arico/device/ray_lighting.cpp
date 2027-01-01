// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/ray_lighting.h"

namespace Core::Device {
namespace {
RayLighting nobody;
}
namespace Detail {
RayLighting* ray_lighting = &nobody;
}

void SetRayLighting(RayLighting* lighting) {
    Detail::ray_lighting = lighting != nullptr ? lighting : &nobody;
}

} // namespace Core::Device
