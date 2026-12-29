// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_texture_formats.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Core::Device::Formats {

vk::Format Color(u32 dxgi) {
    using F = vk::Format;
    switch (dxgi) {
    case 1: case 3: return F::eR32G32B32A32Uint;
    case 2: return F::eR32G32B32A32Sfloat;
    case 4: return F::eR32G32B32A32Sint;
    case 6: return F::eR32G32B32Sfloat;
    case 9: case 10: return F::eR16G16B16A16Sfloat;
    case 11: return F::eR16G16B16A16Unorm;
    case 12: return F::eR16G16B16A16Uint;
    case 13: return F::eR16G16B16A16Snorm;
    case 14: return F::eR16G16B16A16Sint;
    case 15: case 17: return F::eR32G32Uint;
    case 16: return F::eR32G32Sfloat;
    case 18: return F::eR32G32Sint;
    case 23: case 24: return F::eA2B10G10R10UnormPack32;
    case 25: return F::eA2B10G10R10UintPack32;
    case 26: return F::eB10G11R11UfloatPack32;
    case 27: case 28: return F::eR8G8B8A8Unorm;
    case 29: return F::eR8G8B8A8Srgb;
    case 30: return F::eR8G8B8A8Uint;
    case 31: return F::eR8G8B8A8Snorm;
    case 32: return F::eR8G8B8A8Sint;
    case 33: case 34: return F::eR16G16Sfloat;
    case 35: return F::eR16G16Unorm;
    case 36: return F::eR16G16Uint;
    case 37: return F::eR16G16Snorm;
    case 38: return F::eR16G16Sint;
    case 39: case 42: return F::eR32Uint;
    case 40: case 41: return F::eR32Sfloat;
    case 43: return F::eR32Sint;
    case 44: case 46: return F::eR32Sfloat; // R24G8 / R24_UNORM_X8: the console keeps such depth as 32 bit float
    case 48: case 49: return F::eR8G8Unorm;
    case 50: return F::eR8G8Uint;
    case 51: return F::eR8G8Snorm;
    case 52: return F::eR8G8Sint;
    case 53: case 54: return F::eR16Sfloat;
    case 55: case 56: return F::eR16Unorm;
    case 57: return F::eR16Uint;
    case 58: return F::eR16Snorm;
    case 59: return F::eR16Sint;
    case 60: case 61: case 65: return F::eR8Unorm;
    case 62: return F::eR8Uint;
    case 63: return F::eR8Snorm;
    case 64: return F::eR8Sint;
    case 70: case 71: return F::eBc1RgbaUnormBlock;
    case 72: return F::eBc1RgbaSrgbBlock;
    case 73: case 74: return F::eBc2UnormBlock;
    case 75: return F::eBc2SrgbBlock;
    case 76: case 77: return F::eBc3UnormBlock;
    case 78: return F::eBc3SrgbBlock;
    case 79: case 80: return F::eBc4UnormBlock;
    case 81: return F::eBc4SnormBlock;
    case 82: case 83: return F::eBc5UnormBlock;
    case 84: return F::eBc5SnormBlock;
    case 85: return F::eR5G6B5UnormPack16;
    case 86: return F::eA1R5G5B5UnormPack16;
    case 87: case 88: return F::eB8G8R8A8Unorm;
    // the console's table gives the typeless forms of these their sRGB format; the two without alpha (92, 93) read alpha as 1 through the view's channels
    case 90: case 91: case 92: case 93: return F::eB8G8R8A8Srgb;
    case 67: return F::eE5B9G9R9UfloatPack32;
    case 94: case 95: return F::eBc6HUfloatBlock;
    case 96: return F::eBc6HSfloatBlock;
    case 97: case 98: return F::eBc7UnormBlock;
    case 99: return F::eBc7SrgbBlock;
    // the display buffer with HDR on: blue in the lowest bits, as in 87 and 88
    case 101: return F::eA2R10G10B10UnormPack32;
    default: return F::eUndefined;
    }
}

vk::Format Depth(u32 dxgi) {
    switch (dxgi) {
    case 39: case 40: case 41: return vk::Format::eD32Sfloat;
    case 19: case 20: case 21: case 22: case 44: case 45: case 46: case 47: return vk::Format::eD32SfloatS8Uint;
    case 53: case 55: case 56: return vk::Format::eD16Unorm;
    default: return vk::Format::eUndefined;
    }
}

bool HasStencil(vk::Format format) {
    return format == vk::Format::eD32SfloatS8Uint;
}
bool IsStencilView(u32 dxgi) {
    return dxgi == 22 || dxgi == 47; // the two typeless formats that name the stencil part
}

u32 TexelBytes(vk::Format f) {
    using F = vk::Format;
    switch (f) {
    case F::eR8Unorm: case F::eR8Snorm: case F::eR8Uint: case F::eR8Sint: case F::eR8Srgb: return 1;
    case F::eR8G8Unorm: case F::eR8G8Snorm: case F::eR8G8Uint: case F::eR8G8Sint: case F::eR16Unorm: case F::eR16Snorm: case F::eR16Uint: case F::eR16Sint:
    case F::eR16Sfloat: case F::eB5G6R5UnormPack16: case F::eR5G6B5UnormPack16: case F::eA1R5G5B5UnormPack16: case F::eB5G5R5A1UnormPack16: case F::eR4G4B4A4UnormPack16:
    case F::eB4G4R4A4UnormPack16: return 2;
    case F::eR8G8B8A8Unorm: case F::eR8G8B8A8Snorm: case F::eR8G8B8A8Uint: case F::eR8G8B8A8Sint: case F::eR8G8B8A8Srgb: case F::eB8G8R8A8Unorm: case F::eB8G8R8A8Srgb:
    case F::eA2B10G10R10UnormPack32: case F::eA2R10G10B10UnormPack32: case F::eA2B10G10R10UintPack32: case F::eB10G11R11UfloatPack32: case F::eE5B9G9R9UfloatPack32:
    case F::eR16G16Unorm: case F::eR16G16Snorm: case F::eR16G16Uint: case F::eR16G16Sint: case F::eR16G16Sfloat: case F::eR32Uint: case F::eR32Sint: case F::eR32Sfloat:
    case F::eA8B8G8R8UnormPack32: case F::eA8B8G8R8SrgbPack32: return 4;
    case F::eR16G16B16A16Unorm: case F::eR16G16B16A16Snorm: case F::eR16G16B16A16Uint: case F::eR16G16B16A16Sint: case F::eR16G16B16A16Sfloat: case F::eR32G32Uint:
    case F::eR32G32Sint: case F::eR32G32Sfloat: return 8;
    case F::eR32G32B32A32Uint: case F::eR32G32B32A32Sint: case F::eR32G32B32A32Sfloat: return 16;
    default: return 0;
    }
}

Block BlockOf(vk::Format format) {
    const std::array<uint8_t, 3> extent = vk::blockExtent(format);
    return {extent[0], extent[1], vk::blockSize(format)};
}

} // namespace Core::Device::Formats
