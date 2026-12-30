// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>

#include "base/types.h"

/// What a clear, copy or fill of the game may touch: the checks and the arithmetic, without anything of the graphics card. The recording is in vk/vk_transfer.cpp.
namespace Core::Tracker {

struct Extent {
    u32 width{}, height{}, depth{1};
    bool operator==(const Extent&) const = default;
};

/// A texture as the copies see it
struct TextureShape {
    enum class Kind : u8 { Line, Flat, Volume };
    Kind kind{Kind::Flat};
    u32 width{}, height{}, depth{1}, mips{1}, layers{1};
    bool depth_target{}; ///< it has a depth format (with or without stencil)
    bool operator==(const TextureShape&) const = default;

    [[nodiscard]] Extent At(u32 mip) const {
        const auto half = [mip](u32 size) { return mip < 32 ? std::max(size >> mip, 1u) : 1u; };
        return {half(width), half(height), kind == Kind::Volume ? half(depth) : 1u};
    }
};

/// The game numbers the parts of a texture by its own mip count: mip + layer * mips
struct Subresource {
    u32 mip{}, layer{};
    bool operator==(const Subresource&) const = default;
};
[[nodiscard]] inline Subresource SubresourceAt(const TextureShape& texture, u32 index) {
    const u32 mips = std::max(texture.mips, 1u);
    return {index % mips, index / mips};
}

enum class CopyVerdict : u8 {
    Copy,
    WrongKind,   ///< depth with colour, a volume with a flat texture
    OutOfRange,  ///< a mip or layer the texture does not have
    OtherExtent, ///< the two parts have different sizes
};
[[nodiscard]] inline bool Has(const TextureShape& texture, Subresource part) {
    return part.mip < texture.mips && (texture.kind == TextureShape::Kind::Volume || part.layer < texture.layers);
}
/// One subresource into another
[[nodiscard]] inline CopyVerdict MayCopy(const TextureShape& to, Subresource to_part, const TextureShape& from, Subresource from_part) {
    if (to.depth_target != from.depth_target || to.kind != from.kind) {
        return CopyVerdict::WrongKind;
    }
    if (!Has(to, to_part) || !Has(from, from_part)) {
        return CopyVerdict::OutOfRange;
    }
    return to.At(to_part.mip) == from.At(from_part.mip) ? CopyVerdict::Copy : CopyVerdict::OtherExtent;
}
/// Every subresource of one texture into another: how many of each. The numbering above needs the same mip count on both sides; without it nothing is copied (0 mips).
[[nodiscard]] inline Subresource WholeCopyCount(const TextureShape& to, const TextureShape& from) {
    if (to.mips != from.mips) {
        return {0, 0};
    }
    return {to.mips, to.kind == TextureShape::Kind::Volume ? 1u : std::min(to.layers, from.layers)};
}

/// Where a range of the game's memory is on our side
[[nodiscard]] inline bool Overlap(u64 a, u64 a_bytes, u64 b, u64 b_bytes) {
    return a < b + b_bytes && b < a + a_bytes;
}

/// The depth a clear writes: the game's device keeps it between 0 and 1, and something that is no number is 0
[[nodiscard]] inline float ClearDepth(float depth) {
    return depth != depth ? 0.0f : std::clamp(depth, 0.0f, 1.0f);
}

/// A fill with a repeated pattern as one compute dispatch of 256 words per group
struct PatternFill {
    u32 words{};
    u32 groups_x{}, groups_y{};
};
constexpr u32 MaxPatternWords = 64;
[[nodiscard]] inline PatternFill PatternGroups(u64 bytes) {
    const u32 words = static_cast<u32>(bytes / 4);
    const u32 groups = words / 256 + (words % 256 != 0 ? 1 : 0);
    const u32 x = std::min(groups, 65535u);
    return {words, x, x == 0 ? 0 : (groups + x - 1) / x};
}

/// A copy between two different textures may only name whole blocks of a compressed format, except where it ends at the edge of both mips. What is left of `size` then:
[[nodiscard]] inline u32 InWholeBlocks(u32 size, u32 to_edge, u32 from_edge, u32 block) {
    const bool fits = block <= 1 || size % block == 0 || (size == to_edge && size == from_edge);
    return fits ? size : size / block * block;
}

/// Rows of texels in the processor's memory, as the game hands them over for one part of a texture
struct PixelRows {
    u32 row_bytes{};   ///< from one row to the next
    u32 slice_bytes{}; ///< from one depth slice to the next
};
struct RowLayout {
    u64 bytes{};                         ///< to copy; 0: the rows cannot be the contents of this part
    u32 row_texels{}, slice_rows{};      ///< as Vulkan wants the distances
};
constexpr u64 MostRowBytes = 64ull << 20;
/// `block_bytes`: of one block of `block_width` x `block_height` texels (1 x 1: not compressed)
[[nodiscard]] inline RowLayout LayoutOf(const PixelRows& rows, const Extent& part, bool volume, u32 block_bytes, u32 block_width, u32 block_height) {
    if (block_bytes == 0 || block_width == 0 || block_height == 0 || rows.row_bytes == 0 || rows.row_bytes % block_bytes != 0) {
        return {};
    }
    const u64 columns = (part.width + block_width - 1) / block_width, lines = (part.height + block_height - 1) / block_height;
    if (rows.row_bytes < columns * block_bytes || (volume && rows.slice_bytes < rows.row_bytes * lines)) {
        return {};
    }
    const u64 slice = volume ? rows.slice_bytes : rows.row_bytes * lines;
    const u64 bytes = slice * part.depth;
    if (bytes > MostRowBytes) {
        return {};
    }
    return {bytes, rows.row_bytes / block_bytes * block_width, static_cast<u32>(slice / rows.row_bytes) * block_height};
}

} // namespace Core::Tracker
