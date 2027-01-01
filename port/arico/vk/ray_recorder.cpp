// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/ray_recorder.h"

#include <array>
#include <chrono>
#include <cstring>
#include <mutex>
#include <span>
#include <utility>

#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/ray_bounce.h"
#include "arico/vk/ray_device.h"
#include "arico/vk/ray_guides.h"
#include "arico/vk/ray_lamps.h"
#include "arico/vk/ray_smooth.h"
#include "arico/vk/ray_tools.h"
#include "arico/vk/ray_trees.h"
#include "arico/vk/shaders/ray_bounce_comp.h"
#include "arico/vk/shaders/ray_bounce_mix_r11g11b10f_comp.h"
#include "arico/vk/shaders/ray_bounce_mix_rgba16f_comp.h"
#include "arico/vk/shaders/ray_corners_mix_r16f_comp.h"
#include "arico/vk/shaders/ray_corners_mix_r8_comp.h"
#include "arico/vk/shaders/ray_corners_mix_rgba8_comp.h"
#include "arico/vk/shaders/ray_guides_comp.h"
#include "arico/vk/shaders/ray_lamps_comp.h"
#include "arico/vk/shaders/ray_lamps_mix_r11g11b10f_comp.h"
#include "arico/vk/shaders/ray_lamps_mix_rgba16f_comp.h"
#include "arico/vk/shaders/ray_lamps_place_comp.h"
#include "arico/vk/shaders/ray_sun_comp.h"
#include "arico/vk/shaders/ray_sun_mix_comp.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_storage.h"
#include "base/log.h"
#include "platform/settings/ray_settings.h"
#include "platform/settings/tlg_settings.h"

namespace Core::Vk::RayRecorder {
namespace {

using namespace RayTools;
namespace Stream = Core::Vkb::Stream;
namespace Storage = Core::Device::Storage;

[[nodiscard]] const Pass& ForGuides() {
    using enum vk::DescriptorType;
    static constexpr std::array Kinds{eUniformBuffer, eSampledImage, eSampledImage, eSampledImage, eSampledImage, eStorageImage, eStorageImage, eStorageImage};
    static const Pass made = MakePass(std::span<const u32>{RAY_GUIDES_COMP}, Kinds, 0, "surface guides");
    return made;
}

enum SunFlags : u32 { SwapRedBlue = 1, Replace = 2, ChannelAt = 8 }; // ray_sun_mix.comp

struct SunPasses {
    Pass rays, mix;
};

[[nodiscard]] const SunPasses& Passes() {
    using enum vk::DescriptorType;
    static constexpr std::array Rays{eUniformBuffer, eSampledImage, eAccelerationStructureKHR, eStorageImage};
    static constexpr std::array Mix{eUniformBuffer, eSampledImage, eSampledImage, eSampledImage, eStorageImage};
    static const SunPasses made{MakePass(std::span<const u32>{RAY_SUN_COMP}, Rays, 0, "sun"), MakePass(std::span<const u32>{RAY_SUN_MIX_COMP}, Mix, 0, "sun mask")};
    return made;
}

struct CornerPasses {
    Pass mix_r8, mix_rgba8, mix_r16f; ///< the mix for each form the game's shading can have
};

[[nodiscard]] const CornerPasses& ForCorners() {
    using enum vk::DescriptorType;
    static constexpr std::array Mix{eUniformBuffer, eSampledImage, eSampledImage, eSampledImage, eSampledImage, eStorageImage};
    static const CornerPasses made{MakePass(std::span<const u32>{RAY_CORNERS_MIX_R8_COMP}, Mix, 0, "corner shading"),
                                   MakePass(std::span<const u32>{RAY_CORNERS_MIX_RGBA8_COMP}, Mix, 0, "corner shading"),
                                   MakePass(std::span<const u32>{RAY_CORNERS_MIX_R16F_COMP}, Mix, 0, "corner shading")};
    return made;
}

struct BouncePasses {
    Pass rays, mix_small, mix_half; ///< the mix for each form the lit picture can have
};

struct BounceNumbers {
    std::array<float, 3> sun; ///< colour
    u32 count;
    float reach, open_sky, corner, corner_fade;
};
static_assert(sizeof(BounceNumbers) == 32);

struct BounceMixNumbers {
    float strength, split;
};

[[nodiscard]] const BouncePasses& ForBounce() {
    using enum vk::DescriptorType;
    static constexpr std::array Rays{eUniformBuffer, eSampledImage, eAccelerationStructureKHR, eStorageBuffer, eSampledImage, eStorageImage};
    static constexpr std::array Mix{eUniformBuffer, eSampledImage, eSampledImage, eSampledImage, eSampledImage, eStorageImage};
    static const BouncePasses made{
        MakePass(std::span<const u32>{RAY_BOUNCE_COMP}, Rays, sizeof(BounceNumbers), "bounced light"),
        MakePass(std::span<const u32>{RAY_BOUNCE_MIX_R11G11B10F_COMP}, Mix, sizeof(BounceMixNumbers), "bounced light, picture"),
        MakePass(std::span<const u32>{RAY_BOUNCE_MIX_RGBA16F_COMP}, Mix, sizeof(BounceMixNumbers), "bounced light, picture")};
    return made;
}

struct LampPasses {
    Pass place, rays, mix_small, mix_half; ///< the mix for each form the lit picture can have
};

struct MixNumbers {
    u32 wide, count;
    float split;
    u32 markers;
};

[[nodiscard]] const LampPasses& ForLamps() {
    using enum vk::DescriptorType;
    static constexpr std::array Place{eUniformBuffer, eSampledImage, eAccelerationStructureKHR, eStorageBuffer, eStorageBuffer};
    static constexpr std::array Rays{eUniformBuffer, eSampledImage, eAccelerationStructureKHR, eStorageBuffer, eStorageImage};
    static constexpr std::array Mix{eUniformBuffer, eSampledImage, eStorageBuffer, eSampledImage, eSampledImage, eSampledImage, eSampledImage, eStorageImage, eSampledImage};
    static const LampPasses made{MakePass(std::span<const u32>{RAY_LAMPS_PLACE_COMP}, Place, 0, "lamp places"),
                                 MakePass(std::span<const u32>{RAY_LAMPS_COMP}, Rays, 2 * sizeof(u32), "lamps"),
                                 MakePass(std::span<const u32>{RAY_LAMPS_MIX_R11G11B10F_COMP}, Mix, sizeof(MixNumbers), "lamp light"),
                                 MakePass(std::span<const u32>{RAY_LAMPS_MIX_RGBA16F_COMP}, Mix, sizeof(MixNumbers), "lamp light")};
    return made;
}

/// Lamps that are smoothed together: a flame's wide flicker next to a shaft's still edge would spoil it
struct LampGroup {
    RaySmooth smooth;
    RayFrame frame;
    u32 first{}, count{};
};

/// Nothing is kept of a picture that is written as a whole
void OpenToWrite(vk::CommandBuffer cmd, vk::Image image) {
    const vk::ImageMemoryBarrier2 open{.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
                                       .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                                       .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = image,
                                       .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &open});
}

/// Our picture, just made by a compute pass, over the game's
void PutOver(vk::CommandBuffer cmd, const Picture& ours, vk::Image games) {
    Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite, vk::PipelineStageFlagBits2::eAllTransfer,
            vk::AccessFlagBits2::eTransferRead);
    Stream::Hazard(cmd, {Stream::ImageUse(games, true)}, Stream::Agent::Transfer);
    const vk::ImageCopy copy{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                             .extent = {ours.width, ours.height, 1}};
    cmd.copyImage(ours.image, vk::ImageLayout::eGeneral, games, vk::ImageLayout::eGeneral, copy);
    Barrier(cmd, vk::PipelineStageFlagBits2::eAllTransfer, vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
}

/// Between two compute passes, the second of which uses what the first wrote
void Next(vk::CommandBuffer cmd) {
    Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite, vk::PipelineStageFlagBits2::eComputeShader,
            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eShaderSampledRead);
}

class Recorder final : public Device::SceneReader, public Device::RayLighting {
public:
    bool WantsObjects() override {
        return RayDevice::On() && TlgSettings::Get().ray_tracing != 0;
    }

    void TakeObjects(std::shared_ptr<const Device::SceneObjects> list) override {
        trees.Take(std::move(list));
    }

    bool WantsSun() override {
        const RaySettings::Values now = RaySettings::Now();
        return Switched() && now.sun != 0 && now.sun_dark > 0;
    }

    void Sun(const Device::SunPass& pass) override {
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // in line with the game's own shadow and lighting work
        const RaySettings::Values now = RaySettings::Now();
        const SunPasses& passes = Passes();
        vk::ImageView depth, mask;
        vk::Image depth_image, mask_image;
        Storage::Texture mask_texture;
        vk::ImageSubresourceRange part;
        if (!passes.rays.pipeline || !passes.mix.pipeline || !Core::Device::Images::Shown(pass.depth, vk::ImageViewType::e2D, depth, &depth_image) ||
            !Core::Device::Images::Shown(pass.mask, vk::ImageViewType::e2D, mask, &mask_image) || !Storage::TextureOf(pass.mask, mask_texture, part)) {
            return;
        }
        const u32 width = mask_texture.shape.width, height = mask_texture.shape.height;
        const bool bgra = mask_texture.format == vk::Format::eB8G8R8A8Unorm;
        if (!bgra && mask_texture.format != vk::Format::eR8G8B8A8Unorm) {
            if (!std::exchange(told_format, true)) {
                LOG_WARNING(Render_Vulkan, "ray tracing: the sun shadow picture has a form the pass does not know ({}, {}x{})", vk::to_string(mask_texture.format), width, height);
            }
            return;
        }
        // the second time in a picture the rays have been sent already
        const bool trace = !pass.again || !sun.Has();
        if (trace) {
            if (!trees.Build(pass.camera.eye, now, pass.to_sun) || !sun.Start(pass.camera, sun_frame)) {
                return;
            }
            for (u32 i = 0; i < 3; ++i) {
                sun_frame.move[i] = pass.camera.eye[i] - trees.Eye()[i];
            }
            sun_frame.to_sun = pass.to_sun, sun_frame.length = now.sun_length, sun_frame.offset = now.sun_offset, sun_frame.dark = now.sun_dark;
            sun_frame.soft = now.sun_soft * 0.01745f, sun_frame.fade = now.sun_fade;
        }
        sun_frame.flags = (bgra ? SwapRedBlue : 0u) | (now.sun_replace != 0 ? Replace : 0u) | (pass.channel << ChannelAt);
        const Stream::Slice numbers = Stream::HostRing(sizeof(RayFrame), 256);
        if (numbers.data == nullptr || !Fit(sun_picture, width, height, vk::Format::eR8G8B8A8Unorm)) {
            return;
        }
        std::memcpy(numbers.data, &sun_frame, sizeof(RayFrame));
        Stream::Defer(Stream::Work::Dispatch, [=, tree = trees.Top(), wish = Smoothing(), picture = sun_picture, smooth = sun, size = sun_frame.size, block = vk::DescriptorBufferInfo{numbers.buffer, numbers.offset, sizeof(RayFrame)}](
                                                  vk::CommandBuffer cmd) {
            Stream::BreakPass(cmd);
            Stream::Hazard(cmd, {Stream::ImageUse(depth_image, false), Stream::ImageUse(mask_image, false)}, Stream::Agent::Compute);
            if (trace) {
                smooth.Open(cmd);
                Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderStorageWrite);
                Run(cmd, passes.rays, {{block}, {depth}, {tree}, {smooth.Found()}}, nullptr, (size[0] / 2 + 8) / 8, (size[1] + 7) / 8);
                smooth.Record(cmd, depth, block, wish);
            }
            OpenToWrite(cmd, picture.image);
            Run(cmd, passes.mix, {{block}, {depth}, {mask}, {smooth.Result()}, {picture.view}}, nullptr, (picture.width + 7) / 8, (picture.height + 7) / 8);
            PutOver(cmd, picture, mask_image);
        });
    }

    bool WantsLamps() override {
        const RaySettings::Values now = RaySettings::Now();
        const bool wants = Switched() && now.lamps > 0;
        if (!wants) {
            const std::scoped_lock lock{seen_guard};
            seen.clear();
        }
        return wants;
    }

    void Lamps(const Device::LampPass& pass) override {
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue};
        const RaySettings::Values now = RaySettings::Now();
        const auto moment = std::chrono::steady_clock::now();
        const float passed = std::chrono::duration<float>(moment - std::exchange(last_lamps, moment)).count();
        RayLamps::Choice choice = RayLamps::Choose(pass.lamps, calm.Follow(pass.lamps, passed, now.calm), pass.camera.eye, now);
        {
            const std::scoped_lock lock{seen_guard};
            seen = std::move(choice.seen);
        }
        const LampPasses& passes = ForLamps();
        vk::ImageView depth, light, surface, mask;
        vk::Image depth_image, light_image, surface_image, mask_image;
        Storage::Texture texture;
        vk::ImageSubresourceRange part;
        if (choice.lamps.empty() || !passes.place.pipeline || !passes.rays.pipeline ||
            !Core::Device::Images::Shown(pass.depth, vk::ImageViewType::e2D, depth, &depth_image) ||
            !Core::Device::Images::Shown(pass.light, vk::ImageViewType::e2D, light, &light_image) ||
            !Core::Device::Images::Shown(pass.surface, vk::ImageViewType::e2D, surface, &surface_image) ||
            !Core::Device::Images::Shown(pass.mask, vk::ImageViewType::e2D, mask, &mask_image) || !Storage::TextureOf(pass.light, texture, part)) {
            return;
        }
        const bool small = texture.format == vk::Format::eB10G11R11UfloatPack32;
        const Pass& mix = small ? passes.mix_small : passes.mix_half;
        if (!mix.pipeline || (!small && texture.format != vk::Format::eR16G16B16A16Sfloat)) {
            if (!std::exchange(told_light_format, true)) {
                LOG_WARNING(Render_Vulkan, "ray tracing: the lit picture has a form the pass does not know ({})", vk::to_string(texture.format));
            }
            return;
        }
        const u32 count = static_cast<u32>(choice.lamps.size());
        const vk::DeviceSize bytes = count * sizeof(RayLamps::CardLamp);
        const Stream::Slice given = Stream::HostRing(bytes, 256);
        if (given.data == nullptr || !trees.Build(pass.camera.eye, now, {0, 1, 0}) || !Fit(lamp_picture, texture.shape.width, texture.shape.height, texture.format) || !LampBuffer()) {
            return;
        }
        std::memcpy(given.data, choice.lamps.data(), bytes);
        groups[0].first = 0, groups[0].count = choice.wide;
        groups[1].first = choice.wide, groups[1].count = count - choice.wide;
        struct Work {
            RaySmooth smooth;
            u32 first, count;
            vk::DescriptorBufferInfo block;
        };
        std::vector<Work> work;
        for (LampGroup& group : groups) {
            if (group.count == 0) {
                continue;
            }
            if (!group.smooth.Start(pass.camera, group.frame)) {
                return;
            }
            for (u32 i = 0; i < 3; ++i) {
                group.frame.move[i] = pass.camera.eye[i] - trees.Eye()[i];
            }
            group.frame.offset = 0.02f, group.frame.soft = 1;
            const Stream::Slice numbers = Stream::HostRing(sizeof(RayFrame), 256);
            if (numbers.data == nullptr) {
                return;
            }
            std::memcpy(numbers.data, &group.frame, sizeof(RayFrame));
            work.push_back({group.smooth, group.first, group.count, {numbers.buffer, numbers.offset, sizeof(RayFrame)}});
        }
        lamp_count = count;
        const MixNumbers mix_numbers{choice.wide, count, now.split, now.markers != 0 ? 1u : 0u};
        Stream::Defer(Stream::Work::Dispatch, [=, work = std::move(work), wish = Smoothing(), size = pass.camera.size, tree = trees.Top(), picture = lamp_picture,
                                               from = vk::DescriptorBufferInfo{given.buffer, given.offset, bytes},
                                               lamps = vk::DescriptorBufferInfo{lamp_buffer.buffer, 0, vk::WholeSize}](vk::CommandBuffer cmd) {
            Stream::BreakPass(cmd);
            Stream::Hazard(cmd, {Stream::ImageUse(depth_image, false), Stream::ImageUse(light_image, false), Stream::ImageUse(surface_image, false),
                                 Stream::ImageUse(mask_image, false)},
                           Stream::Agent::Compute);
            Next(cmd); // the last picture's passes read the lamps
            Run(cmd, passes.place, {{work[0].block}, {depth}, {tree}, {from}, {lamps}}, nullptr, count, 1);
            for (const Work& one : work) {
                one.smooth.Open(cmd);
                Next(cmd);
                const std::array<u32, 2> which{one.first, one.count};
                Run(cmd, passes.rays, {{one.block}, {depth}, {tree}, {lamps}, {one.smooth.Found()}}, which.data(), (size[0] / 2 + 8) / 8, (size[1] + 7) / 8);
                one.smooth.Record(cmd, depth, one.block, wish);
            }
            OpenToWrite(cmd, picture.image);
            // with one group only, its answer fills the other's place too; no lamp asks for it there
            Run(cmd, mix, {{work[0].block}, {depth}, {lamps}, {light}, {surface}, {work.front().smooth.Result()}, {work.back().smooth.Result()}, {picture.view}, {mask}},
                &mix_numbers,
                (picture.width + 7) / 8, (picture.height + 7) / 8);
            PutOver(cmd, picture, light_image);
        });
    }

    [[nodiscard]] std::vector<RayLamps::SeenLamp> Seen() {
        const std::scoped_lock lock{seen_guard};
        return seen;
    }

    bool WantsCorners() override {
        return Switched() && RaySettings::Now().corner != 0;
    }

    /// The rays went out with the bounced light
    void Corners(const Device::CornerPass& pass) override {
        if (!std::exchange(corners_known, false)) {
            return; // no rays this time: the game's own shading stays
        }
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // in line with the game's own drawing
        const RaySettings::Values now = RaySettings::Now();
        const CornerPasses& passes = ForCorners();
        vk::ImageView depth, shade;
        vk::Image depth_image, shade_image;
        Storage::Texture texture;
        vk::ImageSubresourceRange part;
        if (!Core::Device::Images::Shown(pass.depth, vk::ImageViewType::e2D, depth, &depth_image) ||
            !Core::Device::Images::Shown(pass.shade, vk::ImageViewType::e2D, shade, &shade_image) || !Storage::TextureOf(pass.shade, texture, part)) {
            return;
        }
        const Pass* mix = texture.format == vk::Format::eR8Unorm         ? &passes.mix_r8
                          : texture.format == vk::Format::eR8G8B8A8Unorm ? &passes.mix_rgba8
                          : texture.format == vk::Format::eR16Sfloat     ? &passes.mix_r16f
                                                                         : nullptr;
        if (mix == nullptr) {
            if (!std::exchange(told_corner_format, true)) {
                LOG_WARNING(Render_Vulkan, "ray tracing: the corner shading picture has a form the pass does not know ({}, {}x{})", vk::to_string(texture.format), texture.shape.width,
                            texture.shape.height);
            }
            return;
        }
        RayFrame frame = bounce_frame;
        frame.dark = now.corner_dark, frame.fade = std::min(now.corner_fade, now.range);
        const Stream::Slice numbers = Stream::HostRing(sizeof(RayFrame), 256);
        if (!mix->pipeline || numbers.data == nullptr || !Fit(corner_picture, texture.shape.width, texture.shape.height, texture.format)) {
            return;
        }
        std::memcpy(numbers.data, &frame, sizeof(RayFrame));
        Stream::Defer(Stream::Work::Dispatch, [=, picture = corner_picture, smooth = bounce,
                                               block = vk::DescriptorBufferInfo{numbers.buffer, numbers.offset, sizeof(RayFrame)}](vk::CommandBuffer cmd) {
            Stream::BreakPass(cmd);
            Stream::Hazard(cmd, {Stream::ImageUse(depth_image, false), Stream::ImageUse(shade_image, false)}, Stream::Agent::Compute);
            OpenToWrite(cmd, picture.image);
            Run(cmd, *mix, {{block}, {depth}, {shade}, {smooth.Result()}, {smooth.Made()}, {picture.view}}, nullptr, (picture.width + 7) / 8, (picture.height + 7) / 8);
            PutOver(cmd, picture, shade_image);
        });
    }

    bool WantsBounce() override {
        return Switched() && (RaySettings::Now().indirect != 0 || RaySettings::Now().corner != 0);
    }

    void Bounce(const Device::BouncePass& pass) override {
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // in line with the game's own drawing
        const u32 count = std::exchange(lamp_count, 0);
        corners_known = false;
        const RaySettings::Values now = RaySettings::Now();
        const bool lights = now.indirect != 0;
        const BouncePasses& passes = ForBounce();
        vk::ImageView depth, light, surface;
        vk::Image depth_image, light_image, surface_image;
        Storage::Texture texture;
        vk::ImageSubresourceRange part;
        if (!Core::Device::Images::Shown(pass.depth, vk::ImageViewType::e2D, depth, &depth_image) ||
            !Core::Device::Images::Shown(pass.light, vk::ImageViewType::e2D, light, &light_image) ||
            !Core::Device::Images::Shown(pass.surface, vk::ImageViewType::e2D, surface, &surface_image) || !Storage::TextureOf(pass.light, texture, part)) {
            return;
        }
        const bool small = texture.format == vk::Format::eB10G11R11UfloatPack32;
        const Pass& mix = small ? passes.mix_small : passes.mix_half;
        if (!small && texture.format != vk::Format::eR16G16B16A16Sfloat) {
            return; // the lamps told so already
        }
        if (!passes.rays.pipeline || !mix.pipeline || !trees.Build(pass.camera.eye, now, pass.to_sun) || !bounce.Start(pass.camera, bounce_frame) ||
            (lights && !Fit(bounce_picture, texture.shape.width, texture.shape.height, texture.format)) || !LampBuffer()) {
            return;
        }
        for (u32 i = 0; i < 3; ++i) {
            bounce_frame.move[i] = pass.camera.eye[i] - trees.Eye()[i];
        }
        bounce_frame.to_sun = pass.to_sun, bounce_frame.offset = now.sun_offset, bounce_frame.fade = now.range;
        const Stream::Slice numbers = Stream::HostRing(sizeof(RayFrame), 256);
        if (numbers.data == nullptr) {
            return;
        }
        std::memcpy(numbers.data, &bounce_frame, sizeof(RayFrame));
        const BounceNumbers given{pass.sun_colour,
                                  count,
                                  lights ? now.indirect_reach : 0,
                                  now.sun_length,
                                  now.corner != 0 ? now.corner_reach : 0,
                                  std::min(now.corner_fade, now.range)};
        const BounceMixNumbers mix_numbers{now.indirect_strength, now.split};
        Stream::Defer(Stream::Work::Dispatch, [=, &passes, &mix, tree = trees.Top(), picture = bounce_picture, smooth = bounce,
                                               lamps = vk::DescriptorBufferInfo{lamp_buffer.buffer, 0, vk::WholeSize},
                                               block = vk::DescriptorBufferInfo{numbers.buffer, numbers.offset, sizeof(RayFrame)}](vk::CommandBuffer cmd) {
            Stream::BreakPass(cmd);
            Stream::Hazard(cmd, {Stream::ImageUse(depth_image, false), Stream::ImageUse(light_image, false), Stream::ImageUse(surface_image, false)},
                           Stream::Agent::Compute);
            smooth.Open(cmd);
            Next(cmd);
            Run(cmd, passes.rays, {{block}, {depth}, {tree}, {lamps}, {light}, {smooth.Found()}}, &given, (smooth.Width() + 7) / 8, (smooth.Height() + 7) / 8);
            smooth.Record(cmd, depth, block);
            if (!lights) {
                return;
            }
            OpenToWrite(cmd, picture.image);
            Run(cmd, mix, {{block}, {depth}, {light}, {surface}, {smooth.Result()}, {picture.view}}, &mix_numbers, (picture.width + 7) / 8, (picture.height + 7) / 8);
            PutOver(cmd, picture, light_image);
        });
        corners_known = now.corner != 0;
    }

    bool WantsGuides() override {
        cleaned_later = Switched() && RaySettings::Now().reconstruct != 0 && RayGuides::Asked();
        return cleaned_later;
    }

    void Guides(const Device::GuidePass& pass) override {
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // in line with the game's own drawing
        const Pass& write = ForGuides();
        std::array<vk::ImageView, 4> views;
        std::array<vk::Image, 4> images;
        const std::array ids{pass.depth, pass.normal, pass.surface, pass.matter};
        for (u32 i = 0; i < ids.size(); ++i) {
            if (!Core::Device::Images::Shown(ids[i], vk::ImageViewType::e2D, views[i], &images[i])) {
                return;
            }
        }
        const auto [width, height] = pass.camera.size;
        RayFrame frame;
        FillCamera(pass.camera, pass.camera, true, 0, frame);
        const Stream::Slice numbers = Stream::HostRing(sizeof(RayFrame), 256);
        if (!write.pipeline || numbers.data == nullptr || !Fit(guides.albedo, width, height, RayGuides::ColourFormat) || !Fit(guides.shine, width, height, RayGuides::ColourFormat) ||
            !Fit(guides.normal, width, height, RayGuides::NormalFormat)) {
            return;
        }
        std::memcpy(numbers.data, &frame, sizeof(RayFrame));
        Stream::Defer(Stream::Work::Dispatch, [=, made = guides, block = vk::DescriptorBufferInfo{numbers.buffer, numbers.offset, sizeof(RayFrame)}](vk::CommandBuffer cmd) {
            Stream::BreakPass(cmd);
            Stream::Hazard(cmd, {Stream::ImageUse(images[0], false), Stream::ImageUse(images[1], false), Stream::ImageUse(images[2], false), Stream::ImageUse(images[3], false)},
                           Stream::Agent::Compute);
            for (const Picture* one : {&made.albedo, &made.shine, &made.normal}) {
                OpenToWrite(cmd, one->image);
            }
            Run(cmd, write, {{block}, {views[0]}, {views[1]}, {views[2]}, {views[3]}, {made.albedo.view}, {made.shine.view}, {made.normal.view}}, nullptr, (width + 7) / 8,
                (height + 7) / 8);
            Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite, vk::PipelineStageFlagBits2::eAllCommands,
                    vk::AccessFlagBits2::eShaderRead);
            RayGuides::Give(made);
        });
    }

private:
    /// How much the passes smooth themselves. Little when the antialiasing cleans the light: it wants to see what the rays found
    [[nodiscard]] RaySmooth::Wish Smoothing() const { return cleaned_later ? RaySmooth::Wish{.pictures = 4, .widest = 2} : RaySmooth::Wish{}; }

    [[nodiscard]] bool LampBuffer() {
        return lamp_buffer.buffer || Make(lamp_buffer, RayLamps::Most * sizeof(RayLamps::CardLamp), vk::BufferUsageFlagBits::eStorageBuffer);
    }

    /// On, and the card can do it. Switched off, the memory goes back.
    [[nodiscard]] bool Switched() {
        const bool on = RayDevice::On() && TlgSettings::Get().ray_tracing != 0;
        if (!on && trees.Top()) {
            trees.DropAll();
            Drop(sun_picture);
            sun.DropAll();
            Drop(lamp_picture);
            Drop(corner_picture);
            Drop(bounce_picture);
            Drop(guides.albedo);
            Drop(guides.shine);
            Drop(guides.normal);
            bounce.DropAll();
            for (LampGroup& group : groups) {
                group.smooth.DropAll();
            }
        }
        return on;
    }

    RayTrees trees;
    RaySmooth sun;
    RayFrame sun_frame;
    Picture sun_picture;
    Picture corner_picture;
    RayBounce bounce;
    RayFrame bounce_frame;
    Picture bounce_picture;
    RayGuides::Pictures guides;
    bool cleaned_later{}; ///< the antialiasing took the guides of the last picture
    bool corners_known{}; ///< the bounced light's rays of this picture looked for corners too
    RayLamps::Calm calm;
    std::array<LampGroup, 2> groups; ///< shafts and spots, then the small lights
    Picture lamp_picture;
    CardBuffer lamp_buffer; ///< the lamps with the made up ones in their place
    u32 lamp_count{};       ///< in it for this picture
    std::chrono::steady_clock::time_point last_lamps;
    std::mutex seen_guard; ///< the menu asks from its own thread
    std::vector<RayLamps::SeenLamp> seen;
    bool told_format{}, told_light_format{}, told_corner_format{};
};

Recorder& Instance() {
    static Recorder recorder;
    return recorder;
}

} // namespace

Device::SceneReader& Objects() { return Instance(); }
Device::RayLighting& Lighting() { return Instance(); }
std::vector<RayLamps::SeenLamp> SeenLamps() { return Instance().Seen(); }

} // namespace Core::Vk::RayRecorder
