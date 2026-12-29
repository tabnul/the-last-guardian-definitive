// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: in-game settings menu (Dear ImGui), drawn by the presenter into the swapchain image
// after the game frame, at display resolution. Insert (keyboard) or R3+L2 (gamepad) opens it;
// while it is open the game gets no pad/keyboard input. Settings live in tlg_settings.h.

#pragma once

#include <string>
#include <vector>
#include "base/types.h"
#include "arico/output/menu_layer.h"
#include "arico/vk/vk_common.h"

union SDL_Event;
struct SDL_Window;

#include <mutex>
#include "tlg_perf_stats.h"

namespace TlgOverlay {

using Device = Core::Output::MenuDevice;
/// Present thread, once: the ImGui context and its Vulkan backend. The performance items that read the device (GPU, VRAM) stay
/// empty until SetStatsDevice.
void Init(const Device& device, vk::Format format, u32 image_count);
/// VKB: the swapchain's image format changed (HDR on or off): the overlay's pipeline is made again for it. Present thread, with no overlay draw in flight
/// (the caller waited for the device).
void SetColorFormat(vk::Format format);
/// The GPU name and video memory figures of the performance overlay
void SetStatsDevice(TlgPerfStats::Device device);
/// VKB: the lock every submission to the graphics queue holds, for the overlay's own font atlas uploads (ImGui submits and waits on the queue
/// itself). Every presenter sets its own, before Init.
void SetQueueMutex(std::mutex* mutex);

/// Window thread, for every SDL event: true when the menu consumed it.
bool HandleEvent(const SDL_Event& event);
/// Turns SDL text input on while the menu edits a value (window thread, once per poll).
void UpdateTextInput(SDL_Window* window);

/// Whether anything is drawn this frame (menu open or FPS counter on).
bool Visible();

/// Present thread, before Render: where the game picture lands in the window (letterbox bars
/// when the window's shape differs from the render resolution's).
void SetPicture(s32 x, s32 y, u32 width, u32 height);

/// Present thread: draws into `view` (layout ColorAttachmentOptimal).
void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent);
/// Frame generation: the presenter marks the generated images it presents, so the counter shows real frames and frames on screen apart
void SetPresentingGenerated(bool generated);
/// Frame generation: which one runs, with its version, for the "Frame gen" line ("DLSS", "FSR 3.1.4"; a string literal: it is kept, not copied)
void SetFrameGenerationName(const char* name);
/// VKB: the engine-to-Vulkan backend's AA (or upscaler) ran on a game frame, under `name` as the overlay's upscaler line names it (any thread; a string
/// literal). The line shows it while such frames came in the last half second, else "Native"
void NoteBackendAa(const char* name);

/// A short message at the top of the screen for `seconds` (any thread), e.g. an input mode change.
void Notice(const std::string& text, float seconds);
/// Photo mode screenshot: Cross (photo mode) or Print Screen asks; the presenter takes the request
/// once and saves the next presented frame (render resolution, no overlay) as a PNG.
bool TakeScreenshotRequest();
/// The game's pause menu opened or closed (shows the quit hint).
void SetPauseMenu(bool open);
bool PauseMenuOpen();

/// The menu is open: the game's input is held neutral.
bool CapturesInput();

/// Pad thread: the buttons the game reads now (PS4 pad bits), for the photo mode buttons.
void SetGameButtons(u32 buttons);

/// A toast in the bottom-right corner, kinds 4 to 11: our dev tools' messages.
void SaveToast(int kind);

} // namespace TlgOverlay
