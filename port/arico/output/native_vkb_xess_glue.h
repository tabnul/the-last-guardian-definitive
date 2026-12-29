// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include "arico/output/output_frame.h"

/// XeSS native AA in Arico Engine: the XeSS wrapper (arico/output/video_core/renderer_vulkan/vk_xess.h: Intel's libxess.dll next to the executable,
/// Windows only) used by our backend, as DlssGlue uses the DLSS wrapper. Only
/// native_vkb_xess_glue.cpp includes its header. On Linux the wrapper is a stub (no library): nothing here ever runs there.
namespace Core::Vkb::XessGlue {

/// TLG_VKB_XESS: unset or 1 = a chosen XeSS runs as XeSS native AA; 0 = the old way (XeSS is not set up, a chosen XeSS is handed to FSR 3.1 with a notice)
[[nodiscard]] bool Switch();
/// The switch on and libxess.dll present (Xess::Get): XeSS is set up with our instance and device
[[nodiscard]] bool Wanted();
/// Wanted, and XeSS came up with our device (known once Initialize ran). False: `why` says what is wrong, in plain words.
[[nodiscard]] bool Usable(std::string& why);
/// Our instance and device creation (only when Wanted): what XeSS needs. `DeviceExtensionsRefused`: the device could not take all of them (XeSS stays off).
void AppendInstanceExtensions(std::vector<const char*>& enabled);
void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical, std::vector<const char*>& wanted);
void DeviceExtensionsRefused(const std::string& why);
/// Right before vkCreateDevice: XeSS sets / appends the features it needs on the chain that starts at `features2`; returns the chain head for DeviceCreateInfo::pNext
void* AppendDeviceFeatures(vk::Instance instance, vk::PhysicalDevice physical, void* features2);
void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device);
/// XeSS from the render size (`color`) to the output size (`output`; equal = native AA, else the upscale at the game's enlarge pass, issue 188); `hdr`: the
/// colour is the HDR scene colour (false: the game's 8-bit frame read as sRGB). A context made on first use or a change of sizes or `hdr` (`device` idles
/// first), then run into `output`. The inputs are in GENERAL and are left in GENERAL (XeSS reads them in SHADER_READ_ONLY_OPTIMAL: moved there and back
/// here); the output is in GENERAL. It reads color, depth, motion, output (views), jitter, reset and hdr. False: failed, `why` says which step.
bool Run(vk::Device device, vk::CommandBuffer cmd, const Output::Frame& frame, std::string& why);
/// Forgets the XeSS setup after XeSS handed over or the menu switched away (as the Classic Engine's ReleaseFeature: no GPU object is freed; the next Run makes a fresh
/// context after a device-wide wait)
void Release();

} // namespace Core::Vkb::XessGlue
