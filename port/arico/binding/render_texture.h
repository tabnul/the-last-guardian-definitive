// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: render texture. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a texture that can be drawn into and read
struct RenderTexture {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x14];
    u32 cleared_words[3]; ///< set to zero with the width when it is made
    u32 width;
    u32 height;
    u8 unused_034[0x8];
    u32 samples;
    u64 texture;
    u64 shader_view;
    u64 write_view; ///< for compute shaders
    u8 unused_058[0x8];
    u64 target_view; ///< the GraphicsView
};
static_assert(offsetof(RenderTexture, references) == 0x8);
static_assert(offsetof(RenderTexture, cleared_words) == 0x20);
static_assert(offsetof(RenderTexture, width) == 0x2c);
static_assert(offsetof(RenderTexture, height) == 0x30);
static_assert(offsetof(RenderTexture, samples) == 0x3c);
static_assert(offsetof(RenderTexture, texture) == 0x40);
static_assert(offsetof(RenderTexture, shader_view) == 0x48);
static_assert(offsetof(RenderTexture, write_view) == 0x50);
static_assert(offsetof(RenderTexture, target_view) == 0x60);
static_assert(sizeof(RenderTexture) == 0x68);

/// the graphics library's side of a game texture
struct GpuTexture {
    u8 unused_000[0x48];
    u64 shader_view;
    u64 write_view; ///< the view a compute shader writes through
};
static_assert(offsetof(GpuTexture, shader_view) == 0x48);
static_assert(offsetof(GpuTexture, write_view) == 0x50);

/// a texture of the game
struct GameTexture {
    u8 unused_000[0x40];
    u64 texture; ///< the GraphicsTexture
    u8 unused_048[0x4];
    u32 dimension; ///< 3 = cube
    u32 format;
    u8 unused_054[0xc];
    u32 load_state; ///< 2 and up: not drawn
};
static_assert(offsetof(GameTexture, texture) == 0x40);
static_assert(offsetof(GameTexture, dimension) == 0x4c);
static_assert(offsetof(GameTexture, format) == 0x50);
static_assert(offsetof(GameTexture, load_state) == 0x60);

/// a depth texture with its views
struct DepthTarget {
    u8 unused_000[0x28];
    u64 has_other_texture; ///< not 0: other_texture is the one to use
    u64 target_view; ///< the GraphicsView that is bound and cleared
    u8 unused_038[0x10];
    u64 depth_view;
    u64 texture; ///< the GpuTexture that holds it
    u64 other_texture; ///< the RenderTexture
    u32 width;
    u32 height;
};
static_assert(offsetof(DepthTarget, has_other_texture) == 0x28);
static_assert(offsetof(DepthTarget, target_view) == 0x30);
static_assert(offsetof(DepthTarget, depth_view) == 0x48);
static_assert(offsetof(DepthTarget, texture) == 0x50);
static_assert(offsetof(DepthTarget, other_texture) == 0x58);
static_assert(offsetof(DepthTarget, width) == 0x60);
static_assert(offsetof(DepthTarget, height) == 0x64);

/// up to six textures drawn into together
struct TargetSet {
    u8 unused_000[0x20];
    u64 textures[6]; ///< the RenderTextures
    u64 target_views[6];
    u32 count;
    u32 width;
    u32 height;
    u8 unused_08c[0x4];
};
static_assert(offsetof(TargetSet, textures) == 0x20);
static_assert(offsetof(TargetSet, target_views) == 0x50);
static_assert(offsetof(TargetSet, count) == 0x80);
static_assert(offsetof(TargetSet, width) == 0x84);
static_assert(offsetof(TargetSet, height) == 0x88);
static_assert(sizeof(TargetSet) == 0x90);

/// a texture of the picture filters with its views
struct PostTarget {
    u8 unused_000[0x8];
    u64 texture;
    u64 shader_view;
    u64 write_view;
    u64 target_view;
};
static_assert(offsetof(PostTarget, texture) == 0x8);
static_assert(offsetof(PostTarget, shader_view) == 0x10);
static_assert(offsetof(PostTarget, write_view) == 0x18);
static_assert(offsetof(PostTarget, target_view) == 0x20);
static_assert(sizeof(PostTarget) == 0x28);

} // namespace Core::Binding
