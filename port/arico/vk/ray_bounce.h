// SPDX-License-Identifier: GPL-2.0-or-later
// Makes a calm picture of the bounced light a few rays found and of how open each place is: smoothed over the last pictures (ray_bounce_smooth.comp), then blurred along the surfaces in rounds that
// reach further each time (ray_bounce_blur.comp). Everything is half as wide and half as high as the screen: bounced light has no sharp edges.
#pragma once

#include <array>

#include "arico/device/ray_lighting.h"
#include "arico/vk/ray_smooth.h"
#include "arico/vk/ray_tools.h"

namespace Core::Vk {

class RayBounce {
public:
    /// Makes the pictures for this camera and fills in the camera's part of `frame`, the previous picture's camera included. Once per picture
    [[nodiscard]] bool Start(const Device::RayCamera& camera, RayFrame& frame);
    /// First in the job: a picture made this time has no contents and no layout yet
    void Open(vk::CommandBuffer cmd) const;
    /// In the job, after the rays filled in Found()
    void Record(vk::CommandBuffer cmd, vk::ImageView depth, const vk::DescriptorBufferInfo& numbers) const;
    void DropAll();

    /// Light; alpha: 0 nothing known, -1 light only, more: how open the place is, up to 1. The result too
    [[nodiscard]] vk::ImageView Found() const { return found.view; }
    [[nodiscard]] vk::ImageView Result() const { return blurred[1].view; }
    /// Metres from the eye, and the pictures the result was made of
    [[nodiscard]] vk::ImageView Made() const { return made[number & 1].view; }
    [[nodiscard]] u32 Width() const { return found.width; }
    [[nodiscard]] u32 Height() const { return found.height; }

private:
    RayTools::Picture found;
    std::array<RayTools::Picture, 2> kept, made, blurred; ///< light; metres from the eye and the pictures it was made of; light
    Device::RayCamera last;
    u32 number{};
    bool fresh{true}; ///< the pictures were made just now
};

} // namespace Core::Vk
