// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/ray_smooth.h"

#include <vector>

#include "arico/vk/shaders/ray_blur_comp.h"
#include "arico/vk/shaders/ray_smooth_comp.h"

namespace Core::Vk {
namespace {

using namespace RayTools;
using enum vk::DescriptorType;

struct BlurNumbers {
    std::array<s32, 2> way;
    float widest;
};

[[nodiscard]] const Pass& SmoothPass() {
    static constexpr std::array Bindings{eUniformBuffer, eSampledImage, eSampledImage, eSampledImage, eStorageImage};
    static const Pass made = MakePass(std::span<const u32>{RAY_SMOOTH_COMP}, Bindings, sizeof(float), "smoothing");
    return made;
}

[[nodiscard]] const Pass& BlurPass() {
    static constexpr std::array Bindings{eUniformBuffer, eSampledImage, eSampledImage, eSampledImage, eStorageImage};
    static const Pass made = MakePass(std::span<const u32>{RAY_BLUR_COMP}, Bindings, sizeof(BlurNumbers), "blur");
    return made;
}

void NextPass(vk::CommandBuffer cmd) {
    Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite, vk::PipelineStageFlagBits2::eComputeShader,
            vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageWrite);
}

} // namespace

void FillCamera(const Device::RayCamera& now, const Device::RayCamera& last, bool fresh, u32 number, RayFrame& frame) {
    frame.to_place = now.to_place, frame.to_screen = now.to_screen, frame.old_to_screen = last.to_screen;
    frame.jitter = now.jitter, frame.old_jitter = last.jitter, frame.size = now.size;
    frame.number = number;
    float square = 0;
    for (u32 i = 0; i < 3; ++i) {
        frame.old_move[i] = now.eye[i] - last.eye[i];
        square += frame.old_move[i] * frame.old_move[i];
    }
    frame.has_old = !fresh && square < 25.0f ? 1.0f : 0.0f; // a jump of metres is another place, not a movement
}

void FirstUse(vk::CommandBuffer cmd, std::span<const vk::Image> images) {
    std::vector<vk::ImageMemoryBarrier2> first;
    for (const vk::Image image : images) {
        first.push_back({.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = image,
                         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
    }
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(first.size()), .pImageMemoryBarriers = first.data()});
}

bool RaySmooth::Start(const Device::RayCamera& camera, RayFrame& frame) {
    const u32 width = camera.size[0], height = camera.size[1];
    bool made = false;
    if (!SmoothPass().pipeline || !BlurPass().pipeline || !Fit(found, (width + 1) / 2, height, vk::Format::eR16G16Sfloat, &made)) {
        return false;
    }
    for (u32 i = 0; i < 2; ++i) {
        if (!Fit(kept[i], width, height, vk::Format::eR16G16B16A16Sfloat, &made) || !Fit(blurred[i], width, height, vk::Format::eR16G16Sfloat, &made)) {
            return false;
        }
    }
    fresh = made;
    FillCamera(camera, last, fresh, ++number, frame);
    last = camera;
    return true;
}

void RaySmooth::Open(vk::CommandBuffer cmd) const {
    if (fresh) {
        FirstUse(cmd, std::array{found.image, kept[0].image, kept[1].image, blurred[0].image, blurred[1].image});
    }
}

void RaySmooth::Record(vk::CommandBuffer cmd, vk::ImageView depth, const vk::DescriptorBufferInfo& numbers, const Wish& wish) const {
    const Picture &now = kept[number & 1], &before = kept[(number + 1) & 1];
    const u32 across = (now.width + 7) / 8, down = (now.height + 7) / 8;
    NextPass(cmd);
    Run(cmd, SmoothPass(), {{numbers}, {depth}, {found.view}, {before.view}, {now.view}}, &wish.pictures, across, down);
    NextPass(cmd);
    BlurNumbers blur{.way = {1, 0}, .widest = wish.widest};
    Run(cmd, BlurPass(), {{numbers}, {depth}, {now.view}, {now.view}, {blurred[0].view}}, &blur, across, down);
    NextPass(cmd);
    blur.way = {0, 1};
    Run(cmd, BlurPass(), {{numbers}, {depth}, {now.view}, {blurred[0].view}, {blurred[1].view}}, &blur, across, down);
    NextPass(cmd);
}

void RaySmooth::DropAll() {
    Drop(found);
    for (u32 i = 0; i < 2; ++i) {
        Drop(kept[i]), Drop(blurred[i]);
    }
}

} // namespace Core::Vk
