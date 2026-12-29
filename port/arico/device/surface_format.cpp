// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/surface_format.h"

#include <array>
#include "arico/formats/pixel_format.h"
#include "base/check.h"

namespace Core::Device {

namespace {

using Ps4Layout::DataFormat;
using Ps4Layout::NumberFormat;

/// What a division of the bits allows.
constexpr u8 UsesOfData(const Ps4Layout::DataFormat data_format) {
    switch (data_format) {
    case DataFormat::FormatInvalid:
    case DataFormat::Format8:
    case DataFormat::Format16:
    case DataFormat::Format8_8:
    case DataFormat::Format32:
    case DataFormat::Format16_16:
    case DataFormat::Format10_11_11:
    case DataFormat::Format11_11_10:
    case DataFormat::Format10_10_10_2:
    case DataFormat::Format2_10_10_10:
    case DataFormat::Format8_8_8_8:
    case DataFormat::Format32_32:
    case DataFormat::Format16_16_16_16:
    case DataFormat::Format32_32_32_32:
        return ReadAsVertices | ReadAsPicture | WrittenAsPicture | DrawnTo;
    case DataFormat::Format32_32_32:
        return ReadAsVertices | ReadAsPicture;
    case DataFormat::Format5_6_5:
    case DataFormat::Format1_5_5_5:
    case DataFormat::Format5_5_5_1:
    case DataFormat::Format4_4_4_4:
        return ReadAsPicture | WrittenAsPicture | DrawnTo;
    case DataFormat::Format8_24:
    case DataFormat::Format24_8:
    case DataFormat::FormatX24_8_32:
        return ReadAsPicture | DrawnTo;
    case DataFormat::FormatGB_GR:
    case DataFormat::FormatBG_RG:
    case DataFormat::Format5_9_9_9:
    case DataFormat::FormatBc1:
    case DataFormat::FormatBc2:
    case DataFormat::FormatBc3:
    case DataFormat::FormatBc4:
    case DataFormat::FormatBc5:
    case DataFormat::FormatBc6:
    case DataFormat::FormatBc7:
    case DataFormat::Format4_4:
    case DataFormat::Format6_5_5:
    case DataFormat::Format1:
    case DataFormat::Format1_Reversed:
    case DataFormat::Format32_As_8:
    case DataFormat::Format32_As_8_8:
    case DataFormat::Format32_As_32_32_32_32:
        return ReadAsPicture;
    case DataFormat::FormatFmask8_S2_F1:
    case DataFormat::FormatFmask8_S4_F1:
    case DataFormat::FormatFmask8_S8_F1:
    case DataFormat::FormatFmask8_S2_F2:
    case DataFormat::FormatFmask8_S4_F2:
    case DataFormat::FormatFmask8_S4_F4:
    case DataFormat::FormatFmask16_S16_F1:
    case DataFormat::FormatFmask16_S8_F2:
    case DataFormat::FormatFmask32_S16_F2:
    case DataFormat::FormatFmask32_S8_F4:
    case DataFormat::FormatFmask32_S8_F8:
    case DataFormat::FormatFmask64_S16_F4:
    case DataFormat::FormatFmask64_S16_F8:
        return ReadAsPicture | WrittenAsPicture;
    }
    UNREACHABLE_MSG("No known uses for data format {}", static_cast<u32>(data_format));
}

/// What a kind of number allows.
constexpr u8 UsesOfNumber(const Ps4Layout::NumberFormat number_format) {
    switch (number_format) {
    case NumberFormat::Unorm:
    case NumberFormat::Snorm:
    case NumberFormat::Uint:
    case NumberFormat::Sint:
    case NumberFormat::Float:
        return ReadAsVertices | ReadAsPicture | WrittenAsPicture | DrawnTo;
    case NumberFormat::Uscaled:
    case NumberFormat::Sscaled:
    case NumberFormat::SnormNz:
        return ReadAsVertices | ReadAsPicture;
    case NumberFormat::Srgb:
        return ReadAsPicture | DrawnTo;
    case NumberFormat::Ubnorm:
    case NumberFormat::UbnormNz:
    case NumberFormat::Ubint:
    case NumberFormat::Ubscaled:
        return ReadAsPicture;
    }
    UNREACHABLE_MSG("No known uses for number format {}", static_cast<u32>(number_format));
}

constexpr FormatRow Row(DataFormat data, NumberFormat number, PixelFormat format) {
    return {static_cast<u32>(data), static_cast<u32>(number), format, static_cast<u8>(UsesOfData(data) & UsesOfNumber(number))};
}

// Numbers read as whole values in a float, and signed values around a half, are not here: the shader does that part itself.
constexpr std::array Rows{
    Row(DataFormat::FormatInvalid, NumberFormat::Unorm, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Snorm, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Uscaled, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Sscaled, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Uint, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Sint, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::SnormNz, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Float, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Srgb, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Ubnorm, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::UbnormNz, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Ubint, PixelFormat::None),
    Row(DataFormat::FormatInvalid, NumberFormat::Ubscaled, PixelFormat::None),
    Row(DataFormat::Format8, NumberFormat::Unorm, PixelFormat::R8Unorm),
    Row(DataFormat::Format8, NumberFormat::Snorm, PixelFormat::R8Snorm),
    Row(DataFormat::Format8, NumberFormat::Uint, PixelFormat::R8Uint),
    Row(DataFormat::Format8, NumberFormat::Sint, PixelFormat::R8Sint),
    Row(DataFormat::Format8, NumberFormat::Srgb, PixelFormat::R8Srgb),
    Row(DataFormat::Format16, NumberFormat::Unorm, PixelFormat::R16Unorm),
    Row(DataFormat::Format16, NumberFormat::Snorm, PixelFormat::R16Snorm),
    Row(DataFormat::Format16, NumberFormat::Uint, PixelFormat::R16Uint),
    Row(DataFormat::Format16, NumberFormat::Sint, PixelFormat::R16Sint),
    Row(DataFormat::Format16, NumberFormat::Float, PixelFormat::R16Sfloat),
    Row(DataFormat::Format8_8, NumberFormat::Unorm, PixelFormat::R8G8Unorm),
    Row(DataFormat::Format8_8, NumberFormat::Snorm, PixelFormat::R8G8Snorm),
    Row(DataFormat::Format8_8, NumberFormat::Uint, PixelFormat::R8G8Uint),
    Row(DataFormat::Format8_8, NumberFormat::Sint, PixelFormat::R8G8Sint),
    Row(DataFormat::Format8_8, NumberFormat::Srgb, PixelFormat::R8G8Srgb),
    Row(DataFormat::Format32, NumberFormat::Uint, PixelFormat::R32Uint),
    Row(DataFormat::Format32, NumberFormat::Sint, PixelFormat::R32Sint),
    Row(DataFormat::Format32, NumberFormat::Float, PixelFormat::R32Sfloat),
    Row(DataFormat::Format16_16, NumberFormat::Unorm, PixelFormat::R16G16Unorm),
    Row(DataFormat::Format16_16, NumberFormat::Snorm, PixelFormat::R16G16Snorm),
    Row(DataFormat::Format16_16, NumberFormat::Uint, PixelFormat::R16G16Uint),
    Row(DataFormat::Format16_16, NumberFormat::Sint, PixelFormat::R16G16Sint),
    Row(DataFormat::Format16_16, NumberFormat::Float, PixelFormat::R16G16Sfloat),
    Row(DataFormat::Format10_11_11, NumberFormat::Float, PixelFormat::B10G11R11UfloatPack32),
    Row(DataFormat::Format2_10_10_10, NumberFormat::Unorm, PixelFormat::A2B10G10R10UnormPack32),
    Row(DataFormat::Format2_10_10_10, NumberFormat::Snorm, PixelFormat::A2B10G10R10SnormPack32),
    Row(DataFormat::Format2_10_10_10, NumberFormat::Uint, PixelFormat::A2B10G10R10UintPack32),
    Row(DataFormat::Format2_10_10_10, NumberFormat::Sint, PixelFormat::A2B10G10R10SintPack32),
    Row(DataFormat::Format8_8_8_8, NumberFormat::Unorm, PixelFormat::R8G8B8A8Unorm),
    Row(DataFormat::Format8_8_8_8, NumberFormat::Snorm, PixelFormat::R8G8B8A8Snorm),
    Row(DataFormat::Format8_8_8_8, NumberFormat::Uint, PixelFormat::R8G8B8A8Uint),
    Row(DataFormat::Format8_8_8_8, NumberFormat::Sint, PixelFormat::R8G8B8A8Sint),
    Row(DataFormat::Format8_8_8_8, NumberFormat::Srgb, PixelFormat::R8G8B8A8Srgb),
    Row(DataFormat::Format32_32, NumberFormat::Uint, PixelFormat::R32G32Uint),
    Row(DataFormat::Format32_32, NumberFormat::Sint, PixelFormat::R32G32Sint),
    Row(DataFormat::Format32_32, NumberFormat::Float, PixelFormat::R32G32Sfloat),
    Row(DataFormat::Format16_16_16_16, NumberFormat::Unorm, PixelFormat::R16G16B16A16Unorm),
    Row(DataFormat::Format16_16_16_16, NumberFormat::Snorm, PixelFormat::R16G16B16A16Snorm),
    Row(DataFormat::Format16_16_16_16, NumberFormat::Uint, PixelFormat::R16G16B16A16Uint),
    Row(DataFormat::Format16_16_16_16, NumberFormat::Sint, PixelFormat::R16G16B16A16Sint),
    Row(DataFormat::Format16_16_16_16, NumberFormat::SnormNz, PixelFormat::R16G16B16A16Snorm),
    Row(DataFormat::Format16_16_16_16, NumberFormat::Float, PixelFormat::R16G16B16A16Sfloat),
    Row(DataFormat::Format32_32_32, NumberFormat::Uint, PixelFormat::R32G32B32Uint),
    Row(DataFormat::Format32_32_32, NumberFormat::Sint, PixelFormat::R32G32B32Sint),
    Row(DataFormat::Format32_32_32, NumberFormat::Float, PixelFormat::R32G32B32Sfloat),
    Row(DataFormat::Format32_32_32_32, NumberFormat::Uint, PixelFormat::R32G32B32A32Uint),
    Row(DataFormat::Format32_32_32_32, NumberFormat::Sint, PixelFormat::R32G32B32A32Sint),
    Row(DataFormat::Format32_32_32_32, NumberFormat::Float, PixelFormat::R32G32B32A32Sfloat),
    Row(DataFormat::Format5_6_5, NumberFormat::Unorm, PixelFormat::R5G6B5UnormPack16),
    Row(DataFormat::Format1_5_5_5, NumberFormat::Unorm, PixelFormat::A1R5G5B5UnormPack16),
    Row(DataFormat::Format5_5_5_1, NumberFormat::Unorm, PixelFormat::R5G5B5A1UnormPack16),
    Row(DataFormat::Format4_4_4_4, NumberFormat::Unorm, PixelFormat::B4G4R4A4UnormPack16),
    Row(DataFormat::Format5_9_9_9, NumberFormat::Float, PixelFormat::E5B9G9R9UfloatPack32),
    Row(DataFormat::FormatBc1, NumberFormat::Unorm, PixelFormat::Bc1RgbaUnormBlock),
    Row(DataFormat::FormatBc1, NumberFormat::Srgb, PixelFormat::Bc1RgbaSrgbBlock),
    Row(DataFormat::FormatBc2, NumberFormat::Unorm, PixelFormat::Bc2UnormBlock),
    Row(DataFormat::FormatBc2, NumberFormat::Srgb, PixelFormat::Bc2SrgbBlock),
    Row(DataFormat::FormatBc3, NumberFormat::Unorm, PixelFormat::Bc3UnormBlock),
    Row(DataFormat::FormatBc3, NumberFormat::Srgb, PixelFormat::Bc3SrgbBlock),
    Row(DataFormat::FormatBc4, NumberFormat::Unorm, PixelFormat::Bc4UnormBlock),
    Row(DataFormat::FormatBc4, NumberFormat::Snorm, PixelFormat::Bc4SnormBlock),
    Row(DataFormat::FormatBc5, NumberFormat::Unorm, PixelFormat::Bc5UnormBlock),
    Row(DataFormat::FormatBc5, NumberFormat::Snorm, PixelFormat::Bc5SnormBlock),
    Row(DataFormat::FormatBc6, NumberFormat::Unorm, PixelFormat::Bc6HUfloatBlock),
    Row(DataFormat::FormatBc6, NumberFormat::Snorm, PixelFormat::Bc6HSfloatBlock),
    Row(DataFormat::FormatBc7, NumberFormat::Unorm, PixelFormat::Bc7UnormBlock),
    Row(DataFormat::FormatBc7, NumberFormat::Srgb, PixelFormat::Bc7SrgbBlock),
};

constexpr u32 DataFormats = 64;
constexpr u32 NumberFormats = 16;

constexpr auto Table = [] {
    std::array<PixelFormat, DataFormats * NumberFormats> table{};
    for (const FormatRow& row : Rows) {
        table[row.data * NumberFormats + row.number] = row.format;
    }
    return table;
}();

} // namespace

std::span<const FormatRow> KnownFormats() {
    return Rows;
}

PixelFormat FormatOf(u32 data, u32 number) {
    const PixelFormat format = data < DataFormats && number < NumberFormats ? Table[data * NumberFormats + number] : PixelFormat::None;
    ASSERT_MSG(format != PixelFormat::None || data == static_cast<u32>(DataFormat::FormatInvalid), "Unknown data_format={} and num_format={}", data, number);
    return format;
}

bool StaysBelowOne(u32 number) {
    return number == static_cast<u32>(NumberFormat::Unorm) || number == static_cast<u32>(NumberFormat::Srgb);
}

} // namespace Core::Device
