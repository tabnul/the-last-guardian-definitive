// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: texture. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a texture resource of the game
struct Texture {
    u8 unused_000[0x68];
    u64 loaded_level; ///< address of the TextureLevel that is there, 0 = the whole texture
    u8 unused_070[0x14];
    u32 width; ///< used when no image is loaded
    u32 height;
};
static_assert(offsetof(Texture, loaded_level) == 0x68);
static_assert(offsetof(Texture, width) == 0x84);
static_assert(offsetof(Texture, height) == 0x88);

/// the size of the part of a texture that is loaded
struct TextureLevel {
    u8 unused_000[0x10];
    u32 width;
    u32 height;
};
static_assert(offsetof(TextureLevel, width) == 0x10);
static_assert(offsetof(TextureLevel, height) == 0x14);

} // namespace Core::Binding
