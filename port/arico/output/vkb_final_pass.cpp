// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project, tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/vkb_final_pass.h"

#include "platform/settings/tlg_settings.h"

namespace Core::Vkb::Output {

void FinalPass::Create(vk::Device device, vk::Format sdr_format, vk::Format hdr_format) {
    sdr_pass.Create(device, sdr_format);
    hdr_pass.Create(device, hdr_format); // always: the screen's HDR support is asked again at every swapchain rebuild (another monitor)
}

void FinalPass::TakeSettings(const Frame& frame) {
    settings.srgb_input = frame.color_linear ? 0u : 1u;
    // HDR: the pass hands the game's PQ signal on unchanged (no gamma, no colour adjustments), into the 10-bit frame
    settings.hdr = frame.hdr ? 1u : 0u;
    // the menu's colour adjustments (SDR only, as their presenter)
    TlgSettings::ReloadIfRequested(); // the in-game menu and the launcher change tlg.ini live
    const auto& graphics = TlgSettings::Get();
    settings.color_adjust = graphics.color_adjust && !frame.hdr ? 1u : 0u;
    settings.brightness = graphics.brightness;
    settings.contrast = graphics.contrast;
    settings.saturation = graphics.saturation;
    settings.user_gamma = graphics.color_gamma;
}

void FinalPass::Render(vk::CommandBuffer cmd, const Frame& frame) {
    (frame.hdr ? hdr_pass : sdr_pass).Render(cmd, frame.color.view, vk::Extent2D{frame.color.width, frame.color.height}, frame.output, settings);
}

} // namespace Core::Vkb::Output
