// SPDX-License-Identifier: GPL-2.0-or-later
// What a shader is told about a buffer, a texture and a sampler: the four or eight words the game keeps for each, as the PS4's graphics chip
// defines them. The game writes these words into the memory its shaders read, so their layout is data of the game and stays. The bit layout
// and the names of the members began as the ones in shadPS4 (GPL-2.0-or-later), whose shader translator we still use in the shader tool.

#pragma once

#include <algorithm>
#include <bit>
#include <cstring>
#include <string_view>
#include <fmt/format.h>

#include "arico/formats/pixel_format.h"
#include "arico/formats/tiling.h"
#include "base/types.h"

namespace Ps4Layout {

/// The four channel picks of a descriptor, for the format it names
[[nodiscard]] inline CompMapping ChannelsOf(DataFormat format, u32 r, u32 g, u32 b, u32 a) {
    return RemapSwizzle(format, CompMapping{.r = CompSwizzle(r), .g = CompSwizzle(g), .b = CompSwizzle(b), .a = CompSwizzle(a)});
}

/// A buffer: four words
struct Buffer {
    u64 base_address : 40;
    u64 : 8;
    u64 stride : 14;
    u64 cache_swizzle : 1;
    u64 swizzle_enable : 1;
    u32 num_records;
    u32 dst_sel_x : 3;
    u32 dst_sel_y : 3;
    u32 dst_sel_z : 3;
    u32 dst_sel_w : 3;
    u32 num_format : 3;
    u32 data_format : 4;
    u32 element_size : 2;
    u32 index_stride : 2;
    u32 add_tid_enable : 1;
    u32 : 3;
    u32 mtype : 3;
    u32 type : 2; ///< 0 = a buffer; a texture has its own type number at the same place

    /// Stands in for a buffer nobody bound: empty, at an address that is not zero
    static constexpr Buffer Null() {
        Buffer none{};
        none.base_address = 1;
        return none;
    }

    [[nodiscard]] bool Valid() const {
        return type == 0;
    }
    operator bool() const noexcept {
        return num_records != 0;
    }
    bool operator==(const Buffer& other) const noexcept {
        return std::memcmp(this, &other, sizeof(*this)) == 0;
    }

    [[nodiscard]] CompMapping DstSelect() const {
        return ChannelsOf(DataFormat(data_format), dst_sel_x, dst_sel_y, dst_sel_z, dst_sel_w);
    }
    [[nodiscard]] DataFormat GetDataFmt() const noexcept {
        return RemapDataFormat(DataFormat(data_format));
    }
    [[nodiscard]] NumberFormat GetNumberFmt() const noexcept {
        return RemapNumberFormat(NumberFormat(num_format), DataFormat(data_format));
    }
    [[nodiscard]] NumberConversion GetNumberConversion() const noexcept {
        return MapNumberConversion(NumberFormat(num_format), DataFormat(data_format));
    }

    [[nodiscard]] u32 GetStride() const noexcept {
        return stride;
    }
    /// In bytes. Without a stride the record count is the byte count.
    [[nodiscard]] u32 GetSize() const noexcept {
        return stride != 0 ? static_cast<u32>(stride) * num_records : num_records;
    }
    /// 8, 16, 32 or 64
    [[nodiscard]] u32 GetIndexStride() const noexcept {
        return 8u << index_stride;
    }
    /// 2, 4, 8 or 16
    [[nodiscard]] u32 GetElementSize() const noexcept {
        return 2u << element_size;
    }
};
static_assert(sizeof(Buffer) == 16);

enum class ImageType : u64 {
    Invalid = 0,
    Color1D = 8,
    Color2D = 9,
    Color3D = 10,
    Cube = 11,
    Color1DArray = 12,
    Color2DArray = 13,
    Color2DMsaa = 14,
    Color2DMsaaArray = 15,
};

constexpr std::string_view NameOf(ImageType type) {
    constexpr std::string_view names[] = {"Color1D", "Color2D", "Color3D", "Cube", "Color1DArray", "Color2DArray", "Color2DMsaa", "Color2DMsaaArray"};
    const u64 number = static_cast<u64>(type);
    return number == 0 ? "Invalid" : number >= 8 && number < 8 + std::size(names) ? names[number - 8] : "Unknown";
}

/// A texture: eight words
struct Image {
    u64 base_address : 38; ///< in units of 256 bytes
    u64 mtype_l2 : 2;
    u64 min_lod : 12;
    u64 data_format : 6;
    u64 num_format : 4;
    u64 mtype : 2;

    u64 width : 14;  ///< minus one
    u64 height : 14; ///< minus one
    u64 perf_modulation : 3;
    u64 interlaced : 1;
    u64 dst_sel_x : 3;
    u64 dst_sel_y : 3;
    u64 dst_sel_z : 3;
    u64 dst_sel_w : 3;
    u64 base_level : 4;
    u64 last_level : 4; ///< of a multisampled texture: the sample count as a power of two
    u64 tiling_index : 5;
    u64 pow2pad : 1;
    u64 mtype2 : 1;
    u64 atc : 1;
    u64 type : 4;

    u64 depth : 13; ///< minus one: slices of a volume, layers of an array, cubes of a cube texture
    u64 pitch : 14; ///< minus one
    u64 : 5;
    u64 base_array : 13;
    u64 last_array : 13;
    u64 : 6;

    u64 min_lod_warn : 12;
    u64 counter_bank_id : 8;
    u64 lod_hw_cnt_en : 1;
    // The next four mean something on a PS4 Pro only
    u64 compression_en : 1;
    u64 alpha_is_on_msb : 1;
    u64 color_transform : 1;
    u64 alt_tile_mode : 1;
    u64 : 39;

    /// Stands in for a texture nobody bound
    static constexpr Image Null(bool is_depth) {
        Image none{};
        none.data_format = u64(is_depth ? DataFormat::Format32 : DataFormat::Format8_8_8_8);
        none.num_format = u64(is_depth ? NumberFormat::Float : NumberFormat::Unorm);
        none.dst_sel_x = u64(CompSwizzle::Red);
        none.dst_sel_y = u64(CompSwizzle::Green);
        none.dst_sel_z = u64(CompSwizzle::Blue);
        none.dst_sel_w = u64(CompSwizzle::Alpha);
        none.tiling_index = u64(TileMode::Thin1DThin);
        none.type = u64(ImageType::Color2D);
        return none;
    }

    [[nodiscard]] bool Valid() const {
        return (type & 8) != 0;
    }
    operator bool() const noexcept {
        return base_address != 0;
    }
    [[nodiscard]] VAddr Address() const {
        return base_address << 8;
    }

    [[nodiscard]] CompMapping DstSelect() const {
        return ChannelsOf(DataFormat(data_format), dst_sel_x, dst_sel_y, dst_sel_z, dst_sel_w);
    }
    [[nodiscard]] DataFormat GetDataFmt() const noexcept {
        return RemapDataFormat(DataFormat(data_format));
    }
    [[nodiscard]] NumberFormat GetNumberFmt() const noexcept {
        return RemapNumberFormat(NumberFormat(num_format), DataFormat(data_format));
    }
    [[nodiscard]] NumberConversion GetNumberConversion() const noexcept {
        return MapNumberConversion(NumberFormat(num_format), DataFormat(data_format));
    }

    [[nodiscard]] ImageType GetType() const noexcept {
        return static_cast<ImageType>(type);
    }
    [[nodiscard]] bool IsMultisampled() const noexcept {
        return GetType() == ImageType::Color2DMsaa || GetType() == ImageType::Color2DMsaaArray;
    }
    [[nodiscard]] bool IsTiled() const {
        const auto mode = static_cast<TileMode>(tiling_index);
        return mode != TileMode::DisplayLinearAligned && mode != TileMode::DisplayLinearGeneral;
    }

    [[nodiscard]] u32 NumSamples() const {
        return IsMultisampled() ? 1u << last_level : 1u;
    }
    [[nodiscard]] u32 NumLevels() const {
        return IsMultisampled() ? 1u : static_cast<u32>(last_level) + 1;
    }
    [[nodiscard]] u32 NumLayers() const noexcept {
        u32 layers = static_cast<u32>(depth) + 1;
        if (GetType() == ImageType::Color3D) {
            layers = 1;
        } else if (GetType() == ImageType::Cube) {
            layers *= 6;
        }
        return pow2pad ? std::bit_ceil(layers) : layers;
    }

    /// The type the shader sees: a shader that reads an array texture as a plain one gets its first layer
    [[nodiscard]] ImageType GetViewType(bool is_array) const noexcept {
        const ImageType own = GetType();
        if (is_array) {
            return own;
        }
        switch (own) {
        case ImageType::Color1DArray:
            return ImageType::Color1D;
        case ImageType::Color2DArray:
            return ImageType::Color2D;
        case ImageType::Color2DMsaaArray:
            return ImageType::Color2DMsaa;
        default:
            return own;
        }
    }
    /// Levels from base_level on, never more than the texture has and never none
    [[nodiscard]] u32 NumViewLevels(bool is_array) const noexcept {
        const ImageType view = GetViewType(is_array);
        if (view == ImageType::Color2DMsaa || view == ImageType::Color2DMsaaArray) {
            return 1;
        }
        const u32 end = std::min<u32>(static_cast<u32>(last_level) + 1, NumLevels());
        return end > base_level ? end - static_cast<u32>(base_level) : 1;
    }
    /// Layers from base_array on, never more than the texture has and never none
    [[nodiscard]] u32 NumViewLayers(bool is_array) const noexcept {
        switch (GetViewType(is_array)) {
        case ImageType::Color1D:
        case ImageType::Color2D:
        case ImageType::Color2DMsaa:
        case ImageType::Color3D:
            return 1;
        default: {
            const u32 end = std::min<u32>(static_cast<u32>(last_array) + 1, NumLayers());
            return end > base_array ? end - static_cast<u32>(base_array) : 1;
        }
        }
    }
};
static_assert(sizeof(Image) == 32);

enum class ClampMode : u64 {
    Wrap = 0,
    Mirror = 1,
    ClampLastTexel = 2,
    MirrorOnceLastTexel = 3,
    ClampHalfBorder = 4,
    MirrorOnceHalfBorder = 5,
    ClampBorder = 6,
    MirrorOnceBorder = 7,
};

/// The most samples of an anisotropic filter, as a power of two
enum class AnisoRatio : u64 {
    One,
    Two,
    Four,
    Eight,
    Sixteen,
};

enum class DepthCompare : u64 {
    Never = 0,
    Less = 1,
    Equal = 2,
    LessEqual = 3,
    Greater = 4,
    NotEqual = 5,
    GreaterEqual = 6,
    Always = 7,
};

enum class Filter : u64 {
    Point = 0,
    Bilinear = 1,
    AnisoPoint = 2,
    AnisoLinear = 3,
};

constexpr bool IsAnisoFilter(Filter filter) {
    return filter == Filter::AnisoPoint || filter == Filter::AnisoLinear;
}

enum class MipFilter : u64 {
    None = 0,
    Point = 1,
    Linear = 2,
};

enum class BorderColor : u64 {
    TransparentBlack = 0,
    OpaqueBlack = 1,
    White = 2,
    Custom = 3,
};

/// A sampler: four words. Level numbers are fixed point with eight bits behind the point.
struct Sampler {
    union {
        u64 raw0;
        struct {
            ClampMode clamp_x : 3;
            ClampMode clamp_y : 3;
            ClampMode clamp_z : 3;
            AnisoRatio max_aniso : 3;
            DepthCompare depth_compare_func : 3;
            u64 force_unnormalized : 1;
            u64 aniso_threshold : 3;
            u64 mc_coord_trunc : 1;
            u64 force_degamma : 1;
            u64 aniso_bias : 6;
            u64 trunc_coord : 1;
            u64 disable_cube_wrap : 1;
            u64 filter_mode : 2; ///< 0 = blend, 1 = smallest, 2 = largest
            u64 : 1;
            u64 min_lod : 12;
            u64 max_lod : 12;
            u64 perf_mip : 4;
            u64 perf_z : 4;
        };
    };
    union {
        u64 raw1;
        struct {
            u64 lod_bias : 14; ///< with a sign
            u64 lod_bias_sec : 6;
            Filter xy_mag_filter : 2;
            Filter xy_min_filter : 2;
            u64 z_filter : 2;
            MipFilter mip_filter : 2;
            u64 mip_point_preclamp : 1;
            u64 disable_lsb_ceil : 1;
            u64 : 2;
            u64 border_color_ptr : 12;
            u64 : 18;
            BorderColor border_color_type : 2;
        };
    };

    operator bool() const noexcept {
        return raw0 != 0 || raw1 != 0;
    }
    bool operator==(const Sampler& other) const noexcept {
        return raw0 == other.raw0 && raw1 == other.raw1;
    }
    [[nodiscard]] bool Valid() const {
        return max_aniso <= AnisoRatio::Sixteen && filter_mode <= 2 && mip_filter <= MipFilter::Linear;
    }

    [[nodiscard]] float MinLod() const noexcept {
        return static_cast<float>(min_lod) / 256.0f;
    }
    [[nodiscard]] float MaxLod() const noexcept {
        return static_cast<float>(max_lod) / 256.0f;
    }
    [[nodiscard]] float LodBias() const noexcept {
        const s32 bits = static_cast<s32>(lod_bias);
        return static_cast<float>(bits >= 0x2000 ? bits - 0x4000 : bits) / 256.0f;
    }
    [[nodiscard]] float MaxAniso() const {
        return static_cast<float>(1u << std::min<u32>(static_cast<u32>(max_aniso), 4u));
    }
};
static_assert(sizeof(Sampler) == 16);

} // namespace Ps4Layout

template <>
struct fmt::formatter<Ps4Layout::ImageType> {
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    auto format(Ps4Layout::ImageType type, format_context& ctx) const {
        return fmt::format_to(ctx.out(), "{}", Ps4Layout::NameOf(type));
    }
};
