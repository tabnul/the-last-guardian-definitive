// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include "base/types.h"

/// The formats of the pictures, targets and vertex inputs the game uses, by a plain name of our own. The game holds a format as two numbers: how the bits are
/// divided and how they are read. `vk/vk_convert` gives each name its Vulkan format; the names are the same on both sides, so the two lists cannot drift apart.
namespace Core::Device {

#define ARICO_PIXEL_FORMATS(X) \
    X(R8Unorm) X(R8Snorm) X(R8Uint) X(R8Sint) X(R8Srgb) X(R16Unorm) X(R16Snorm) X(R16Uint) X(R16Sint) X(R16Sfloat) X(R8G8Unorm) X(R8G8Snorm) X(R8G8Uint) \
    X(R8G8Sint) X(R8G8Srgb) X(R32Uint) X(R32Sint) X(R32Sfloat) X(R16G16Unorm) X(R16G16Snorm) X(R16G16Uint) X(R16G16Sint) X(R16G16Sfloat) \
    X(B10G11R11UfloatPack32) X(A2B10G10R10UnormPack32) X(A2B10G10R10SnormPack32) X(A2B10G10R10UintPack32) X(A2B10G10R10SintPack32) X(R8G8B8A8Unorm) \
    X(R8G8B8A8Snorm) X(R8G8B8A8Uint) X(R8G8B8A8Sint) X(R8G8B8A8Srgb) X(R32G32Uint) X(R32G32Sint) X(R32G32Sfloat) X(R16G16B16A16Unorm) \
    X(R16G16B16A16Snorm) X(R16G16B16A16Uint) X(R16G16B16A16Sint) X(R16G16B16A16Sfloat) X(R32G32B32Uint) X(R32G32B32Sint) X(R32G32B32Sfloat) \
    X(R32G32B32A32Uint) X(R32G32B32A32Sint) X(R32G32B32A32Sfloat) X(R5G6B5UnormPack16) X(A1R5G5B5UnormPack16) X(R5G5B5A1UnormPack16) \
    X(B4G4R4A4UnormPack16) X(E5B9G9R9UfloatPack32) X(Bc1RgbaUnormBlock) X(Bc1RgbaSrgbBlock) X(Bc2UnormBlock) X(Bc2SrgbBlock) X(Bc3UnormBlock) \
    X(Bc3SrgbBlock) X(Bc4UnormBlock) X(Bc4SnormBlock) X(Bc5UnormBlock) X(Bc5SnormBlock) X(Bc6HUfloatBlock) X(Bc6HSfloatBlock) X(Bc7UnormBlock) \
    X(Bc7SrgbBlock)

enum class PixelFormat : u8 {
    None,
#define ARICO_FORMAT_NAME(name) name,
    ARICO_PIXEL_FORMATS(ARICO_FORMAT_NAME)
#undef ARICO_FORMAT_NAME
};

/// What a format can be used for on the console (bits)
enum FormatUse : u8 {
    ReadAsVertices = 1, ///< in a buffer
    ReadAsPicture = 2,  ///< sampled and copied
    WrittenAsPicture = 4,
    DrawnTo = 8,
};

struct FormatRow {
    u32 data;   ///< how the bits are divided
    u32 number; ///< how they are read
    PixelFormat format;
    u8 uses;    ///< FormatUse
};
/// Every pair of numbers we know.
[[nodiscard]] std::span<const FormatRow> KnownFormats();

/// The format of the two numbers. `None` for "no format"; a pair we do not know stops the program with a message.
[[nodiscard]] PixelFormat FormatOf(u32 data, u32 number);

/// True when values of this kind of number lie between 0 and 1.
[[nodiscard]] bool StaysBelowOne(u32 number);

} // namespace Core::Device
