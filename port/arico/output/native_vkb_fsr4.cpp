// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/native_vkb_fsr4.h"

#include <array>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <mutex>
#include <utility>
#include <vector>

#include <vk_mem_alloc.h>

#include "base/log.h"
#include "ffx_vk_fsr4_v07.h"
#include "ffx_vk_fsr4_v07_assets.h"
#include "arico/diag/switch_reader.h"
#include "arico/vk/frame_work.h"
#include "arico/output/output_barrier.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_queue_lock.h"
#include "platform/settings/tlg_settings.h"

namespace Core::Vkb::Fsr4 {
namespace {

std::vector<u8> scratch;
FfxInterface backend{};
bool backend_ok = false;
ffxContext context{};
bool context_ok = false;
u64 next_frame_id = 1;
std::deque<std::pair<u64, u64>> in_flight; ///< provider frame id, the stream timeline value its commands go out with
std::string problem;

/// The FSR 4 model folder: TLG_FSR4_DIR (the launcher sets it to the packaged folder), else fsr4_shaders in the working folder
std::string AssetDir() {
    return std::string{Core::Diag::Text("TLG_FSR4_DIR", "fsr4_shaders")};
}

bool ReadFile(const std::string& path, std::vector<u8>& data) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return false;
    }
    data.resize(static_cast<size_t>(file.tellg()));
    file.seekg(0);
    return static_cast<bool>(file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())));
}

void Retire() {
    const u64 done = Core::Vk::FrameWork::CompletedValue();
    while (!in_flight.empty() && in_flight.front().second <= done) {
        ffxFsr4VkRetireFrame(&backend, in_flight.front().first);
        in_flight.pop_front();
    }
}

VkResult Register(const Output::Image& image, VkAccessFlags access) {
    const FfxFsr4VkExternalImageState state{
        .structSize = sizeof(FfxFsr4VkExternalImageState),
        .image = image.image,
        .view = image.view,
        .layout = VK_IMAGE_LAYOUT_GENERAL,
        .stageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        .accessMask = access,
        .restoreLayout = VK_IMAGE_LAYOUT_GENERAL,
        .restoreStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        .restoreAccessMask = access,
    };
    return ffxFsr4VkSetExternalImageState(&backend, &state);
}

const Core::Vk::Context* device_of = nullptr; ///< the instance of the last Create

// FSR 4: our copies of the scene colour and depth. The provider registers at most 8 images, by view, and never forgets one (MAX_EXTERNAL_IMAGES in
// ffx_vk_fsr4_v07.c); the game's images get a new view every run (ViewOf in native_vkb_aa.cpp), so it is handed views that stay: these two, the motion slots, the output
VkImage input_color = VK_NULL_HANDLE, input_depth = VK_NULL_HANDLE;
VmaAllocation input_color_alloc = nullptr, input_depth_alloc = nullptr;
vk::ImageView input_color_view{}, input_depth_view{};
vk::Format input_color_format{}, input_depth_format{};
u32 input_w = 0, input_h = 0;

/// The device is idle (Destroy, or a format change below)
void DestroyInputs() {
    if (input_color != VK_NULL_HANDLE) {
        device_of->GetDevice().destroyImageView(input_color_view);
        vmaDestroyImage(device_of->GetAllocator(), input_color, input_color_alloc);
        input_color = VK_NULL_HANDLE, input_color_alloc = nullptr, input_color_view = vk::ImageView{};
    }
    if (input_depth != VK_NULL_HANDLE) {
        device_of->GetDevice().destroyImageView(input_depth_view);
        vmaDestroyImage(device_of->GetAllocator(), input_depth, input_depth_alloc);
        input_depth = VK_NULL_HANDLE, input_depth_alloc = nullptr, input_depth_view = vk::ImageView{};
    }
}

bool MakeCopyImage(u32 w, u32 h, vk::Format format, vk::ImageAspectFlags aspect, VkImage& image, VmaAllocation& alloc, vk::ImageView& view) {
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(device_of->GetAllocator(), &ci, &alloc_info, &image, &alloc, nullptr) != VK_SUCCESS) {
        image = VK_NULL_HANDLE, alloc = nullptr;
        return false;
    }
    const auto [r, v] = device_of->GetDevice().createImageView(
        {.image = vk::Image{image}, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = {aspect, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        vmaDestroyImage(device_of->GetAllocator(), image, alloc);
        image = VK_NULL_HANDLE, alloc = nullptr;
        return false;
    }
    view = v;
    return true;
}

bool EnsureInputs(u32 w, u32 h, vk::Format color_format, vk::Format depth_format) {
    if (input_color != VK_NULL_HANDLE && input_depth != VK_NULL_HANDLE && input_w == w && input_h == h && input_color_format == color_format && input_depth_format == depth_format) {
        return true;
    }
    if (input_color != VK_NULL_HANDLE || input_depth != VK_NULL_HANDLE) {
        // earlier frames may still read them; every queue must be left alone during the wait (Vulkan), so it holds the queue lock
        std::scoped_lock queue_lock{Core::Vk::queue_mutex};
        (void)device_of->GetDevice().waitIdle();
        DestroyInputs();
    }
    if (!MakeCopyImage(w, h, color_format, vk::ImageAspectFlagBits::eColor, input_color, input_color_alloc, input_color_view) ||
        !MakeCopyImage(w, h, depth_format, vk::ImageAspectFlagBits::eDepth, input_depth, input_depth_alloc, input_depth_view)) {
        DestroyInputs();
        return false;
    }
    input_w = w, input_h = h, input_color_format = color_format, input_depth_format = depth_format;
    return true;
}

/// This frame's colour and depth into our copies (the depth aspect only), both left in GENERAL
void CopyInputs(vk::CommandBuffer cmd, const Output::Frame& frame) {
    const std::array<vk::ImageMemoryBarrier2, 2> to_dst{{
        {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{input_color},
         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
        {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{input_depth},
         .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}},
    }};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(to_dst.size()), .pImageMemoryBarriers = to_dst.data()});
    const vk::ImageCopy color_region{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                     .extent = {input_w, input_h, 1}};
    const vk::ImageCopy depth_region{.srcSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
                                     .extent = {input_w, input_h, 1}};
    cmd.copyImage(frame.color.image, vk::ImageLayout::eGeneral, vk::Image{input_color}, vk::ImageLayout::eGeneral, color_region);
    cmd.copyImage(frame.depth.image, vk::ImageLayout::eGeneral, vk::Image{input_depth}, vk::ImageLayout::eGeneral, depth_region);
    Output::Barrier(cmd);
}

} // namespace

const std::string& Problem() {
    return problem;
}

void Destroy() {
    if (context_ok) {
        ffxFsr4V07DestroyContext(&context, nullptr);
        context_ok = false;
    }
    if (backend_ok) {
        ffxFsr4VkDestroyContext(reinterpret_cast<FfxFsr4VkContext*>(scratch.data()));
        backend_ok = false;
    }
    backend = {};
    in_flight.clear();
    DestroyInputs();
}

Start Create(const Core::Vk::Context& instance, u32 w, u32 h) {
    Destroy();
    device_of = &instance;
    problem.clear();
    if (!instance.IsFsr4Int8Supported()) {
        problem = "the GPU lacks the INT8 dot product / compute derivative support FSR 4 needs";
        return Start::Fault;
    }
    // as the Classic Engine's CreateBackend, the native model only (FFX_FSR4_MODEL_PRESET_NATIVE_AA: the packages ship it, the only one native AA loads)
    FfxFsr4V07AssetSet assets{};
    if (!ffxFsr4V07BuildAssetSet(FFX_FSR4_MODEL_PRESET_NATIVE_AA, w, h, &assets)) {
        problem = fmt::format("the output size {}x{} is not supported by the v07 model", w, h);
        return Start::Fault;
    }
    const std::string dir = AssetDir() + "/";
    std::array<std::vector<u8>, FFX_FSR4_VK_PASS_COUNT> code;
    std::vector<u8> initializer, weights;
    // their rule: tools/fsr4_optimize.sh puts fixed or faster passes into opt/; TLG_FSR4_OPT=0 keeps the originals
    const bool use_opt = Core::Diag::On("TLG_FSR4_OPT", true);
    u32 optimized = 0;
    bool missing = false;
    const auto load = [&](const char* name, std::vector<u8>& data) {
        if (use_opt && ReadFile(dir + "opt/" + name, data)) {
            ++optimized;
            return true;
        }
        if (ReadFile(dir + name, data)) {
            return true;
        }
        problem = "missing " + dir + name;
        missing = true;
        return false;
    };
    bool loaded = load(assets.pre, code[0]);
    for (u32 pass = 0; loaded && pass < FFX_FSR4_MODEL_PASS_COUNT; ++pass) {
        loaded = load(assets.model[pass], code[1 + pass]);
    }
    loaded = loaded && load(assets.post, code[13]) && load(assets.rcas, code[14]) && load(assets.spdAutoExposure, code[15]) &&
             load(assets.initializer, initializer) && load(assets.prePassWeights, weights);
    if (!loaded) {
        return missing ? Start::NoModel : Start::Fault;
    }
    if (initializer.size() != FFX_FSR4_V07_INITIALIZER_BYTES || weights.size() != FFX_FSR4_V07_PRE_PASS_WEIGHTS_BYTES) {
        problem = "the model weights have an unexpected size";
        return Start::Fault;
    }
    static const std::array<std::string, FFX_FSR4_VK_PASS_COUNT> entries = [] {
        std::array<std::string, FFX_FSR4_VK_PASS_COUNT> names;
        names.fill("main");
        for (u32 pass = 1; pass <= FFX_FSR4_MODEL_PASS_COUNT; ++pass) {
            names[pass] = "fsr4_model_v07_i8_pass" + std::to_string(pass);
        }
        return names;
    }();
    FfxFsr4VkCreateInfo ci{};
    ci.device = instance.GetDevice();
    ci.physicalDevice = instance.GetPhysicalDevice();
    for (u32 i = 0; i < FFX_FSR4_VK_PASS_COUNT; ++i) {
        if (code[i].size() % 4 != 0) {
            problem = "an FSR 4 SPIR-V file is invalid";
            return Start::Fault;
        }
        ci.shaders[i] = {reinterpret_cast<const uint32_t*>(code[i].data()), code[i].size(), entries[i].c_str()};
    }
    ci.modelInitializer = initializer.data();
    ci.modelInitializerSize = initializer.size();
    ci.prePassWeights = weights.data();
    ci.prePassWeightsSize = weights.size();
    scratch.assign(ffxFsr4VkGetScratchMemorySize(), 0);
    ci.scratchBuffer = scratch.data();
    ci.scratchBufferSize = scratch.size();
    ci.diagnostics = Core::Diag::On("TLG_FSR4_PROFILE", false, Core::Diag::Off::NotOne) ? FFX_FSR4_VK_DIAGNOSTIC_PASS_TIMINGS : 0u;
    if (const VkResult result = ffxFsr4VkCreateContext(&ci, &backend); result != VK_SUCCESS) {
        problem = fmt::format("the FSR 4 Vulkan backend could not be made ({})", static_cast<int>(result));
        backend = {};
        return Start::Fault;
    }
    backend_ok = true;
    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE; // native AA runs on the HDR scene colour
    desc.maxRenderSize = {(w + 7) & ~7u, (h + 7) & ~7u};
    desc.maxUpscaleSize = {(w + 7) & ~7u, (h + 7) & ~7u};
    ffxFsr4V07SetBackendInterface(&backend);
    const auto created = ffxFsr4V07CreateContext(&context, &desc.header, nullptr);
    ffxFsr4V07SetBackendInterface(nullptr);
    if (created != FFX_API_RETURN_OK) {
        problem = fmt::format("the FSR 4 provider context could not be made ({})", static_cast<int>(created));
        Destroy();
        return Start::Fault;
    }
    context_ok = true;
    LOG_INFO(Render_Vulkan, "vkb aa: FSR 4 v07 INT8 native model, {} tier, {}x{}{}", assets.tier, w, h,
             optimized != 0 ? fmt::format(", {} passes from {}opt/", optimized, dir) : std::string{});
    return Start::Ok;
}

bool Record(vk::CommandBuffer cmd, const Output::Frame& f) {
    if (!context_ok) {
        problem = "FSR 4 was not made";
        return false;
    }
    const u32 w = f.color.width, h = f.color.height;
    if (!EnsureInputs(w, h, f.color.format, f.depth.format)) {
        problem = "its input images could not be made";
        return false;
    }
    CopyInputs(cmd, f);
    const Output::Image color{.image = vk::Image{input_color}, .view = input_color_view, .width = w, .height = h};
    const Output::Image depth{.image = vk::Image{input_depth}, .view = input_depth_view, .width = w, .height = h};
    Retire();
    const u64 frame_id = next_frame_id++;
    VkResult begin = ffxFsr4VkBeginFrame(&backend, frame_id);
    // their rule: all provider frames busy, wait for the oldest (only one already submitted: the one being recorded cannot be waited for here)
    while (begin == VK_NOT_READY && !in_flight.empty() && in_flight.front().second <= Core::Vk::FrameWork::LastValue()) {
        Core::Vk::FrameWork::Wait(in_flight.front().second);
        Retire();
        begin = ffxFsr4VkBeginFrame(&backend, frame_id);
    }
    if (begin != VK_SUCCESS) {
        problem = fmt::format("no free FSR 4 provider frame ({})", static_cast<int>(begin));
        return false;
    }
    const u64 value = Core::Vk::FrameWork::RecordingValue();
    // their note: a frame begun must reach RetireFrame even when it records nothing, or every later BeginFrame fails
    const auto abandon = [&] { in_flight.emplace_back(frame_id, value); };
    constexpr VkAccessFlags read = VK_ACCESS_SHADER_READ_BIT;
    const std::array<std::pair<const Output::Image*, VkAccessFlags>, 4> images{{
        {&color, read},
        {&depth, read},
        {&f.motion, read},
        {&f.output, read | VK_ACCESS_SHADER_WRITE_BIT},
    }};
    static constexpr std::array<const char*, 4> names{"colour", "depth", "motion", "output"};
    for (u32 i = 0; i < images.size(); ++i) {
        if (const VkResult result = Register(*images[i].first, images[i].second); result != VK_SUCCESS) {
            problem = fmt::format("FSR 4 image registration failed ({}, {})", names[i], static_cast<int>(result));
            abandon();
            return false;
        }
    }
    const auto resource = [](const Output::Image& image, u32 format, u32 state) {
        FfxApiResource r{};
        r.resource = reinterpret_cast<void*>(static_cast<VkImageView>(image.view));
        r.description.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        r.description.format = format;
        r.description.width = image.width;
        r.description.height = image.height;
        r.description.depth = 1;
        r.description.mipCount = 1;
        r.state = state;
        return r;
    };
    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = reinterpret_cast<void*>(static_cast<VkCommandBuffer>(cmd));
    d.color = resource(color, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.depth = resource(depth, FFX_SURFACE_FORMAT_R32_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = resource(f.motion, FFX_SURFACE_FORMAT_R16G16_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.output = resource(f.output, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    // the jitter sign rule of the Classic Engine (the renderer up to v0.99.3) for FSR 4 (its RecordFsr4: the same convention as FSR 3, flipped by the menu's invert setting)
    const auto& settings = TlgSettings::Get();
    const float sign = settings.fsr4_invert_jitter.load() ? -1.0f : 1.0f;
    d.jitterOffset = {sign * f.jitter[0], sign * f.jitter[1]};
    d.motionVectorScale = {1.0f, 1.0f}; // render pixels; the provider divides by the render size
    d.renderSize = {f.color.width, f.color.height};
    d.upscaleSize = {f.output.width, f.output.height};
    d.enableSharpening = f.sharpness > 0.0f;
    d.sharpness = f.sharpness;
    d.enableAutoExposure = settings.fsr4_auto_exposure.load();
    d.frameTimeDelta = f.frame_ms;
    d.preExposure = 1.0f;
    d.reset = f.reset;
    const Output::Lens lens = Output::LensOf(f);
    d.cameraNear = lens.near_plane;
    d.cameraFar = lens.far_plane;
    d.cameraFovAngleVertical = lens.fov;
    d.viewSpaceToMetersFactor = 1.0f;
    if (const auto result = ffxFsr4V07Dispatch(&context, &d.header); result != FFX_API_RETURN_OK) {
        problem = fmt::format("the FSR 4 dispatch failed ({})", static_cast<int>(result));
        abandon();
        return false;
    }
    in_flight.emplace_back(frame_id, value);
    problem.clear();
    return true;
}

} // namespace Core::Vkb::Fsr4
