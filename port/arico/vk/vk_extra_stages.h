// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Small shader stages the renderer adds itself: the game has none for them, because its graphics card did that work without a shader.

#include <span>
#include <vector>

#include "base/types.h"

namespace Core::Vkb::ExtraStages {

/// A rectangle is drawn from three corners and a quad from four. Vulkan has neither: both are one patch, which the card cuts into two triangles.
/// `locations` are the varyings the pixel stage reads (vec4 each).
/// The control stage of a rectangle works out the fourth corner; the one of a quad puts the four corners in the order of the rows of a square.
std::vector<u32> RectangleControl(std::span<const u32> locations);
std::vector<u32> QuadControl(std::span<const u32> locations);
/// The evaluation stage of both: every corner of the square takes the values of its control point
std::vector<u32> CornerEvaluation(std::span<const u32> locations);

/// One clip distance that the vertex stage writes into a varying
struct ClipDistance {
    u32 location;
    u32 element;
};
/// A pixel stage without colour that drops the pixels with a negative clip distance (a card without clip distances, a draw without a pixel stage)
std::vector<u32> ClipPixels(std::span<const ClipDistance> distances);

} // namespace Core::Vkb::ExtraStages
