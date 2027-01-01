// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/ray_bounce.h"

#include <span>

#include "arico/vk/shaders/ray_bounce_blur_comp.h"
#include "arico/vk/shaders/ray_bounce_smooth_comp.h"

namespace Core::Vk {
namespace {

using namespace RayTools;
using enum vk::DescriptorType;

constexpr float Pictures = 48; // smoothed over at most this many

[[nodiscard]] const Pass& SmoothPass() {
    static constexpr std::array Bindings{eUniformBuffer, eSampledImage, eSampledImage, eSampledImage, eSampledImage, eStorageImage, eStorageImage};
    static const Pass pass = MakePass(std::span<const u32>{RAY_BOUNCE_SMOOTH_COMP}, Bindings, sizeof(float), "bounced light, smoothing");
    return pass;
}

[[nodiscard]] const Pass& BlurPass() {
    static constexpr std::array Bindings{eUniformBuffer, eSampledImage, eSampledImage, eStorageImage};
    static const Pass pass = MakePass(std::span<const u32>{RAY_BOUNCE_BLUR_COMP}, Bindings, sizeof(s32), "bounced light, blur");
    return pass;
}

void NextPass(vk::CommandBuffer cmd) {
    Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite, vk::PipelineStageFlagBits2::eComputeShader,
            vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageWrite);
}

} // namespace

bool RayBounce::Start(const Device::RayCamera& camera, RayFrame& frame) {
    const u32 width = (camera.size[0] + 1) / 2, height = (camera.size[1] + 1) / 2;
    bool changed = false;
    if (!SmoothPass().pipeline || !BlurPass().pipeline || !Fit(found, width, height, vk::Format::eR16G16B16A16Sfloat, &changed)) {
        return false;
    }
    for (u32 i = 0; i < 2; ++i) {
        if (!Fit(kept[i], width, height, vk::Format::eR16G16B16A16Sfloat, &changed) || !Fit(made[i], width, height, vk::Format::eR16G16Sfloat, &changed) ||
            !Fit(blurred[i], width, height, vk::Format::eR16G16B16A16Sfloat, &changed)) {
            return false;
        }
    }
    fresh = changed;
    FillCamera(camera, last, fresh, ++number, frame);
    last = camera;
    return true;
}

void RayBounce::Open(vk::CommandBuffer cmd) const {
    if (fresh) {
        FirstUse(cmd, std::array{found.image, kept[0].image, kept[1].image, made[0].image, made[1].image, blurred[0].image, blurred[1].image});
    }
}

void RayBounce::Record(vk::CommandBuffer cmd, vk::ImageView depth, const vk::DescriptorBufferInfo& numbers) const {
    const u32 now = number & 1, before = now ^ 1, across = (found.width + 7) / 8, down = (found.height + 7) / 8;
    NextPass(cmd);
    Run(cmd, SmoothPass(), {{numbers}, {depth}, {found.view}, {kept[before].view}, {made[before].view}, {kept[now].view}, {made[now].view}}, &Pictures, across, down);
    vk::ImageView from = kept[now].view;
    for (u32 round = 0; round < 4; ++round) {
        const s32 apart = 1 << round;
        NextPass(cmd);
        Run(cmd, BlurPass(), {{numbers}, {depth}, {from}, {blurred[round & 1].view}}, &apart, across, down);
        from = blurred[round & 1].view;
    }
    NextPass(cmd);
}

void RayBounce::DropAll() {
    Drop(found);
    for (u32 i = 0; i < 2; ++i) {
        Drop(kept[i]), Drop(made[i]), Drop(blurred[i]);
    }
}

} // namespace Core::Vk
