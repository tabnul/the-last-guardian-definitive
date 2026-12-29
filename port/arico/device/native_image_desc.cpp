// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/native_image_desc.h"
#include "arico/binding/graphics_view.h"
#include "arico/diag/switch_reader.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/native_debug_server.h"
#include "arico/device/native_desc.h"
#include "arico/device/native_device.h"

namespace Core::NativeImageDesc {

namespace {

/// What the engine uses for each Direct3D format: the console's data format and number format, and the size. A format with no entry has no description.
struct FormatEntry {
    u32 dxgi, data_format, num_format;
    u32 bits;   ///< of one texel, or of one 4x4 block
    bool block; ///< block compressed
};
constexpr FormatEntry FormatTable[] = {
    {10, 12, 7, 64, false}, {16, 11, 7, 64, false}, {24, 9, 0, 32, false},  {26, 6, 7, 32, false}, {28, 10, 0, 32, false}, {29, 10, 9, 32, false}, {31, 10, 1, 32, false}, {34, 5, 7, 32, false},
    {37, 5, 1, 32, false},  {39, 4, 4, 32, false},    {40, 4, 7, 32, false},  {41, 4, 7, 32, false}, {46, 4, 7, 32, false}, {49, 3, 0, 16, false},  {54, 2, 7, 16, false},  {61, 1, 0, 8, false},
    {70, 35, 0, 64, true}, {76, 37, 0, 128, true}, {79, 38, 0, 64, true}, {84, 39, 1, 128, true}, {87, 10, 0, 32, false}, {94, 40, 0, 128, true}, {95, 40, 0, 128, true}, {97, 41, 0, 128, true},
    // Not used by the original game, but its file loader and our image creation accept them, so modified game files may hold them (a fan translation has its text
    // pictures in sRGB B8G8R8A8). Without an entry here such a picture is created and never filled: it stays blank.
    {90, 10, 9, 32, false}, {91, 10, 9, 32, false}, {92, 10, 9, 32, false}, {93, 10, 9, 32, false}, {71, 35, 0, 64, true}, {72, 35, 9, 64, true}, {74, 36, 0, 128, true}, {75, 36, 9, 128, true},
    {77, 37, 0, 128, true}, {78, 37, 9, 128, true}, {80, 38, 0, 64, true}, {83, 39, 0, 128, true}, {98, 41, 0, 128, true}, {99, 41, 9, 128, true},
};

const FormatEntry* FindFormat(u32 dxgi) {
    for (const auto& entry : FormatTable) {
        if (entry.dxgi == dxgi) {
            return &entry;
        }
    }
    return nullptr;
}

// D3D11_SRV_DIMENSION / D3D11_UAV_DIMENSION values the views carry
constexpr u32 Dim1D = 2, Dim1DArray = 3, Dim2D = 4, Dim2DArray = 5, DimCube = 9, DimCubeArray = 10;

} // namespace

/// Where a view object keeps its T#: shader resource view +0x58, unordered access view +0x54
constexpr u64 HeldOffset(NativeDevice::Kind kind) noexcept {
    return kind == NativeDevice::Kind::UnorderedAccessView ? offsetof(Binding::GpuOutputView, descriptor) : offsetof(Binding::ShaderView, descriptor);
}

bool DeriveDesc(u64 resource_id, u64 view_id, NativeDesc::ImageDesc& out) {
    if ((view_id >> 63) != 0) {
        view_id = 0; // A texture subresource key, no view object (as before the key)
    }
    using NativeDevice::Kind;
    NativeDevice::Object res, view;
    if (resource_id == 0 || !NativeDevice::Lookup(resource_id, res)) {
        return false;
    }
    const bool view_known = view_id != 0 && NativeDevice::Lookup(view_id, view);
    const bool has_view = view_known && view.has_desc;
    const u32 dxgi = has_view ? view.desc[0] : res.format;
    const FormatEntry* format = FindFormat(dxgi);
    if (format == nullptr) {
        return false;
    }
    out = {};
    res.mips = std::max<u32>(res.mips, 1);
    out.address = res.address >> 8 << 8;
    out.num_bits = format->bits;
    out.is_block = format->block;
    out.width = res.width;
    out.height = res.height;
    const u32 layers = std::max<u32>(res.layers, 1);
    out.tile_mode = res.kind == Kind::Texture3D ? 19 : (res.bind & 0x40) != 0 ? 0 : (res.bind & 0x20) != 0 ? 14 : 13;
    out.pow2_pad = res.mips > 1;
    {
        const bool block_compressed = format->data_format >= 35 && format->data_format <= 41;
        const bool one_byte = format->data_format == 1;
        const u32 align = block_compressed ? 32 : (out.tile_mode == 0 || (out.tile_mode == 14 && one_byte)) ? 256 : 8;
        const u32 pitch = out.pow2_pad ? std::bit_ceil(res.width) : res.width;
        out.pitch = (pitch + align - 1) / align * align;
    }
    u32 base_level = 0, last_level = res.mips - 1, base_array = 0, last_array = 0;
    u32 type = res.kind == Kind::Texture3D ? NativeDesc::Type3D
               : res.kind == Kind::Texture1D ? (layers > 1 ? NativeDesc::Type1DArray : NativeDesc::Type1D)
               : layers == 6                 ? NativeDesc::TypeCube
               : layers > 1                  ? NativeDesc::Type2DArray
                                             : NativeDesc::Type2D;
    if (has_view) {
        const u32 dim = view.desc[1];
        if (view.kind == Kind::ShaderResourceView) {
            const u32 most_detailed = std::min(view.desc[2], res.mips - 1);
            const u32 levels = view.desc[3] == 0xffffffffu ? res.mips - most_detailed : view.desc[3];
            base_level = most_detailed;
            last_level = most_detailed + levels - 1;
            if (dim == Dim2DArray || dim == Dim1DArray) {
                base_array = view.desc[4];
                last_array = base_array + (view.desc[5] == 0xffffffffu ? layers - base_array : view.desc[5]) - 1;
            }
        } else if (view.kind == Kind::UnorderedAccessView) {
            base_level = last_level = view.desc[2];
            if (dim == Dim2DArray || dim == Dim1DArray) {
                base_array = view.desc[3];
                last_array = base_array + (view.desc[4] == 0xffffffffu ? layers - base_array : view.desc[4]) - 1;
            }
        }
        if (res.kind != Kind::Texture3D) {
            type = dim == Dim1D        ? NativeDesc::Type1D
                   : dim == Dim1DArray ? NativeDesc::Type1DArray
                   : dim == Dim2D      ? NativeDesc::Type2D
                   : dim == Dim2DArray ? NativeDesc::Type2DArray
                   : (dim == DimCube || dim == DimCubeArray) ? NativeDesc::TypeCube
                                                              : type;
        }
    }
    if (type == NativeDesc::Type3D && has_view && view.kind == Kind::UnorderedAccessView) {
        base_array = view.desc[3];
        last_array = base_array + (view.desc[4] == 0xffffffffu ? res.depth - base_array : view.desc[4]) - 1;
    } else if (type == NativeDesc::TypeCube && !(has_view && view.kind == Kind::ShaderResourceView && (view.desc[1] == Dim2DArray || view.desc[1] == Dim1DArray))) {
        last_array = layers - 1;
    }
    out.type = type;
    out.base_level = base_level;
    out.last_level = last_level;
    out.base_array = base_array;
    out.last_array = last_array;
    // the descriptor the engine keeps inside the view object: the padded rows and the limited level count (see Derive)
    if (view_known && view.object != 0) {
        u64 q[2];
        std::memcpy(q, reinterpret_cast<const void*>(view.object + HeldOffset(view.kind)), sizeof(q));
        const u64 held_address = q[0] & ((1ull << 38) - 1), held_dfmt = (q[0] >> 52) & 0x3f, held_nfmt = (q[0] >> 58) & 0xf;
        if (held_address == res.address >> 8 && held_dfmt == format->data_format && held_nfmt == format->num_format) {
            out.width = static_cast<u32>(q[1] & 0x3fff) + 1;
            out.height = static_cast<u32>((q[1] >> 14) & 0x3fff) + 1;
            out.last_level = static_cast<u32>((q[1] >> 48) & 0xf);
        }
    }
    out.depth = type == NativeDesc::Type3D ? res.depth - 1 : type == NativeDesc::TypeCube ? layers / 6 - 1 : layers - 1;
    return true;
}

} // namespace Core::NativeImageDesc
