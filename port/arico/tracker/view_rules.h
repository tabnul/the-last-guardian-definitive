// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <bit>

#include "arico/device/device_interface.h"
#include "arico/tracker/copy_rules.h"

/// Which part of a texture a view of the game shows, and as what: the rules alone, without anything of the graphics card. The images are in vk/vk_images.cpp.
namespace Core::Tracker {

enum class ViewShape : u8 { Line, LineArray, Flat, FlatArray, Volume, Cube, CubeArray };

/// The texture a view is made of
struct ViewedTexture {
    TextureShape shape;
    bool cube{}; ///< the game made it as a cube map
};

struct ViewPart {
    ViewShape shape{ViewShape::Flat};
    u32 first_mip{}, mips{1}, first_layer{}, layers{1};
    bool clamped{}; ///< the description asked for more than the texture has
    bool operator==(const ViewPart&) const = default;
};

/// Mips of a full chain
[[nodiscard]] inline u32 FullMips(u32 width, u32 height, u32 depth) {
    return static_cast<u32>(std::bit_width(std::max({width, height, depth, 1u})));
}

/// The whole of a texture, for a view the game gave no description
[[nodiscard]] inline ViewPart WholeTexture(Device::ViewKind kind, const ViewedTexture& texture) {
    const TextureShape& t = texture.shape;
    ViewPart part{.first_mip = 0, .mips = t.mips, .first_layer = 0, .layers = t.layers};
    switch (t.kind) {
    case TextureShape::Kind::Line: part.shape = t.layers > 1 ? ViewShape::LineArray : ViewShape::Line; break;
    case TextureShape::Kind::Volume: part.shape = ViewShape::Volume; break;
    case TextureShape::Kind::Flat:
        if (texture.cube) {
            // a cube texture with more than six faces is read as an array of cubes, and written as an array of flat layers
            part.shape = t.layers <= 6 ? ViewShape::Cube : kind == Device::ViewKind::ShaderResource ? ViewShape::CubeArray : ViewShape::FlatArray;
        } else {
            part.shape = t.layers > 1 ? ViewShape::FlatArray : ViewShape::Flat;
        }
        break;
    }
    return part;
}

/// The part a view shows; false: it is a view of a buffer. The numbers of a view's dimension and the order of its fields are Direct3D 11's, one list per kind of view.
[[nodiscard]] inline bool ViewedPart(const Device::ViewDescription& view, const ViewedTexture& texture, ViewPart& out) {
    using Device::ViewKind;
    const TextureShape& t = texture.shape;
    out = WholeTexture(view.kind, texture);
    if (view.whole) {
        return true;
    }
    const auto& d = view.range;
    const auto part = [&out](ViewShape shape, u32 first_mip, u32 mips, u32 first_layer, u32 layers) { out = {shape, first_mip, mips, first_layer, layers, false}; };
    switch (view.kind) {
    case ViewKind::ShaderResource:
        switch (view.dimension) {
        case 1: case 11: return false;
        case 2: part(ViewShape::Line, d[0], d[1], 0, 1); break;
        case 3: part(ViewShape::LineArray, d[0], d[1], d[2], d[3]); break;
        case 4: part(ViewShape::Flat, d[0], d[1], 0, 1); break;
        case 5: part(ViewShape::FlatArray, d[0], d[1], d[2], d[3]); break;
        case 6: part(ViewShape::Flat, 0, 1, 0, 1); break;
        case 7: part(ViewShape::FlatArray, 0, 1, d[0], d[1]); break;
        case 8: part(ViewShape::Volume, d[0], d[1], 0, 1); break;
        case 9: part(ViewShape::Cube, d[0], d[1], 0, 6); break;
        case 10: part(ViewShape::CubeArray, d[0], d[1], d[2], d[3] * 6); break;
        default: return true;
        }
        break;
    case ViewKind::DepthStencil: // the flags word comes first, before the mip and the layers
        switch (view.dimension) {
        case 1: part(ViewShape::Line, d[1], 1, 0, 1); break;
        case 2: part(ViewShape::LineArray, d[1], 1, d[2], d[3]); break;
        case 3: part(ViewShape::Flat, d[1], 1, 0, 1); break;
        case 4: part(ViewShape::FlatArray, d[1], 1, d[2], d[3]); break;
        case 5: part(ViewShape::Flat, 0, 1, 0, 1); break;
        case 6: part(ViewShape::FlatArray, 0, 1, d[1], d[2]); break;
        default: out.mips = 1; return true;
        }
        break;
    case ViewKind::RenderTarget:
    case ViewKind::UnorderedAccess:
        switch (view.dimension) {
        case 1: return false;
        case 2: part(ViewShape::Line, d[0], 1, 0, 1); break;
        case 3: part(ViewShape::LineArray, d[0], 1, d[1], d[2]); break;
        case 4: part(ViewShape::Flat, d[0], 1, 0, 1); break;
        case 5: part(ViewShape::FlatArray, d[0], 1, d[1], d[2]); break;
        case 6: part(ViewShape::Flat, 0, 1, 0, 1); break;
        case 7: part(ViewShape::FlatArray, 0, 1, d[0], d[1]); break;
        case 8: part(ViewShape::Volume, d[0], 1, 0, 1); break;
        default: out.mips = 1; return true;
        }
        break;
    }
    // "all that remain" (-1, or 0) and what the texture does not have
    const auto limit = [&out](u32& first, u32& count, u32 have) {
        if (first >= have) {
            first = have - 1, out.clamped = true;
        }
        const bool rest = count == ~0u || count == 0;
        if (rest || count > have - first) {
            out.clamped |= !rest;
            count = have - first;
        }
    };
    limit(out.first_mip, out.mips, t.mips);
    if (t.kind == TextureShape::Kind::Volume) {
        out.first_layer = 0, out.layers = 1;
        out.shape = ViewShape::Volume;
        return true;
    }
    limit(out.first_layer, out.layers, t.layers);
    if ((out.shape == ViewShape::Cube && (!texture.cube || out.layers != 6)) || (out.shape == ViewShape::CubeArray && (!texture.cube || out.layers % 6 != 0)) ||
        (out.shape == ViewShape::Flat && out.layers > 1)) {
        out.shape = ViewShape::FlatArray;
    }
    return true;
}

/// A shader may declare a view in another shape than the game made it: may the same part be shown as `want`? `cubes` says whether the image can be seen as cubes.
[[nodiscard]] inline bool MayShowAs(const ViewPart& part, ViewShape want, bool cubes) {
    using S = ViewShape;
    switch (part.shape) {
    case S::Cube:
    case S::CubeArray: return want == S::FlatArray;
    case S::Flat: return want == S::FlatArray;
    case S::FlatArray: return (want == S::Flat && part.layers == 1) || ((want == S::Cube || want == S::CubeArray) && cubes && part.layers % 6 == 0);
    case S::Line: return want == S::LineArray;
    case S::LineArray: return want == S::Line;
    case S::Volume: return false;
    }
    return false;
}

/// How a view reads its channels: what each of r g b a gives. The game's own order comes from the description, `channels` is how many the format has, `swapped` says that
/// the console keeps blue and red the other way around than the format we use for it.
enum class Channel : u8 { Red, Green, Blue, Alpha, Zero, One };
[[nodiscard]] inline std::array<Channel, 4> ViewChannels(const std::array<u8, 4>& swizzle, u32 channels, bool swapped) {
    std::array<Channel, 4> out{};
    for (u32 c = 0; c < 4; ++c) {
        const u32 from = swizzle[c];
        if (from >= 6) { // what the format itself gives
            out[c] = c < channels ? static_cast<Channel>(c) : c == 3 ? Channel::One : Channel::Zero;
        } else if (from >= 4) {
            out[c] = from == 4 ? Channel::Zero : Channel::One;
        } else {
            out[c] = static_cast<Channel>(swapped && (from == 0 || from == 2) ? 2 - from : from);
        }
    }
    return out;
}

} // namespace Core::Tracker
