// SPDX-License-Identifier: GPL-2.0-or-later
// Reflex and the antialiasing as the objects the game's frame calls (arico/device/frame_features.h). RegisterRenderFeatures (app/tlggpu.cpp) hands them out.
#pragma once

namespace Core::Device {
struct FrameMarkers;
struct FrameRules;
}

namespace Core::Output {

[[nodiscard]] Device::FrameMarkers& ReflexMarkers();
/// The camera for frame generation and FSR, the frame a pass worker draws for, and the motion blur under frame generation
[[nodiscard]] Device::FrameRules& AntialiasingFrameRules();

} // namespace Core::Output
