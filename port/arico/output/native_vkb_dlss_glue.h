// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include "base/types.h"
#include "arico/output/native_vkb_fg_camera.h"
#include "arico/vk/vk_common.h"

/// F1d: the DLSS wrapper (arico/output/video_core/renderer_vulkan/vk_dlss.h: tlg_dlss.dll + NVIDIA's nvngx_dlss.dll next to the executable) used by our
/// backend. Only native_vkb_dlss_glue.cpp includes its header.
namespace Core::Vkb::DlssGlue {

using Image = Output::Image;

/// the DLLs present (Dlss::Get) and live AA switching on, TLG_VKB_AA=dlaa or TLG_VKB_FG=dlss: NGX is set up with our instance
[[nodiscard]] bool Wanted();
/// live AA switching (the in-game Anti-aliasing row): on unless TLG_VKB_AA_LIVE=0
[[nodiscard]] bool LiveAaSwitch();
/// F2b G5: frame generation follows the in-game menu live (tlg.ini frame_generation, read each call; off at a 30 FPS game rate); TLG_VKB_FG_LIVE=0: the
/// old way, the start's TLG_VKB_FG only. DLSS-G is asked for at device creation whenever the DLLs are there (vk_dlss.cpp), so it can come on later.
[[nodiscard]] bool LiveFgSwitch();
/// F2: DLSS frame generation chosen (menu 1, or TLG_VKB_FG=dlss) and the DLLs present
[[nodiscard]] bool FgWanted();
/// F2: FSR frame generation chosen (menu 2, or TLG_VKB_FG=fsr; AMD FSR 3, vkb_fsr_fg.h; needs no DLSS)
[[nodiscard]] bool FsrFgWanted();
/// F2b G5: the card and driver can run DLSS frame generation (the menu greys DLSS out otherwise)
[[nodiscard]] bool FgSupported();
/// F2b G5: frees the DLSS-G feature after frame generation went off (`device` idles first)
void FgRelease(vk::Device device);
/// F2: either kind of frame generation: the AA keeps the depth and motion for it
[[nodiscard]] bool AnyFgWanted();
/// Issue 99: Wanted, and the bridge and NGX came up with our device (Dlss::Available, known once Initialize ran). False: `why` says what is wrong.
[[nodiscard]] bool Usable(std::string& why);
/// Our instance and device creation (only when Wanted): what NGX needs
void AppendInstanceExtensions(std::vector<const char*>& enabled);
void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical, std::vector<const char*>& enabled);
void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device);
/// DLAA (DLSS at the render size) or, issue 188, DLSS upscaling (`output` larger than `color`): a feature made on first use or a change of the sizes, the HDR
/// input or the player's DLSS preset (tlg.ini dlss_preset, as RecordMl of the Classic Engine, the renderer up to v0.99.3; `device` idles first), then evaluated into `output`. It reads
/// color, depth, motion, output (views), jitter, reset, hdr, frame_ms and sharpness; `hdr`: the input is the HDR scene colour (native AA at the combine); false: the game's finished 8-bit frame (the upscale). False: failed.
bool Run(vk::Device device, vk::CommandBuffer cmd, const Output::Frame& frame);
/// DLSS Ray Reconstruction can run here (card, driver, nvngx_dlssd.dll)
[[nodiscard]] bool ReconstructAvailable();

/// Issue 99: frees the DLAA feature after DLAA handed over to another AA (`device` idles first: submitted work may still use it)
void Release(vk::Device device);

/// F2: DLSS frame generation: one image (`output`) between the previous finished frame and `color` (the finished frame with the interface), from the render depth and
/// the motion (render pixels, previous - current). FgCreate on the first use and a change of the output size, format or the render (depth / motion) size (`device`
/// idles first). F2b: `no_interface` the finished frame before the interface (empty: none), `camera` the frame's camera (null: the bridge's
/// stand-in). It also reads reset and hdr.
[[nodiscard]] bool FgAvailable();
bool FgCreate(vk::Device device, vk::CommandBuffer cmd, u32 width, u32 height, vk::Format format, u32 render_width, u32 render_height);
bool FgEvaluate(vk::CommandBuffer cmd, const Output::Frame& frame);

} // namespace Core::Vkb::DlssGlue
