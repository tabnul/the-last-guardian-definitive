// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "arico/vk/vk_common.h"
#include "base/types.h"

/// A picture as three bytes a texel, for the PNG and for the comparison
namespace Core::Replay {

struct Picture {
    u32 width{}, height{};
    std::vector<u8> rgb;
};

/// From a texture's bytes, row after row without gaps. False: `error` says why this one cannot be shown.
/// `bright`: colours brighter than white are squeezed in, too, so that they can be told apart (a scene before the game set its exposure).
[[nodiscard]] bool ToPicture(VkFormat format, u32 width, u32 height, std::span<const u8> texels, Picture& out, std::string& error, bool bright = false);

struct Difference {
    u64 pixels{};  ///< that differ by more than the tolerance in one colour or more
    u32 largest{}; ///< of all colours of all pixels
    u32 x{}, y{};  ///< where the largest one is
};
/// Of two pictures of one size
[[nodiscard]] Difference Compare(const Picture& a, const Picture& b, u32 tolerance);

/// The whole picture is one colour, as when the game has faded to black
[[nodiscard]] bool OneColour(const Picture& picture);

[[nodiscard]] bool WritePng(const std::filesystem::path& path, const Picture& picture, std::string& error);

} // namespace Core::Replay
