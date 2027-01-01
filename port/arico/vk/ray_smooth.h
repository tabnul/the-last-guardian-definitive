// SPDX-License-Identifier: GPL-2.0-or-later
// Makes a calm picture of what a few rays per pixel found: smoothed over the last pictures (ray_smooth.comp), then blurred as wide as the soft edge is (ray_blur.comp).
// Every light that is traced has one of its own.
#pragma once

#include <array>
#include <span>

#include "arico/device/ray_lighting.h"
#include "arico/vk/ray_tools.h"

namespace Core::Vk {

/// The block of ray_common.glsl, in its order
struct RayFrame {
    std::array<float, 16> to_place{}, old_to_screen{};
    std::array<float, 3> to_sun{};
    float length{};
    std::array<float, 3> move{};
    float offset{};
    std::array<float, 3> old_move{};
    float has_old{};
    std::array<float, 2> jitter{}, old_jitter{};
    std::array<u32, 2> size{};
    u32 number{}, flags{};
    float dark{}, soft{}, fade{}, spare{};
    std::array<float, 16> to_screen{};
};
static_assert(sizeof(RayFrame) == 288);

/// The camera's part of the block, the previous picture's camera included. `fresh`: nothing was kept from it
void FillCamera(const Device::RayCamera& now, const Device::RayCamera& last, bool fresh, u32 number, RayFrame& frame);
/// Pictures made just now, before anything is written to them
void FirstUse(vk::CommandBuffer cmd, std::span<const vk::Image> images);

class RaySmooth {
public:
    /// How a kind of light wants it
    struct Wish {
        float pictures{12}; ///< smoothed over at most this many
        float widest{12};   ///< pixels to each side the blur reaches
    };

    /// Makes the pictures for this camera and fills in the camera's part of `frame`, the previous picture's camera included. Once per picture
    [[nodiscard]] bool Start(const Device::RayCamera& camera, RayFrame& frame);
    /// First in the job: a picture made this time has no contents and no layout yet
    void Open(vk::CommandBuffer cmd) const;
    /// In the job, after the rays filled in Found()
    void Record(vk::CommandBuffer cmd, vk::ImageView depth, const vk::DescriptorBufferInfo& numbers, const Wish& wish) const;
    void DropAll();

    /// Half as wide as the picture: share (-1: not known), metres to what is in the way
    [[nodiscard]] vk::ImageView Found() const { return found.view; }
    /// The answer: share, metres from the eye
    [[nodiscard]] vk::ImageView Result() const { return blurred[1].view; }
    [[nodiscard]] bool Has() const { return static_cast<bool>(blurred[1].image); }

private:
    RayTools::Picture found;
    std::array<RayTools::Picture, 2> kept, blurred;
    Device::RayCamera last;
    u32 number{};
    bool fresh{true}; ///< the pictures were made just now
};

} // namespace Core::Vk
