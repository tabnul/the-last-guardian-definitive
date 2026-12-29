// SPDX-License-Identifier: GPL-2.0-or-later
// The stream of recorded work as the object the game's frame calls (arico/device/frame_stream.h). RegisterRenderFeatures (app/tlggpu.cpp) hands it out.
#pragma once

namespace Core::Device {
struct FrameStream;
}

namespace Core::Vk {

[[nodiscard]] Device::FrameStream& StreamForFrame();

} // namespace Core::Vk
