// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_shadow_proxy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <span>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <nlohmann/json.hpp>
#include <vk_mem_alloc.h>

#include "common/logging/log.h"
#include "native/shadps4/video_core/host_shaders/vkb_depth_resample_frag.h"
#include "native/shadps4/video_core/host_shaders/fs_tri_vert.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "tlg_settings.h"

namespace Core::Vkb::ShadowProxy {

namespace {
const VkbVulkan::Instance* instance = nullptr;

std::atomic<u64> c_made{0}, c_made_bytes{0}, c_retired{0}, c_proxy_passes{0}, c_native_passes{0}, c_samples_proxy{0}, c_samples_native{0}, c_first_native_reads{0};
std::atomic<u64> c_resolves{0}, c_fills{0}, c_resample_draws{0}, c_clears{0}, c_copies{0}, c_not_ready{0};
std::array<std::atomic<u64>, 4> c_refused{};
std::atomic<u32> last_scale{1};
std::atomic<bool> scale_decided{false}; ///< Wanted() has fixed the scale of this session

bool SwitchFromEnv() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_SHADOW_SCALE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
/// Test switch (TLG_VKB_SHADOW_RESAMPLE=1): the shader path even where the format can be blitted, to prove the second path on a machine that has blits
bool ForceResample() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_SHADOW_RESAMPLE"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// What the driver can do with each depth format, asked once at start (principle 6)
struct FormatCaps {
    vk::Format format;
    bool blit;     ///< blit source and destination (optimal tiling)
    bool resample; ///< sampled and depth attachment (the shader path)
};
std::vector<FormatCaps> caps;
const FormatCaps* CapsOf(vk::Format f) {
    for (const FormatCaps& c : caps) {
        if (c.format == f) {
            return &c;
        }
    }
    return nullptr;
}

// The shader path: one pipeline per depth format (made at its first need, on the recording thread), a descriptor set per layer and direction per proxy
std::mutex pipe_mutex;
vk::DescriptorSetLayout set_layout{};
vk::PipelineLayout pipe_layout{};
vk::DescriptorPool pool{};
std::vector<std::pair<vk::Format, vk::Pipeline>> pipelines;
bool PipeBase() { // (pipe_mutex held)
    if (pipe_layout) {
        return true;
    }
    const vk::Device device = instance->GetDevice();
    const vk::DescriptorSetLayoutBinding binding{.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage, .descriptorCount = 1,
                                                 .stageFlags = vk::ShaderStageFlagBits::eFragment};
    set_layout = device.createDescriptorSetLayout({.bindingCount = 1, .pBindings = &binding}).value;
    pipe_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout}).value;
    const vk::DescriptorPoolSize size{.type = vk::DescriptorType::eSampledImage, .descriptorCount = 1024};
    pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, .maxSets = 1024, .poolSizeCount = 1, .pPoolSizes = &size}).value;
    return set_layout && pipe_layout && pool;
}
vk::Pipeline PipelineFor(vk::Format format) { // (pipe_mutex held)
    for (const auto& [f, p] : pipelines) {
        if (f == format) {
            return p;
        }
    }
    const vk::Device device = instance->GetDevice();
    const std::span<const u32> vs{FS_TRI_VERT}, fs{VKB_DEPTH_RESAMPLE_FRAG};
    const vk::ShaderModule vm = device.createShaderModule({.codeSize = vs.size_bytes(), .pCode = vs.data()}).value;
    const vk::ShaderModule fm = device.createShaderModule({.codeSize = fs.size_bytes(), .pCode = fs.data()}).value;
    const std::array stages{vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = vm, .pName = "main"},
                            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = fm, .pName = "main"}};
    const vk::PipelineVertexInputStateCreateInfo vertex{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
    const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlagBits::eNone, .lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineDepthStencilStateCreateInfo depth{.depthTestEnable = true, .depthWriteEnable = true, .depthCompareOp = vk::CompareOp::eAlways};
    const vk::PipelineColorBlendStateCreateInfo blend{};
    const std::array dynamic{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic_info{.dynamicStateCount = static_cast<u32>(dynamic.size()), .pDynamicStates = dynamic.data()};
    const vk::PipelineRenderingCreateInfo rendering{.depthAttachmentFormat = format};
    const auto [result, pipeline] = device.createGraphicsPipeline({}, {.pNext = &rendering,
                                                                       .stageCount = static_cast<u32>(stages.size()),
                                                                       .pStages = stages.data(),
                                                                       .pVertexInputState = &vertex,
                                                                       .pInputAssemblyState = &assembly,
                                                                       .pViewportState = &viewport,
                                                                       .pRasterizationState = &raster,
                                                                       .pMultisampleState = &multisample,
                                                                       .pDepthStencilState = &depth,
                                                                       .pColorBlendState = &blend,
                                                                       .pDynamicState = &dynamic_info,
                                                                       .layout = pipe_layout});
    device.destroyShaderModule(vm);
    device.destroyShaderModule(fm);
    if (result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "vkb shadow resolution: the resample pipeline for {} failed: {}", vk::to_string(format), vk::to_string(result));
        return {};
    }
    pipelines.emplace_back(format, pipeline);
    return pipeline;
}

void Barrier(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                 .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
}
} // namespace

struct Proxy {
    vk::Image image{};
    VmaAllocation allocation{};
    vk::Image native{}; ///< the game's image (not ours to free)
    vk::Format format{};
    vk::ImageAspectFlags aspect{};
    u32 width{}, height{}, layers{}, scale{};
    bool resample{}; ///< the shader path (no blit for the format, or the test switch)
    std::atomic<bool> ready{false};          ///< its first job (init) is in the stream: lookups may answer with it
    std::atomic<bool> native_read{false};    ///< a texel reader was seen: every proxy pass ends with a resolve
    std::atomic<bool> resolve_queued{false}; ///< the first resolve is in the stream
    std::vector<std::tuple<u64, vk::ImageViewType, vk::Format, vk::ImageView>> views; ///< (the objects module's lock held)
    // the shader path's pipeline, per-layer views and sets, made with the proxy (any failure: no proxy)
    vk::Pipeline pipeline{};
    std::vector<vk::ImageView> proxy_layers, native_layers;
    std::vector<vk::DescriptorSet> sets_down, sets_up; ///< read the proxy / read the 2048 image
    ~Proxy() {
        if (instance == nullptr) {
            return;
        }
        const vk::Device device = instance->GetDevice();
        for (const auto& v : views) {
            device.destroyImageView(std::get<3>(v));
        }
        for (const vk::ImageView v : proxy_layers) {
            device.destroyImageView(v);
        }
        for (const vk::ImageView v : native_layers) {
            device.destroyImageView(v);
        }
        if (!sets_down.empty() || !sets_up.empty()) {
            std::scoped_lock lock{pipe_mutex};
            if (!sets_down.empty()) {
                (void)device.freeDescriptorSets(pool, sets_down);
            }
            if (!sets_up.empty()) {
                (void)device.freeDescriptorSets(pool, sets_up);
            }
        }
        if (image) {
            vmaDestroyImage(instance->GetAllocator(), static_cast<VkImage>(image), allocation);
        }
    }
};

void Init(const VkbVulkan::Instance& inst) {
    instance = &inst;
    caps.clear();
    for (const vk::Format f : {vk::Format::eD16Unorm, vk::Format::eD32Sfloat, vk::Format::eD24UnormS8Uint, vk::Format::eD32SfloatS8Uint, vk::Format::eD16UnormS8Uint,
                               vk::Format::eX8D24UnormPack32}) {
        const vk::FormatFeatureFlags features = inst.GetPhysicalDevice().getFormatProperties(f).optimalTilingFeatures;
        const bool blit = (features & (vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst)) ==
                          (vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst);
        const bool resample = (features & (vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eDepthStencilAttachment)) ==
                              (vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eDepthStencilAttachment);
        caps.push_back({f, blit, resample});
    }
}

bool SwitchOn() {
    return SwitchFromEnv();
}

u32 SettingScale() {
    const int s = TlgSettings::Get().shadow_scale.load(std::memory_order_relaxed);
    return s >= 4 ? 4u : s >= 2 ? 2u : 1u;
}

u32 Wanted() {
    // the setting as it is at the first shadow map: the scale of this session (a new value applies at the next start)
    static const u32 scale = [] {
        const u32 s = SwitchFromEnv() ? SettingScale() : 1u;
        last_scale.store(s, std::memory_order_relaxed);
        scale_decided.store(true, std::memory_order_release);
        return s;
    }();
    return scale;
}

bool NeedsRestart() {
    return SwitchFromEnv() && scale_decided.load(std::memory_order_acquire) && SettingScale() != last_scale.load(std::memory_order_relaxed);
}

bool Eligible(bool is_depth, bool is_2d, u32 width, u32 height, u32 mips, u32 layers, u32 samples) {
    return is_depth && is_2d && width == 2048 && height == 2048 && layers <= 8 && mips == 1 && samples == 1;
}

namespace {
/// The shader path's pipeline, per-layer views and descriptor sets of `p` (made with the proxy, not while recording); false: any step failed (logged by the caller)
bool PrepareResample(Proxy& p) {
    std::scoped_lock lock{pipe_mutex};
    if (!PipeBase() || !(p.pipeline = PipelineFor(p.format))) {
        return false;
    }
    const vk::Device device = instance->GetDevice();
    for (u32 l = 0; l < p.layers; ++l) {
        const vk::ImageSubresourceRange r{vk::ImageAspectFlagBits::eDepth, 0, 1, l, 1};
        const auto [ra, a] = device.createImageView({.image = p.image, .viewType = vk::ImageViewType::e2D, .format = p.format, .subresourceRange = r});
        const auto [rb, b] = device.createImageView({.image = p.native, .viewType = vk::ImageViewType::e2D, .format = p.format, .subresourceRange = r});
        if (ra == vk::Result::eSuccess) {
            p.proxy_layers.push_back(a);
        }
        if (rb == vk::Result::eSuccess) {
            p.native_layers.push_back(b);
        }
        if (ra != vk::Result::eSuccess || rb != vk::Result::eSuccess) {
            return false;
        }
    }
    std::vector<vk::DescriptorSetLayout> layouts(p.layers, set_layout);
    const vk::DescriptorSetAllocateInfo alloc{.descriptorPool = pool, .descriptorSetCount = p.layers, .pSetLayouts = layouts.data()};
    auto down = device.allocateDescriptorSets(alloc);
    if (down.result != vk::Result::eSuccess) {
        return false;
    }
    p.sets_down = std::move(down.value);
    auto up = device.allocateDescriptorSets(alloc);
    if (up.result != vk::Result::eSuccess) {
        return false;
    }
    p.sets_up = std::move(up.value);
    for (u32 l = 0; l < p.layers; ++l) {
        const vk::DescriptorImageInfo from_proxy{.imageView = p.proxy_layers[l], .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo from_native{.imageView = p.native_layers[l], .imageLayout = vk::ImageLayout::eGeneral};
        const std::array writes{vk::WriteDescriptorSet{.dstSet = p.sets_down[l], .dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,
                                                       .pImageInfo = &from_proxy},
                                vk::WriteDescriptorSet{.dstSet = p.sets_up[l], .dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,
                                                       .pImageInfo = &from_native}};
        device.updateDescriptorSets(writes, {});
    }
    return true;
}
} // namespace

std::shared_ptr<Proxy> Make(vk::Image native, vk::Format format, bool has_stencil, u32 width, u32 height, u32 layers, u32 scale) {
    if (instance == nullptr || scale < 2) {
        return nullptr;
    }
    const FormatCaps* fc = CapsOf(format);
    const bool blit = fc != nullptr && fc->blit && !ForceResample();
    const bool resample = !blit && fc != nullptr && fc->resample && !has_stencil; // the shader path writes depth only (no stencil export asked for)
    if (!blit && !resample) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 4) {
            LOG_WARNING(Render_Vulkan, "vkb shadow resolution: {} can neither be blitted nor resampled on this device: that shadow map stays at {}x{}", vk::to_string(format), width,
                        height);
        }
        CountRefused(2);
        return nullptr;
    }
    auto p = std::make_shared<Proxy>();
    p->native = native;
    p->format = format;
    p->aspect = has_stencil ? (vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil) : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth};
    p->width = width, p->height = height, p->layers = layers, p->scale = scale;
    p->resample = !blit;
    const VkImageCreateInfo ci = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width * scale, height * scale, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eDepthStencilAttachment,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    const VmaAllocationCreateInfo alloc_ci{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage raw{};
    VmaAllocationInfo info{};
    if (const VkResult r = vmaCreateImage(instance->GetAllocator(), &ci, &alloc_ci, &raw, &p->allocation, &info); r != VK_SUCCESS) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 4) {
            LOG_ERROR(Render_Vulkan, "vkb shadow resolution: the {}x{} x{} proxy ({}) failed: {}; that shadow map stays at {}x{}", width * scale, height * scale, layers,
                      vk::to_string(format), vk::to_string(vk::Result{r}), width, height);
        }
        CountRefused(1);
        return nullptr;
    }
    p->image = vk::Image{raw};
    if (p->resample && !PrepareResample(*p)) {
        static std::atomic<u32> logged_rs{0};
        if (logged_rs.fetch_add(1) < 4) {
            LOG_WARNING(Render_Vulkan, "vkb shadow resolution: the shader copy for {} could not be set up: that shadow map stays at {}x{}", vk::to_string(format), width, height);
        }
        CountRefused(2);
        return nullptr; // (~Proxy frees what was made)
    }
    c_made.fetch_add(1, std::memory_order_relaxed);
    c_made_bytes.fetch_add(info.size, std::memory_order_relaxed);
    static std::atomic<u32> logged{0};
    if (logged.fetch_add(1) < 16) {
        LOG_INFO(Render_Vulkan, "vkb shadow resolution: {}x{} x{} {} map drawn at {}x{} ({}, {} MiB)", width, height, layers, vk::to_string(format), width * scale, height * scale,
                 p->resample ? "shader copies" : "blits", info.size >> 20);
    }
    return p;
}

vk::Image ImageOf(const Proxy& p) {
    return p.image;
}
u32 ScaleOf(const Proxy& p) {
    return p.scale;
}

vk::ImageView View(Proxy& p, u64 key, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components, const vk::ImageSubresourceRange& range) {
    for (const auto& [k, t, f, v] : p.views) {
        if (k == key && t == type && f == format) {
            return v;
        }
    }
    vk::ImageSubresourceRange r = range;
    r.baseMipLevel = 0, r.levelCount = 1;
    if (r.layerCount == VK_REMAINING_ARRAY_LAYERS) {
        r.layerCount = p.layers - std::min(r.baseArrayLayer, p.layers - 1);
    }
    const auto [result, view] = instance->GetDevice().createImageView({.image = p.image, .viewType = type, .format = format, .components = components, .subresourceRange = r});
    if (result != vk::Result::eSuccess) {
        return {};
    }
    p.views.emplace_back(key, type, format, view);
    return view;
}

bool NoteNativeRead(Proxy& p) {
    if (!p.native_read.exchange(true, std::memory_order_acq_rel)) {
        c_first_native_reads.fetch_add(1, std::memory_order_relaxed);
    }
    return !p.resolve_queued.load(std::memory_order_acquire); // until one resolve is in the stream, each thread that gets here queues one
}
void MarkResolveQueued(Proxy& p) {
    p.resolve_queued.store(true, std::memory_order_release);
}
bool Ready(const Proxy& p) {
    return p.ready.load(std::memory_order_acquire);
}
void MarkReady(Proxy& p) {
    p.ready.store(true, std::memory_order_release);
}
void CountNotReady() {
    c_not_ready.fetch_add(1, std::memory_order_relaxed);
}
bool NativeRead(const Proxy& p) {
    return p.native_read.load(std::memory_order_acquire);
}

namespace {
/// One copy between the proxy and the 2048 image (`down`: proxy -> 2048), nearest, all layers
void Copy(vk::CommandBuffer cmd, Proxy& p, bool down) {
    Barrier(cmd);
    const vk::Image src = down ? p.image : p.native, dst = down ? p.native : p.image;
    const s32 big_w = static_cast<s32>(p.width * p.scale), big_h = static_cast<s32>(p.height * p.scale);
    const vk::Offset3D small_end{static_cast<s32>(p.width), static_cast<s32>(p.height), 1}, big_end{big_w, big_h, 1};
    if (!p.resample) {
        const vk::ImageBlit region{.srcSubresource = {p.aspect, 0, 0, p.layers},
                                   .srcOffsets = std::array{vk::Offset3D{}, down ? big_end : small_end},
                                   .dstSubresource = {p.aspect, 0, 0, p.layers},
                                   .dstOffsets = std::array{vk::Offset3D{}, down ? small_end : big_end}};
        cmd.blitImage(src, vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
        Barrier(cmd);
        return;
    }
    // the shader path: per layer, a full-screen triangle writes each target texel's depth from the nearest source texel
    const vk::Pipeline pipeline = p.pipeline;
    const u32 w = down ? p.width : p.width * p.scale, h = down ? p.height : p.height * p.scale;
    for (u32 l = 0; l < p.layers; ++l) {
        const vk::RenderingAttachmentInfo depth{.imageView = down ? p.native_layers[l] : p.proxy_layers[l],
                                                .imageLayout = vk::ImageLayout::eGeneral,
                                                .loadOp = vk::AttachmentLoadOp::eDontCare,
                                                .storeOp = vk::AttachmentStoreOp::eStore};
        cmd.beginRendering({.renderArea = {{0, 0}, {w, h}}, .layerCount = 1, .pDepthAttachment = &depth});
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        cmd.setViewport(0, vk::Viewport{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f});
        cmd.setScissor(0, vk::Rect2D{{0, 0}, {w, h}});
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipe_layout, 0, down ? p.sets_down[l] : p.sets_up[l], {});
        cmd.draw(3, 1, 0, 0);
        cmd.endRendering();
        c_resample_draws.fetch_add(1, std::memory_order_relaxed);
    }
    Barrier(cmd);
}
} // namespace

void ForgetDrawState(); // native_vkb_graphics.cpp: the recording thread's cached pipeline and sets are no longer bound

void RecordInit(vk::CommandBuffer cmd, Proxy& p) {
    const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eNone,
                                             .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                             .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined,
                                             .newLayout = vk::ImageLayout::eGeneral,
                                             .image = p.image,
                                             .subresourceRange = {p.aspect, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
    RecordFill(cmd, p);
}
void RecordResolve(vk::CommandBuffer cmd, Proxy& p) {
    Copy(cmd, p, true);
    if (p.resample) {
        ForgetDrawState();
    }
    c_resolves.fetch_add(1, std::memory_order_relaxed);
}
void RecordFill(vk::CommandBuffer cmd, Proxy& p) {
    Copy(cmd, p, false);
    if (p.resample) {
        ForgetDrawState();
    }
    c_fills.fetch_add(1, std::memory_order_relaxed);
}
void PassEnded(vk::CommandBuffer cmd, Proxy* p, bool proxy_pass) {
    if (p == nullptr) {
        return;
    }
    if (!proxy_pass) {
        RecordFill(cmd, *p);
    } else if (NativeRead(*p)) {
        RecordResolve(cmd, *p);
    }
}

void CountProxyPass() {
    c_proxy_passes.fetch_add(1, std::memory_order_relaxed);
}
void CountNativePass() {
    c_native_passes.fetch_add(1, std::memory_order_relaxed);
}
void CountSample(bool native) {
    (native ? c_samples_native : c_samples_proxy).fetch_add(1, std::memory_order_relaxed);
}
void CountRefused(u32 reason) {
    c_refused[std::min<u32>(reason, 3)].fetch_add(1, std::memory_order_relaxed);
}
void CountClear() {
    c_clears.fetch_add(1, std::memory_order_relaxed);
}
void CountCopy() {
    c_copies.fetch_add(1, std::memory_order_relaxed);
}
void CountRetired() {
    c_retired.fetch_add(1, std::memory_order_relaxed);
}

nlohmann::json Report() {
    nlohmann::json formats = nlohmann::json::object();
    for (const FormatCaps& c : caps) {
        formats[vk::to_string(c.format)] = c.blit ? "blit" : c.resample ? "shader" : "none";
    }
    return {{"switch_on", SwitchFromEnv()},
            {"scale", last_scale.load()},
            {"forced_shader_path", ForceResample()},
            {"formats", formats},
            {"proxies_made", c_made.load()},
            {"proxy_bytes", c_made_bytes.load()},
            {"proxies_destroyed_with_their_map", c_retired.load()},
            {"proxy_passes", c_proxy_passes.load()},
            {"native_passes_of_scaled_maps", c_native_passes.load()},
            {"samples_proxy", c_samples_proxy.load()},
            {"samples_native", c_samples_native.load()},
            {"maps_with_native_readers", c_first_native_reads.load()},
            {"resolves", c_resolves.load()},
            {"fills", c_fills.load()},
            {"resample_draws", c_resample_draws.load()},
            {"clears_both", c_clears.load()},
            {"copies", c_copies.load()},
            {"uses_before_ready", c_not_ready.load()},
            {"needs_restart", NeedsRestart()},
            {"refused_late_images_mode", c_refused[0].load()},
            {"refused_image_failed", c_refused[1].load()},
            {"refused_no_copy_path", c_refused[2].load()},
            {"refused_view_failed", c_refused[3].load()}};
}

} // namespace Core::Vkb::ShadowProxy
