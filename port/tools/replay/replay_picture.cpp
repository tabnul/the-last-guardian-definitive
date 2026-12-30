// SPDX-License-Identifier: GPL-2.0-or-later
#include "tools/replay/replay_picture.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <fmt/format.h>
#include <miniz.h>

namespace Core::Replay {
namespace {

u8 Byte(float value) { return static_cast<u8>(std::lround(std::clamp(std::isnan(value) ? 0.f : value, 0.f, 1.f) * 255.f)); }

/// A float without a sign: 5 bits of exponent, then `bits` of fraction
float SmallFloat(u32 value, u32 bits) {
    const u32 fraction = value & ((1u << bits) - 1), exponent = (value >> bits) & 31;
    const float part = static_cast<float>(fraction) / static_cast<float>(1u << bits);
    return exponent == 0 ? std::ldexp(part, -14) : std::ldexp(1.f + part, static_cast<int>(exponent) - 15); // (infinity becomes a large number: white, as it is)
}
float Half(u32 value) { return (value & 0x8000) != 0 ? 0.f : SmallFloat(value & 0x7fff, 10); }

} // namespace

bool ToPicture(VkFormat format, u32 width, u32 height, std::span<const u8> texels, Picture& out, std::string& error, bool bright) {
    const u64 count = u64{width} * height, texel = format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    if (count == 0 || texels.size() < count * texel) {
        error = "the picture's bytes do not fit its size";
        return false;
    }
    out = {.width = width, .height = height, .rgb = std::vector<u8>(count * 3)};
    const auto each = [&](auto&& one) {
        for (u64 i = 0; i < count; ++i) {
            u32 value = 0;
            std::memcpy(&value, texels.data() + i * texel, 4);
            one(value, texels.data() + i * texel, out.rgb.data() + i * 3);
        }
        return true;
    };
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return each([](u32 v, const u8*, u8* to) { to[0] = v & 255, to[1] = v >> 8 & 255, to[2] = v >> 16 & 255; });
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: return each([](u32 v, const u8*, u8* to) { to[0] = v >> 16 & 255, to[1] = v >> 8 & 255, to[2] = v & 255; });
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return each([](u32 v, const u8*, u8* to) { to[0] = v >> 2 & 255, to[1] = v >> 12 & 255, to[2] = v >> 22 & 255; });
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return each([](u32 v, const u8*, u8* to) { to[0] = v >> 22 & 255, to[1] = v >> 12 & 255, to[2] = v >> 2 & 255; });
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return each([bright](u32 v, const u8*, u8* to) {
            const auto one = [bright](float x) { return Byte(bright ? x / (1.f + x) : x); };
            to[0] = one(SmallFloat(v & 0x7ff, 6)), to[1] = one(SmallFloat(v >> 11 & 0x7ff, 6)), to[2] = one(SmallFloat(v >> 22, 5));
        });
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return each([](u32, const u8* from, u8* to) {
            for (u32 c = 0; c < 3; ++c) {
                to[c] = Byte(Half(from[c * 2] | u32{from[c * 2 + 1]} << 8));
            }
        });
    default: break;
    }
    error = fmt::format("a picture in Vulkan format {} cannot be written as a PNG", static_cast<int>(format));
    return false;
}

bool OneColour(const Picture& picture) {
    for (size_t i = 3; i < picture.rgb.size(); ++i) {
        if (picture.rgb[i] != picture.rgb[i - 3]) {
            return false;
        }
    }
    return true;
}

Difference Compare(const Picture& a, const Picture& b, u32 tolerance) {
    Difference d;
    for (u64 i = 0; i < u64{a.width} * a.height; ++i) {
        u32 most = 0;
        for (u32 c = 0; c < 3; ++c) {
            most = std::max(most, static_cast<u32>(std::abs(a.rgb[i * 3 + c] - b.rgb[i * 3 + c])));
        }
        d.pixels += most > tolerance ? 1 : 0;
        if (most > d.largest) {
            d.largest = most, d.x = static_cast<u32>(i % a.width), d.y = static_cast<u32>(i / a.width);
        }
    }
    return d;
}

bool WritePng(const std::filesystem::path& path, const Picture& picture, std::string& error) {
    size_t bytes = 0;
    void* const png = tdefl_write_image_to_png_file_in_memory_ex(picture.rgb.data(), static_cast<int>(picture.width), static_cast<int>(picture.height), 3, &bytes, 3, MZ_FALSE);
    if (png == nullptr) {
        error = "no memory for the PNG";
        return false;
    }
    std::ofstream out{path, std::ios::binary};
    out.write(static_cast<const char*>(png), static_cast<std::streamsize>(bytes));
    out.close();
    mz_free(png);
    if (!out) {
        error = "cannot write " + std::string{reinterpret_cast<const char*>(path.u8string().c_str())};
        return false;
    }
    return true;
}

} // namespace Core::Replay
