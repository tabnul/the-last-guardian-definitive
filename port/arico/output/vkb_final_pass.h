// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project, tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/output/output_frame.h"
#include "arico/output/pp_pass.h"

namespace Core::Vkb::Output {

/// The last pass over the finished picture: it scales it into the frame that goes to the window, SDR or HDR10. SDR: with the menu's colour adjustments.
/// HDR: the game's PQ signal goes on unchanged, into the 10-bit frame.
class FinalPass {
public:
    using Settings = VkbVulkan::HostPasses::PostProcessingPass::Settings;

    void Create(vk::Device device, vk::Format sdr_format, vk::Format hdr_format);

    /// Once per frame, before Render: the settings of this frame and of its copy without the interface. Reads hdr, color_linear and the menu's colour
    /// adjustments (tlg.ini, live).
    void TakeSettings(const Frame& frame);

    /// Reads color (in ShaderReadOnlyOptimal) and hdr; writes output (in ColorAttachmentOptimal, left in General)
    void Render(vk::CommandBuffer cmd, const Frame& frame);

private:
    VkbVulkan::HostPasses::PostProcessingPass sdr_pass;
    VkbVulkan::HostPasses::PostProcessingPass hdr_pass; ///< into the 10-bit HDR frames
    Settings settings{};
};

} // namespace Core::Vkb::Output
