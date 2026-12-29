// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project, tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/vkb_overlay.h"

#include "arico/output/menu_layer.h"

namespace Core::Vkb::Output {

void DrawOverlay(vk::CommandBuffer cmd, const Frame& frame) {
    Core::Output::Menu().Render(cmd, frame.output.view, vk::Extent2D{frame.output.width, frame.output.height});
    const vk::ImageMemoryBarrier to_present{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eNone,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::ePresentSrcKHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = frame.output.image,
        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = VK_REMAINING_ARRAY_LAYERS},
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eBottomOfPipe, vk::DependencyFlagBits::eByRegion, {}, {},
                        to_present);
}

} // namespace Core::Vkb::Output
