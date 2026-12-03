// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/vkb_core/vkb_device.h"

#include <array>
#include <cstdlib>
#include <memory>
#include <string>
#include "common/assert.h"
#include "common/logging/log.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_host_import.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_resource_pool.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"
#include "native/vkb_core/profile.h"
#include "tlg_settings.h"

namespace Core::Vkb::Device {
namespace {

/// The old port's pipeline cache heap sizes
constexpr std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

const VkbVulkan::Instance* g_instance = nullptr;
VkbVulkan::Scheduler* g_scheduler = nullptr;
std::unique_ptr<VkbVulkan::DescriptorHeap> g_desc_heap;
VkbShader::Profile g_profile{};

/// The normal renderer's memory and readback switches (in-game Performance rows, launcher Advanced settings) tune its texture cache,
/// buffer cache and copying back of GPU writes, which this backend does not have: a texture or buffer of ours lives exactly as long as the
/// engine's object, the GPU uses the game's memory in place (GPU pool or host import), and the engine's own read-backs (native_readbacks)
/// wait for the GPU through our calls, with no switch of these. Principle 5: the ones changed from their default
/// are named once at start instead of being ignored silently. Info level: an expected state, not a fault.
void NoteUnusedRendererSwitches() {
    std::string list;
    const auto add = [&list](const std::string& item) { list += (list.empty() ? "" : ", ") + item; };
    struct EnvDefault {
        const char* name;
        const char* def; ///< the value the launcher passes or the normal renderer assumes when unset; null: any value is a change
    };
    static constexpr EnvDefault env_switches[] = {
        {"TLG_READBACKS", "2"},          {"TLG_DEFERRED_READBACK", "1"}, {"TLG_RB_HOT", "1"},       {"TLG_FAST_READ_FAULT", "1"},
        {"TLG_READBACK_LINEAR", "1"},    {"TLG_STALE_READBACK", "0"},    {"TLG_GC_BATCH_DOWNLOAD", "0"}, {"TLG_ASYNC_FENCES", "0"},
        {"TLG_BUFFER_READBACK_BATCH_MB", nullptr},
    };
    for (const EnvDefault& e : env_switches) {
        const char* v = std::getenv(e.name);
        if (v != nullptr && *v != 0 && (e.def == nullptr || std::string(v) != e.def)) {
            add(std::string(e.name) + "=" + v);
        }
    }
    const auto& s = TlgSettings::Get();
    if (s.texture_cleanup) add("texture_cleanup=1");
    if (!s.keep_gpu_textures) add("keep_gpu_textures=0");
    if (!s.arena_release) add("arena_release=0");
    if (!s.gc_live_budget) add("gc_live_budget=0");
    if (s.readback_batch != 0) add("readback_batch=" + std::to_string(s.readback_batch.load()));
    if (!list.empty()) {
        LOG_INFO(Render_Vulkan, "vkb: not used by the Vulkan backend (it has no texture cache, buffer cache or copying back of GPU writes: textures "
                                "and buffers live as long as the game's own objects, the GPU uses the game's memory in place, and the game's "
                                "own read-backs wait through the backend's calls): {}", list);
    }
}

} // namespace

void Init(const VkbVulkan::Instance& instance, VkbVulkan::Scheduler& scheduler) {
    g_instance = &instance;
    g_scheduler = &scheduler;
    g_desc_heap = std::make_unique<VkbVulkan::DescriptorHeap>(instance, scheduler.GetMasterSemaphore(), DescriptorHeapSizes);
    g_profile = VideoCore::Vkb::ProfileFor(instance);
    if (const char* e = std::getenv("TLG_VKB_LEAF_AO"); e != nullptr && *e != 0) { // the old switch of this look option
        LOG_WARNING(Render_Vulkan, "TLG_VKB_LEAF_AO={} is not read any more: use TLG_LEAF_AO (same form) or the Extras setting Realistic tree shade", e);
    }
    VkbVulkan::GpuPool::Setup(instance); // before the game has memory: the guest pool may become our memory (TLG_VKB_GPU_POOL)
    NoteUnusedRendererSwitches();
}

bool Ready() noexcept {
    return g_instance != nullptr;
}

const VkbVulkan::Instance& Instance() {
    ASSERT_MSG(g_instance != nullptr, "vkb device: used before the backend's presenter made it");
    return *g_instance;
}

VkbVulkan::Scheduler& Scheduler() {
    ASSERT_MSG(g_scheduler != nullptr, "vkb device: used before the backend's presenter made it");
    return *g_scheduler;
}

VkbVulkan::DescriptorHeap& DescHeap() {
    ASSERT_MSG(g_desc_heap != nullptr, "vkb device: used before the backend's presenter made it");
    return *g_desc_heap;
}

const VkbShader::Profile& Profile() {
    return g_profile;
}

} // namespace Core::Vkb::Device
