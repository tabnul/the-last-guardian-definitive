// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/vk/vk_common.h"

/// F2b G4b: NVIDIA Reflex low latency through VK_NV_low_latency2 (with VK_KHR_present_id), as NVIDIA's DLSS-FG guide recommends.
///
/// One id per game frame (the simulation tick, our main loop native_frame.cpp LoopBody) follows the frame through the engine: the tick's SceneDraw task
/// fills one of the two FrameData sides (native_scene_draw.cpp SceneDrawTask), the render thread's RenderFrame renders that FrameData (A4d, native_render_frame.cpp
/// DynamicResources), its flip reaches the presenter (PrepareFrame) and the present carries the id (VkPresentIdKHR). Markers: SIMULATION_START / INPUT_SAMPLE at
/// the tick's top (after the latency sleep), SIMULATION_END after the tick's update, RENDERSUBMIT_START at RenderFrame, RENDERSUBMIT_END at the flip,
/// PRESENT_START / PRESENT_END around the real frame's present (a generated or repeated image carries no id). The backend's GPU submissions carry the id of the
/// frame the render thread is on (VkLatencySubmissionPresentIdNV).
///
/// The sleep (vkLatencySleepNV, then a wait on its timeline semaphore) is at the tick's top on the game's main thread: the driver holds the next tick back so
/// the game does not run ahead of the GPU (input read later, less delay). The player's NVIDIA Reflex setting (tlg.ini nvidia_reflex, TLG_REFLEX at start) picks
/// off, on or on + the driver's clock boost, live; while DLSS frame generation runs it is on whatever the choice. The extensions are asked for whenever the
/// card has them, so the setting can change while the game runs. The swapchain is made again on the present thread: every Reflex call holds one lock with it,
/// and a waiter is released when it goes.
namespace VkbVulkan::Reflex {

/// After device creation; `supported`: both extensions and the present id feature are on (device_hooks.cpp asks for them whenever the card has them)
void Init(vk::Device device, bool supported);
[[nodiscard]] bool Supported();
/// Swapchain creation: the pNext (VkSwapchainLatencyCreateInfoNV) when supported, else null; then the handle made, or about to be destroyed
[[nodiscard]] const void* SwapchainCreateNext();
void SwapchainMade(vk::SwapchainKHR swapchain);
void SwapchainGone();

/// The game's main thread, the top of a tick: the mode applied (a change), the latency sleep, a new frame id, SIMULATION_START / INPUT_SAMPLE
void SimStart();
/// After the tick's update (its SceneDraw task has run)
void SimEnd();
/// SceneDraw task: `frame_data` now holds the snapshot of this tick
void NoteFrameData(u64 frame_data);
/// The render thread at RenderFrame (A4d): RENDERSUBMIT_START for the frame `frame_data` holds (once per id)
void RenderBegin(u64 frame_data);
/// The flip of the frame (PrepareFrame): RENDERSUBMIT_END; the id the present carries (0: none: Reflex off, or an image of an id already flipped)
[[nodiscard]] u64 Flip();
/// The present thread around the real frame's vkQueuePresentKHR (id from Flip; 0: nothing)
void PresentStart(u64 id);
void PresentEnd(u64 id);
/// The id the backend's GPU submissions carry now (0: none)
[[nodiscard]] u64 SubmitId();
[[nodiscard]] nlohmann::json Report();

} // namespace VkbVulkan::Reflex
