// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/vkb_reflex.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/output/native_vkb_dlss_glue.h"
#include "platform/settings/tlg_settings.h"

namespace VkbVulkan::Reflex {
namespace {

std::mutex mutex; ///< with the swapchain: every call that names it, and its making and going
VkDevice device = VK_NULL_HANDLE;
VkSwapchainKHR swapchain = VK_NULL_HANDLE; ///< under `mutex`
VkSemaphore semaphore = VK_NULL_HANDLE;    ///< the sleep's timeline semaphore
bool supported = false;
int applied = -1;    ///< the mode set on the current swapchain (-1: none yet), under `mutex`
u64 sleep_value = 0; ///< the last value a sleep was asked to signal, under `mutex`
u32 skip_sleeps = 0; ///< ticks left without the sleep after a timeout, under `mutex`
std::atomic<bool> active{false};
std::atomic<u64> frame_counter{0}, sim_id{0}, render_id{0}, last_flip{0};
/// the two FrameData sides (and room for more) with the tick that filled them
struct FdId {
    std::atomic<u64> fd{0}, id{0};
};
std::array<FdId, 4> fd_ids{};
std::atomic<u32> fd_next{0};
std::atomic<u64> c_sleeps{0}, c_sleep_us{0}, c_sleep_us_max{0}, c_sleep_timeouts{0}, c_sleep_failed{0}, c_mode_sets{0}, c_markers{0}, c_presents{0},
    c_flips_without_id{0}, c_render_unknown_fd{0}, c_released_waits{0}, c_sleeps_skipped{0};
const VkSwapchainLatencyCreateInfoNV create_next{.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV, .pNext = nullptr, .latencyModeEnable = VK_TRUE};

/// The player's NVIDIA Reflex (tlg.ini nvidia_reflex, TLG_REFLEX wins at start; live): 0 off, 1 on, 2 on + the driver's clock boost. DLSS frame generation
/// needs it: on at least while that runs, whatever the choice.
int WantedMode() {
    const int chosen = std::clamp(TlgSettings::Get().nvidia_reflex.load(std::memory_order_relaxed), 0, 2);
    return std::max(chosen, Core::Vkb::DlssGlue::FgWanted() ? 1 : 0);
}

void Mark(VkLatencyMarkerNV marker, u64 id) {
    if (id == 0 || !active.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (swapchain == VK_NULL_HANDLE) {
        return;
    }
    const VkSetLatencyMarkerInfoNV info{.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .pNext = nullptr, .presentID = id, .marker = marker};
    VULKAN_HPP_DEFAULT_DISPATCHER.vkSetLatencyMarkerNV(device, swapchain, &info);
    c_markers.fetch_add(1, std::memory_order_relaxed);
}

/// A sleep's waiter let go (its swapchain goes: the driver will not signal it any more)
void ReleaseWaiterLocked() {
    if (semaphore == VK_NULL_HANDLE || sleep_value == 0) {
        return;
    }
    u64 now = 0;
    if (VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSemaphoreCounterValue(device, semaphore, &now) == VK_SUCCESS && now < sleep_value) {
        const VkSemaphoreSignalInfo signal{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .pNext = nullptr, .semaphore = semaphore, .value = sleep_value};
        VULKAN_HPP_DEFAULT_DISPATCHER.vkSignalSemaphore(device, &signal);
        c_released_waits.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

void Init(vk::Device device_, bool supported_) {
    device = static_cast<VkDevice>(device_);
    supported = supported_;
    if (!supported) {
        LOG_INFO(Render_Vulkan, "vkb reflex: not available (VK_NV_low_latency2 / VK_KHR_present_id missing)");
        TlgSettings::ConfigureNvidiaReflexSupport(false);
        return;
    }
    const VkSemaphoreTypeCreateInfo type{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .pNext = nullptr, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                                         .initialValue = 0};
    const VkSemaphoreCreateInfo ci{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type, .flags = 0};
    if (VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateSemaphore(device, &ci, nullptr, &semaphore) != VK_SUCCESS) {
        semaphore = VK_NULL_HANDLE;
        supported = false;
        LOG_ERROR(Render_Vulkan, "vkb reflex: off, its semaphore could not be made");
        TlgSettings::ConfigureNvidiaReflexSupport(false);
        return;
    }
    TlgSettings::ConfigureNvidiaReflexSupport(true);
    LOG_INFO(Render_Vulkan, "vkb reflex: available (NVIDIA Reflex setting {}; on in any case while DLSS frame generation runs)",
             TlgSettings::Get().nvidia_reflex.load());
}

bool Supported() {
    return supported;
}

const void* SwapchainCreateNext() {
    return supported ? &create_next : nullptr;
}

void SwapchainMade(vk::SwapchainKHR made) {
    if (!supported) {
        return;
    }
    std::scoped_lock lock{mutex};
    swapchain = static_cast<VkSwapchainKHR>(made);
    applied = -1; // the mode goes onto the new swapchain at the next tick
}

void SwapchainGone() {
    if (!supported) {
        return;
    }
    std::scoped_lock lock{mutex};
    ReleaseWaiterLocked();
    swapchain = VK_NULL_HANDLE;
}

void SimStart() {
    if (!supported) {
        return;
    }
    const int mode = WantedMode();
    u64 wait_value = 0;
    {
        std::scoped_lock lock{mutex};
        if (swapchain == VK_NULL_HANDLE) {
            active.store(false, std::memory_order_relaxed);
            return;
        }
        if (mode != applied) {
            const VkLatencySleepModeInfoNV info{.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, .pNext = nullptr, .lowLatencyMode = mode > 0 ? VK_TRUE : VK_FALSE,
                                                .lowLatencyBoost = mode == 2 ? VK_TRUE : VK_FALSE, .minimumIntervalUs = 0};
            const VkResult result = VULKAN_HPP_DEFAULT_DISPATCHER.vkSetLatencySleepModeNV(device, swapchain, &info);
            if (applied >= 0 || mode > 0) {
                LOG_INFO(Render_Vulkan, "vkb reflex: low latency {}{} ({})", mode > 0 ? "on" : "off", mode == 2 ? " with boost" : "", vk::to_string(vk::Result{result}));
            }
            applied = mode;
            TlgSettings::Get().nvidia_reflex_running = result == VK_SUCCESS ? mode : 0; // what the menu shows
            c_mode_sets.fetch_add(1, std::memory_order_relaxed);
        }
        if (mode == 0) {
            active.store(false, std::memory_order_relaxed);
            return;
        }
        if (skip_sleeps > 0) { // after a timeout (no frames reach the driver: a load, a menu without presents) the ticks run free for a while
            --skip_sleeps;
            c_sleeps_skipped.fetch_add(1, std::memory_order_relaxed);
        } else {
            const VkLatencySleepInfoNV info{.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, .pNext = nullptr, .signalSemaphore = semaphore, .value = sleep_value + 1};
            if (VULKAN_HPP_DEFAULT_DISPATCHER.vkLatencySleepNV(device, swapchain, &info) == VK_SUCCESS) {
                wait_value = ++sleep_value;
            } else {
                c_sleep_failed.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    active.store(true, std::memory_order_relaxed);
    if (wait_value != 0) {
        const auto t0 = std::chrono::steady_clock::now();
        const VkSemaphoreWaitInfo wait{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .pNext = nullptr, .flags = 0, .semaphoreCount = 1, .pSemaphores = &semaphore,
                                       .pValues = &wait_value};
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkWaitSemaphores(device, &wait, 50'000'000ull) == VK_TIMEOUT) { // 50 ms: a tick is never held longer
            c_sleep_timeouts.fetch_add(1, std::memory_order_relaxed);
            std::scoped_lock lock{mutex};
            skip_sleeps = 120; // then about two seconds of ticks without the sleep
        }
        const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        c_sleeps.fetch_add(1, std::memory_order_relaxed);
        c_sleep_us.fetch_add(us, std::memory_order_relaxed);
        if (us > c_sleep_us_max.load(std::memory_order_relaxed)) {
            c_sleep_us_max.store(us, std::memory_order_relaxed);
        }
    }
    const u64 id = frame_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    sim_id.store(id, std::memory_order_relaxed);
    Mark(VK_LATENCY_MARKER_SIMULATION_START_NV, id);
    Mark(VK_LATENCY_MARKER_INPUT_SAMPLE_NV, id); // the tick's update reads the pad right after
}

void SimEnd() {
    Mark(VK_LATENCY_MARKER_SIMULATION_END_NV, sim_id.load(std::memory_order_relaxed));
}

void NoteFrameData(u64 frame_data) {
    if (!active.load(std::memory_order_relaxed)) {
        return;
    }
    FdId& slot = fd_ids[fd_next.fetch_add(1, std::memory_order_relaxed) % fd_ids.size()];
    slot.fd.store(0, std::memory_order_relaxed);
    slot.id.store(sim_id.load(std::memory_order_relaxed), std::memory_order_relaxed);
    slot.fd.store(frame_data, std::memory_order_release);
}

void RenderBegin(u64 frame_data) {
    if (!active.load(std::memory_order_relaxed)) {
        return;
    }
    u64 id = 0;
    for (const FdId& slot : fd_ids) {
        if (slot.fd.load(std::memory_order_acquire) == frame_data) {
            id = std::max(id, slot.id.load(std::memory_order_relaxed));
        }
    }
    if (id == 0) {
        c_render_unknown_fd.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (id > render_id.load(std::memory_order_relaxed)) { // once per frame: an extra frame of the same FrameData starts nothing new
        render_id.store(id, std::memory_order_relaxed);
        Mark(VK_LATENCY_MARKER_RENDERSUBMIT_START_NV, id);
    }
}

u64 Flip() {
    if (!active.load(std::memory_order_relaxed)) {
        return 0;
    }
    const u64 id = render_id.load(std::memory_order_relaxed);
    if (id == 0 || id <= last_flip.load(std::memory_order_relaxed)) {
        c_flips_without_id.fetch_add(1, std::memory_order_relaxed);
        return 0; // present ids only grow: an image of a frame already flipped carries none
    }
    last_flip.store(id, std::memory_order_relaxed);
    Mark(VK_LATENCY_MARKER_RENDERSUBMIT_END_NV, id);
    return id;
}

void PresentStart(u64 id) {
    Mark(VK_LATENCY_MARKER_PRESENT_START_NV, id);
}

void PresentEnd(u64 id) {
    if (id != 0) {
        c_presents.fetch_add(1, std::memory_order_relaxed);
    }
    Mark(VK_LATENCY_MARKER_PRESENT_END_NV, id);
}

u64 SubmitId() {
    return active.load(std::memory_order_relaxed) ? render_id.load(std::memory_order_relaxed) : 0;
}

nlohmann::json Report() {
    const u64 sleeps = c_sleeps.load();
    return {{"supported", supported},
            {"active", active.load()},
            {"mode", supported ? WantedMode() : 0},
            {"setting", TlgSettings::Get().nvidia_reflex.load()},
            {"frames", frame_counter.load()},
            {"sleeps", sleeps},
            {"sleep_us_mean", sleeps ? static_cast<double>(c_sleep_us.load()) / static_cast<double>(sleeps) : 0.0},
            {"sleep_us_max", c_sleep_us_max.load()},
            {"sleep_timeouts", c_sleep_timeouts.load()},
            {"sleep_failed", c_sleep_failed.load()},
            {"sleeps_skipped", c_sleeps_skipped.load()},
            {"mode_sets", c_mode_sets.load()},
            {"markers", c_markers.load()},
            {"presents_with_id", c_presents.load()},
            {"flips_without_id", c_flips_without_id.load()},
            {"render_unknown_frame_data", c_render_unknown_fd.load()},
            {"released_waits", c_released_waits.load()}};
}

} // namespace VkbVulkan::Reflex
