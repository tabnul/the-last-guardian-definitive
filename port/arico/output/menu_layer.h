// SPDX-License-Identifier: GPL-2.0-or-later
// What the output code asks of the port's own menu, dialogs and counters: draw them over the finished picture, and tell the player something. They live in ui/, which hands
// itself in here.
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "arico/vk/vk_common.h"
#include "base/types.h"

namespace Core::Output {

/// The device as plain handles.
struct MenuDevice {
    u32 api_version{};
    vk::Instance instance{};
    vk::PhysicalDevice physical_device{};
    vk::Device device{};
    u32 queue_family{};
    vk::Queue queue{};
};

/// What the performance overlay tells about the device
struct MenuDeviceFigures {
    std::string name;
    std::function<bool()> can_report_memory;
    std::function<uint64_t()> memory_used;   ///< bytes of device-local memory in use
    std::function<uint64_t()> memory_budget; ///< the driver's budget of those heaps now
};

/// As it stands: there is no menu, nothing is drawn or said. Nothing here is asked for a draw of the game: at most a few times for each picture that is shown.
struct MenuLayer {
    virtual ~MenuLayer() = default;

    // Once, when the presenter is made, in this order
    /// The lock every submission to the graphics queue holds, for the menu's own font uploads (it submits and waits on the queue itself)
    virtual void SetQueueMutex(std::mutex* /*mutex*/) {}
    virtual void Init(const MenuDevice& /*device*/, vk::Format /*format*/, u32 /*image_count*/) {}
    virtual void SetStatsDevice(MenuDeviceFigures /*device*/) {}
    /// The "RAM stats" line and the warnings about RAM
    virtual void StartRamWatch(bool /*line_every_5s*/) {}

    // Present thread
    /// The swapchain's image format changed (HDR on or off), with none of the menu's drawing in flight
    virtual void SetColorFormat(vk::Format /*format*/) {}
    /// Where the game picture lands in the window (letterbox bars when their shapes differ); before Render
    virtual void SetPicture(s32 /*x*/, s32 /*y*/, u32 /*width*/, u32 /*height*/) {}
    /// Whether anything is drawn for this picture
    [[nodiscard]] virtual bool Visible() { return false; }
    /// Draws into `view` (layout ColorAttachmentOptimal)
    virtual void Render(vk::CommandBuffer /*cmdbuf*/, vk::ImageView /*view*/, vk::Extent2D /*extent*/) {}
    /// The player asked for a screenshot; true once for each request
    [[nodiscard]] virtual bool TakeScreenshotRequest() { return false; }
    /// Whether the picture being presented is one frame generation made
    virtual void SetPresentingGenerated(bool /*generated*/) {}
    /// Which frame generation runs, with its version ("" for none; a string literal: it is kept, not copied)
    virtual void SetFrameGenerationName(const char* /*name*/) {}
    /// The menu is open and takes the player's input
    [[nodiscard]] virtual bool CapturesInput() { return false; }

    // Any thread
    /// The antialiasing or upscaler of a game frame, as the performance overlay names it (a string literal). Once for each game frame
    virtual void NoteBackendAa(const char* /*name*/) {}
    /// A short message at the top of the screen
    virtual void Notice(const std::string& /*text*/, float /*seconds*/) {}
    /// A message in the bottom-right corner, kinds 4 to 11 (screenshots, videos and our dev tools)
    virtual void SaveToast(int /*kind*/) {}
};

/// Set once before the presenter is made; null puts the "nothing" object back. The object must live as long as the game runs
void SetMenuLayer(MenuLayer* menu);

namespace Detail {
extern MenuLayer* menu_layer;
}
[[nodiscard]] inline MenuLayer& Menu() { return *Detail::menu_layer; }

} // namespace Core::Output
