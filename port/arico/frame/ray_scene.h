// SPDX-License-Identifier: GPL-2.0-or-later
// Ray tracing's places in the frame: what the game knows at that moment about the camera and the light, handed to the passes (device/ray_lighting.h)
#pragma once

#include "base/types.h"

namespace Core::Frame {

/// Behind the game's own sun shadow mask. `rd`: the RenderDevice; `view`: the RenderView; `mask`: the mask's TargetSet; `depth_view`: the depth as shaders read it;
/// `again`: the second time in this picture
void RaySunShadow(u64 rd, u64 view, u64 mask, u64 depth_view, bool again);
/// Right after the game finished its corner shading, before that is blended over the picture. `targets`: a target set as large as the screen
void RayCornerShade(u64 view, u64 targets, u64 depth_view, u64 shade_view);

/// Behind the game's own lamp lighting. `lights`: the lit picture's TargetSet; `mask`: that of the shadows; `depth_view`, `surface_view`: the depth and the surface colours as shaders read them
void RayLampLight(u64 rd, u64 view, u64 lights, u64 mask, u64 depth_view, u64 surface_view);
/// After RayLampLight, with the same: light that comes by way of other surfaces
void RayBounceLight(u64 view, u64 lights, u64 depth_view, u64 surface_view);
/// The game's surface pictures, for an antialiasing that cleans the traced light
void RayGuides(u64 view, u64 lights, u64 depth_view, u64 normal_view, u64 surface_view, u64 matter_view);

} // namespace Core::Frame
