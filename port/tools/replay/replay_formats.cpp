// SPDX-License-Identifier: GPL-2.0-or-later
#include "tools/replay/replay_formats.h"

#include <array>

#include "arico/formats/pixel_format.h"
#include "arico/device/shader_inputs.h"

namespace Core::Replay::Formats {
namespace {

using D = Ps4Layout::DataFormat;
using N = Ps4Layout::NumberFormat;

/// By DXGI number; 0: not a format a vertex can have. An entry is the data format with the number format above it (bits 8 to 10).
constexpr std::array<u32, 256> Table = [] {
    std::array<u32, 256> t{};
    const auto set = [&](u32 dxgi, D data, N number) { t[dxgi] = static_cast<u32>(data) | static_cast<u32>(number) << 8; };
    // the five kinds of a format in DXGI's order; `first` is the number of the kind that comes first
    const auto small = [&](u32 first, D data) { // UNORM, UINT, SNORM, SINT
        set(first, data, N::Unorm), set(first + 1, data, N::Uint), set(first + 2, data, N::Snorm), set(first + 3, data, N::Sint);
    };
    const auto wide = [&](u32 first, D data) { // FLOAT, UINT, SINT
        set(first, data, N::Float), set(first + 1, data, N::Uint), set(first + 2, data, N::Sint);
    };
    wide(2, D::Format32_32_32_32);
    wide(6, D::Format32_32_32);
    set(10, D::Format16_16_16_16, N::Float), small(11, D::Format16_16_16_16);
    wide(16, D::Format32_32);
    set(24, D::Format2_10_10_10, N::Unorm), set(25, D::Format2_10_10_10, N::Uint);
    set(26, D::Format10_11_11, N::Float);
    set(28, D::Format8_8_8_8, N::Unorm), set(30, D::Format8_8_8_8, N::Uint), set(31, D::Format8_8_8_8, N::Snorm), set(32, D::Format8_8_8_8, N::Sint);
    set(34, D::Format16_16, N::Float), small(35, D::Format16_16);
    wide(41, D::Format32);
    small(49, D::Format8_8);
    set(54, D::Format16, N::Float), small(56, D::Format16);
    small(61, D::Format8);
    return t;
}();

} // namespace

void Open() { NativeDraw::UseVertexFormatTable(Table.data()); }

bool Known(u32 dxgi) { return dxgi < Table.size() && Table[dxgi] != 0; }

} // namespace Core::Replay::Formats
