// SPDX-License-Identifier: GPL-2.0-or-later

// What a program reads and writes, and where in its flat user data the descriptors of it stand.
// The shader tool finds this out once per program, the shader store keeps it, and the renderer
// uses it for every draw to find the buffers, images and samplers.
//
// The renderer owns these types; the shader tool uses them under its own names. The field order
// began as the one of the translator (shadPS4, GPL-2.0-or-later); the shader store writes them
// out whole, so a change here needs a new version of the store.

#pragma once

#include <array>
#include <cstring>
#include <limits>
#include <utility>

#include <boost/container/static_vector.hpp>

#include "base/check.h"
#include "base/types.h"

/// The descriptors themselves (arico/formats/descriptors.h). Only their names are known here: what reads
/// one includes arico/device/stage_descriptors.h, where the functions that hand them out are.
namespace Ps4Layout {
struct Buffer;
struct Image;
struct Sampler;
} // namespace Ps4Layout

namespace Core::Program {

inline constexpr u32 NUM_USER_DATA_REGS = 16;
inline constexpr u32 NUM_IMAGES = 64;
inline constexpr u32 NUM_BUFFERS = 56;
inline constexpr u32 NUM_SAMPLERS = 16;
inline constexpr u32 NUM_FMASKS = 8;

/// A place in the flat user data, in dwords.
using SharpLocation = u16;
inline constexpr SharpLocation UNKNOWN_LOCATION = std::numeric_limits<SharpLocation>::max();

/// How the words of one descriptor are put together: read in one piece, or word by word from the
/// flat user data and from fixed values in the program. `N`: how many words the descriptor has.
template <u32 N>
struct SharpFetch {
    static_assert(N <= 8);

    enum class Summary : u8 { SingleLoad, MultiLoad, Invalid };

    Summary summary{Summary::MultiLoad};
    std::array<u32, N> immediates;
    std::array<SharpLocation, N> offsets;
    u8 load_mask; ///< a bit per word: from the user data, not from `immediates`

    bool operator==(const SharpFetch&) const = default;

    template <u32 Words = N, typename T>
        requires(Words <= N)
    bool Fetch(const u32* flat, T* out) const {
        static_assert(sizeof(T) == N * sizeof(u32));
        switch (summary) {
        case Summary::SingleLoad:
            std::memcpy(out, flat + offsets[0], Words * sizeof(u32));
            return true;
        case Summary::Invalid:
            return false;
        default:
            break;
        }
        std::array<u32, Words> words;
        for (u32 word = 0; word < Words; ++word) {
            words[word] = (load_mask >> word) & 1 ? flat[offsets[word]] : immediates[word];
        }
        std::memcpy(out, words.data(), sizeof(words));
        return true;
    }
};

/// What the program does with a descriptor between reading and using it.
enum class SharpFetchPostOp : u8 {
    None,
    // buffers
    BitwiseOrDw1WithImm,
    OffsetByProgramBase,
    ClearStrideAndBitshiftDw2WithImm,
    // images
    ConvertCubeTo2DArray,
    // samplers
    DisableAnisoIfSingleLod,
    ForceRepeatXyzClamp,
    ForceLastTexelXyClamp,
    ClearAnisoRatioAndThreshold,
};

enum class BufferType : u8 {
    Guest,
    Flatbuf,
    BdaPagetable,
    FaultBuffer,
    GdsBuffer,
    SharedMemory,
    ClipPlanes,
};

/// The types a value in a program can have, one bit each (the tool collects them per buffer).
enum class ValueType {
    Void = 0,
    Opaque = 1 << 0,
    ScalarReg = 1 << 1,
    VectorReg = 1 << 2,
    VirtualReg = 1 << 3,
    Attribute = 1 << 4,
    Patch = 1 << 5,
    U1 = 1 << 6,
    U8 = 1 << 7,
    U16 = 1 << 8,
    U32 = 1 << 9,
    U64 = 1 << 10,
    F16 = 1 << 11,
    F32 = 1 << 12,
    F64 = 1 << 13,
    U32x2 = 1 << 14,
    U32x3 = 1 << 15,
    U32x4 = 1 << 16,
    F16x2 = 1 << 17,
    F16x3 = 1 << 18,
    F16x4 = 1 << 19,
    F32x2 = 1 << 20,
    F32x3 = 1 << 21,
    F32x4 = 1 << 22,
    F64x2 = 1 << 23,
    F64x3 = 1 << 24,
    F64x4 = 1 << 25,
    StringLiteral = 1 << 26,
};

/// The indexed data path: a draw finds its buffers, images and samplers through descriptor
/// arrays of one global set (set 0) and a row of slots of its own; what is not indexed sits in
/// set 1, on the push descriptors. The renderer and the shader tool both decide with this.
namespace Indexed {
inline constexpr u32 GlobalSet = 0;
inline constexpr u32 LegacySet = 1;
inline constexpr u32 TableBinding = 0;   ///< the rows: u32 slots of the draws
inline constexpr u32 BufferBinding = 1;  ///< the array of storage buffers
inline constexpr u32 SamplerBinding = 2; ///< the array of samplers
inline constexpr u32 ImageBinding = 3;   ///< the first of the arrays of images, one per key
/// Number class (float, sint, uint) times dimension (2D, 2D array or cube, 2D multisampled, 3D).
inline constexpr u32 NumImageKeys = 12;
/// The formats an atomic image can have; the shader tool has the same list as SPIR-V formats.
inline constexpr u32 NumAtomicFormats = 18;
/// Keys 0 to 11: sampled images. 12 to 23: storage images without a format. From 24 on, four per
/// atomic format: storage images of that format, one per dimension.
inline constexpr u32 NumImageArrays = 2 * NumImageKeys + 4 * NumAtomicFormats;
inline constexpr u32 FirstAtomicKey = 2 * NumImageKeys;
inline constexpr u32 NoKey = 0xff; ///< the image stays on the push descriptors
inline constexpr u32 MaxBuffers = 1u << 16;
inline constexpr u32 MaxImages = 1u << 13;        ///< per array of sampled images
inline constexpr u32 MaxStorageImages = 1u << 11; ///< per array of storage images
/// The last slots of a storage image array are runs for images bound once per mip level.
inline constexpr u32 RunSlots = 1024;
/// The first run holds empty descriptors, for such an image without a valid descriptor.
inline constexpr u32 NullRunLength = 16;
inline constexpr u32 MaxAtomicImages = 1u << 8; ///< per array of an atomic format
inline constexpr u32 MaxSamplers = 1u << 12;

/// Every kind of buffer is found through the table. The flat user data is no descriptor: its
/// words are copied into the draw's row, behind the slots.
[[nodiscard]] constexpr bool IsIndexedBufferType(BufferType type) {
    switch (type) {
    case BufferType::Guest:
    case BufferType::Flatbuf:
    case BufferType::BdaPagetable:
    case BufferType::FaultBuffer:
    case BufferType::GdsBuffer:
    case BufferType::SharedMemory:
    case BufferType::ClipPlanes:
        return true;
    }
    return false;
}
} // namespace Indexed

struct BufferResource {
    SharpFetch<4> sharp_fetch{};
    ValueType used_types{};
    BufferType buffer_type{};
    bool is_written{};
    bool is_formatted{};
    SharpFetchPostOp post_op{};
    u32 post_op_dw1_mask{};
    u32 post_op_dw2_shift{};

    bool operator==(const BufferResource&) const = default;

    bool IsSpecial() const noexcept {
        return buffer_type != BufferType::Guest;
    }

    /// The descriptor the program uses now; an empty one when there is none.
    template <typename Info>
    Ps4Layout::Buffer GetSharp(const Info& info) const noexcept;
    template <typename Info>
    Ps4Layout::Buffer PostOp(Ps4Layout::Buffer buffer, const Info& info) const noexcept;
};
using BufferResourceList = boost::container::static_vector<BufferResource, NUM_BUFFERS>;

/// How a program that chooses the mip level of a storage image itself gets at the levels.
enum class MipStorageFallbackMode : u16 { None, DynamicIndex, ConstantIndex };

struct ImageResource {
    SharpFetch<8> sharp_fetch{};
    bool is_depth{};
    bool is_atomic{};
    bool is_array{};
    bool is_written{};
    bool is_r128{}; ///< a descriptor of four words
    /// Read other than by plain sampling (texel reads, size questions, offsets): needs the image
    /// in its own size, not the smaller one of a reduced scene.
    bool needs_native{};
    u8 constant_mip_index{};
    MipStorageFallbackMode mip_fallback_mode{};
    SharpFetchPostOp post_op{};
    /// The array of the indexed data path the image is read from. The shader tool sets it.
    u8 array_key{Indexed::NoKey};

    bool operator==(const ImageResource&) const = default;

    /// The descriptor the program uses now; an empty one when there is none.
    template <typename Info>
    Ps4Layout::Image GetSharp(const Info& info) const noexcept;
    bool Fetch(const u32* flat, Ps4Layout::Image* out) const;
    Ps4Layout::Image Finish(Ps4Layout::Image image) const noexcept;

    /// How many pictures are bound for it: one, or one for each mip level.
    template <typename Info>
    u32 NumBindings(const Info& info) const;
};
using ImageResourceList = boost::container::static_vector<ImageResource, NUM_IMAGES>;

namespace Indexed {
[[nodiscard]] inline bool IsIndexedImage(const ImageResource& image) noexcept {
    return image.array_key != NoKey;
}
} // namespace Indexed

struct SamplerResource {
    SharpFetch<4> sharp_fetch{};
    SharpFetchPostOp post_op{};
    SharpLocation post_op_tsharp_dw3_off{}; ///< the word of the image that says how many levels
    bool is_depth{};

    bool operator==(const SamplerResource&) const = default;

    template <typename Info>
    Ps4Layout::Sampler GetSharp(const Info& info) const noexcept;
    Ps4Layout::Sampler PostOp(Ps4Layout::Sampler sampler, u32 image_word3) const noexcept;
};
using SamplerResourceList = boost::container::static_vector<SamplerResource, NUM_SAMPLERS>;

struct FMaskResource {
    SharpLocation sharp_idx;

    bool operator==(const FMaskResource&) const = default;

    template <typename Info>
    Ps4Layout::Image GetSharp(const Info& info) const noexcept;
};
using FMaskResourceList = boost::container::static_vector<FMaskResource, NUM_FMASKS>;

/// The push constants of every program.
struct PushData {
    static constexpr u32 XOffsetIndex = 0;
    static constexpr u32 YOffsetIndex = 1;
    /// A dispatch has no viewport; the two places carry the strength and the radius in metres of
    /// the ambient shade under leaves.
    static constexpr u32 LeafAoStrengthIndex = XOffsetIndex;
    static constexpr u32 LeafAoRadiusIndex = YOffsetIndex;
    static constexpr u32 XScaleIndex = 2;
    static constexpr u32 YScaleIndex = 3;
    /// In a dispatch of a program corrected for frame rates above 30 (stage_rate_rules.h): this frame's
    /// share of a 30 FPS frame, 1 at 30 FPS and below.
    static constexpr u32 RateFactorIndex = XScaleIndex;
    static constexpr u32 BufOffsetIndex = 4;
    static constexpr u32 RowBaseIndex = 7;

    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    std::array<u8, NUM_BUFFERS> buf_offsets;
    u32 motion_param; ///< which values for the motion vectors (0: none)
    u32 scene_size;   ///< width | height << 16 of a reduced scene; 0: pixels as they are
    u32 row_base;     ///< the first word of the draw's row in the indexed data path

    void AddOffset(u32 binding, u32 offset) {
        ASSERT(offset < 256 && binding < buf_offsets.size());
        buf_offsets[binding] = static_cast<u8>(offset);
    }
};
static_assert(sizeof(PushData) <= 128, "every Vulkan card has room for 128 bytes, not for more");

} // namespace Core::Program
