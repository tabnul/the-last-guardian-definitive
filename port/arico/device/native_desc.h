// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <bit>
#include "base/types.h"

/// The description of an image a draw samples, in plain numbers: memory, size, level and layer ranges, type, tile mode and bits per block. Made from the game's own objects
/// (`NativeImageDesc::DeriveDesc`).
namespace Core::NativeDesc {

/// The type numbers of the descriptor (same values as the console's image type field)
enum ImageType : u32 { TypeInvalid = 0, Type1D = 8, Type2D = 9, Type3D = 10, TypeCube = 11, Type1DArray = 12, Type2DArray = 13, Type2DMsaa = 14, Type2DMsaaArray = 15 };

struct ImageDesc {
    u64 address{};         ///< bytes
    u32 num_bits{};        ///< bits per block (element for plain formats, 4x4 block for block compressed ones)
    bool is_block{};
    u32 type{};            ///< `ImageType`
    u32 width{};           ///< texels
    u32 height{};
    u32 depth{};           ///< the descriptor's depth field: volume depth - 1, cube count - 1, or layer count - 1
    u32 pitch{};           ///< texels
    u32 base_level{}, last_level{};
    u32 base_array{}, last_array{};
    u32 tile_mode{};       ///< the tiling index
    bool pow2_pad{};
    u32 min_lod{};

    bool operator==(const ImageDesc&) const = default;

    [[nodiscard]] u32 BaseType() const noexcept {
        if (type == Type1DArray) {
            return Type1D;
        }
        if (type == Type2DArray || type == Type2DMsaa || type == Type2DMsaaArray || type == TypeCube) {
            return Type2D;
        }
        return type;
    }
    [[nodiscard]] bool IsVolume() const noexcept {
        return BaseType() == Type3D;
    }
    [[nodiscard]] bool IsMsaa() const noexcept {
        return type == Type2DMsaa || type == Type2DMsaaArray;
    }
    [[nodiscard]] u32 NumLayers() const noexcept {
        u32 slices = depth + 1; // the depth field is the layer count for arrays
        if (type == Type3D) {
            slices = 1; // the depth of a volume is its real depth
        } else if (type == TypeCube) {
            slices *= 6; // the number of whole cubes
        }
        return pow2_pad ? std::bit_ceil(slices) : slices;
    }
    [[nodiscard]] u32 NumLevels() const noexcept {
        return IsMsaa() ? 1 : last_level + 1;
    }
    [[nodiscard]] u32 NumSamples() const noexcept {
        return IsMsaa() ? 1u << last_level : 1;
    }
    [[nodiscard]] u32 ViewType(bool is_array) const noexcept {
        if (type == Type1DArray && !is_array) {
            return Type1D;
        }
        if (type == Type2DArray && !is_array) {
            return Type2D;
        }
        if (type == Type2DMsaaArray && !is_array) {
            return Type2DMsaa;
        }
        return type;
    }
    [[nodiscard]] u32 NumViewLevels(bool is_array) const noexcept {
        const u32 view = ViewType(is_array);
        if (view == Type2DMsaa || view == Type2DMsaaArray) {
            return 1;
        }
        const u32 max_level = std::min<u32>(last_level + 1, NumLevels());
        return max_level > base_level ? max_level - base_level : 1;
    }
    [[nodiscard]] u32 NumViewLayers(bool is_array) const noexcept {
        switch (ViewType(is_array)) {
        case Type1D:
        case Type2D:
        case Type2DMsaa:
        case Type3D:
            return 1;
        default: {
            const u32 max_array = std::min<u32>(last_array + 1, NumLayers());
            return max_array > base_array ? max_array - base_array : 1;
        }
        }
    }
    [[nodiscard]] bool IsTiled() const noexcept {
        return tile_mode != 8 && tile_mode != 31; // display linear aligned, display linear general
    }
};

/// What the host reads of a buffer descriptor (V#) when it binds a storage / uniform buffer: where, how big and, for a formatted buffer, the format numbers.
struct BufferDesc {
    u64 address{};
    u64 size{};       ///< bytes (records x stride, or the byte count of a raw buffer)
    u32 stride{};
    u32 num_records{};
    u32 data_format{}; ///< the console's data / number format numbers (formatted buffer bindings only; the host maps them with the recompiler's tables)
    u32 num_format{};
};

/// The one decode of the four dwords of a V#: base address (40 bits), stride (14 bits), record count, number / data format. `size` is the byte count the host binds (the console's own
/// rule: the record count alone when the stride is 0, else records x stride, in 32 bits).
[[nodiscard]] inline BufferDesc BufferDescFromWords(const u32* w) noexcept {
    BufferDesc d;
    d.address = w[0] | static_cast<u64>(w[1] & 0xFFu) << 32;
    d.stride = (w[1] >> 16) & 0x3FFFu;
    d.num_records = w[2];
    d.num_format = (w[3] >> 12) & 7u;
    d.data_format = (w[3] >> 15) & 0xFu;
    d.size = d.stride == 0 ? d.num_records : static_cast<u32>(d.stride * d.num_records);
    return d;
}

/// The same from the recompiler's V# type (16 bytes of the same words)
template <class Sharp>
[[nodiscard]] inline BufferDesc BufferDescOf(const Sharp& sharp) noexcept {
    static_assert(sizeof(Sharp) == 16);
    return BufferDescFromWords(reinterpret_cast<const u32*>(&sharp));
}

/// What a sampler does, in plain numbers (vk/vk_sampler checks that Vulkan's are the same, but for the border colour)
enum class TexelFilter : u32 { Nearest, Linear };
enum class AddressMode : u32 { Repeat, Mirror, Edge, Border, MirrorOnce };
enum class Compare : u32 { Never, Less, Equal, LessOrEqual, Greater, NotEqual, GreaterOrEqual, Always };
enum class Border : u32 { Clear, Black, White, Own };

/// What the host sampler creation reads of the console sampler descriptor (S#). All fields are plain 32 bit values with no padding, so the struct
/// is its own cache key (hash of its bytes). `valid` false: the descriptor holds a value the host refuses (the caller substitutes the all-zero sampler).
struct SamplerDesc {
    u32 mag_filter{};  ///< TexelFilter
    u32 min_filter{};
    u32 mip_mode{};    ///< TexelFilter
    u32 address_u{};   ///< AddressMode
    u32 address_v{};
    u32 address_w{};
    u32 compare_op{};  ///< Compare (applied only for depth uses)
    u32 border{};      ///< Border
    u32 border_index{}; ///< index into the custom border colour table (border colour pointer), used when `border` is the custom one
    u32 aniso_filter{}; ///< 1: one of the two filters is an anisotropic one
    float max_aniso{1.0f};
    float lod_bias{};
    float min_lod{};
    float max_lod{};
    u32 valid{1};
    u32 mipped{};      ///< issue 42: 1: the S# has a mip filter (not "none"; `mip_mode` cannot say so); also keeps the struct free of padding bytes (hashed)
};
// Its bytes are a cache key (hashed, compared): sixteen 4-byte fields and nothing else, so there are no padding bytes of unknown value
static_assert(sizeof(SamplerDesc) == 16 * sizeof(u32) && alignof(SamplerDesc) == alignof(u32), "SamplerDesc must stay free of padding bytes: its bytes are a cache key");

/// Issue 42: the one rule for the player's anisotropic filtering setting (`setting` 0, 2, 4, 8 or 16; 0: the game's own filter). The rule of the Classic
/// Engine (the renderer up to v0.99.3): forced on a sampler with a linear (not point) minification, a mip filter and more than its first level, never on a depth
/// compare read. Every sampler path of Arico Engine (the S# description, the shader's constant S#, the engine's sampler objects) asks only this.
/// Returns the forced level, 0 when not forced.
[[nodiscard]] constexpr u32 ForcedAnisotropy(u32 setting, bool min_linear, bool mipped, float max_lod, bool is_depth) noexcept {
    return setting > 1 && min_linear && mipped && max_lod > 0.0f && !is_depth ? setting : 0u;
}

} // namespace Core::NativeDesc
