// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"
#include "arico/vk/vk_common.h"

/// The game's texture formats (the DXGI numbers) as Vulkan formats
namespace Core::Device::Formats {

/// The plain mapping; a typeless format takes its unorm, float or uint member. eUndefined: not one of ours
[[nodiscard]] vk::Format Color(u32 dxgi);
/// The format of a texture that can be a depth target. eUndefined: not a depth format
[[nodiscard]] vk::Format Depth(u32 dxgi);
[[nodiscard]] bool HasStencil(vk::Format format);
/// A view in this format reads the stencil part of a depth texture
[[nodiscard]] bool IsStencilView(u32 dxgi);
/// Bytes of one texel of an uncompressed colour format, 0 for the others. A view in another format than its image needs the same number.
[[nodiscard]] u32 TexelBytes(vk::Format format);
/// What a copy moves at least: a block of a compressed format, one texel of the others
struct Block {
    u32 width{1}, height{1}, bytes{};
    bool operator==(const Block&) const = default;
};
[[nodiscard]] Block BlockOf(vk::Format format);

} // namespace Core::Device::Formats
