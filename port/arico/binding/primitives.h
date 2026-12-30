// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: primitives. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct PrimitiveDrawer {
    float line_height;
    u8 unused_004[0x24];
    u64 glyphs; ///< address of the FontGlyph entries, the first for character 0x1f
    u64 font_texture; ///< address of a Texture
    u8 unused_038[0x128];
    u64 material; ///< address of a PrimitiveMaterial
    u64 buffers; ///< address of the PrimitiveBuffers
    u8 unused_170[0x10];
    GameArray items; ///< PrimitiveItem
    GameArray boxes;
    GameArray lines;
    GameArray triangles;
    GameArray custom_draws;
    GameArray points;
    GameArray rects; ///< ScreenRect; the first is the whole screen
    u64 strings; ///< address; the items hold offsets in it
};
static_assert(offsetof(PrimitiveDrawer, line_height) == 0x0);
static_assert(offsetof(PrimitiveDrawer, glyphs) == 0x28);
static_assert(offsetof(PrimitiveDrawer, font_texture) == 0x30);
static_assert(offsetof(PrimitiveDrawer, material) == 0x160);
static_assert(offsetof(PrimitiveDrawer, buffers) == 0x168);
static_assert(offsetof(PrimitiveDrawer, items) == 0x180);
static_assert(offsetof(PrimitiveDrawer, boxes) == 0x198);
static_assert(offsetof(PrimitiveDrawer, lines) == 0x1b0);
static_assert(offsetof(PrimitiveDrawer, triangles) == 0x1c8);
static_assert(offsetof(PrimitiveDrawer, custom_draws) == 0x1e0);
static_assert(offsetof(PrimitiveDrawer, points) == 0x1f8);
static_assert(offsetof(PrimitiveDrawer, rects) == 0x210);
static_assert(offsetof(PrimitiveDrawer, strings) == 0x228);

struct PrimitiveBuffers {
    u8 unused_000[0x48];
    u64 vertices; ///< address of a VertexBuffer
    u8 unused_050[0x8];
    u64 rects; ///< address of a VertexBuffer
};
static_assert(offsetof(PrimitiveBuffers, vertices) == 0x48);
static_assert(offsetof(PrimitiveBuffers, rects) == 0x58);

struct PrimitiveMaterial {
    u8 unused_000[0x40];
    u64 texture; ///< address, counted
};
static_assert(offsetof(PrimitiveMaterial, texture) == 0x40);

/// a text or a textured rectangle
struct PrimitiveItem {
    u64 texture; ///< address
    float x;
    float y;
    float width; ///< of a text its scale, of a line its end point
    float height;
    float texture_left;
    float texture_top;
    float texture_right;
    float texture_bottom;
    float line_thickness;
    u32 colour;
    u32 string_offset; ///< 0: not a text
    u16 clip_rect; ///< index of a ScreenRect
    u8 item_flags; ///< 1: custom font, 2: clipped, 4: a line
    u8 unused_037[0x1];
};
static_assert(offsetof(PrimitiveItem, texture) == 0x0);
static_assert(offsetof(PrimitiveItem, x) == 0x8);
static_assert(offsetof(PrimitiveItem, y) == 0xc);
static_assert(offsetof(PrimitiveItem, width) == 0x10);
static_assert(offsetof(PrimitiveItem, height) == 0x14);
static_assert(offsetof(PrimitiveItem, texture_left) == 0x18);
static_assert(offsetof(PrimitiveItem, texture_top) == 0x1c);
static_assert(offsetof(PrimitiveItem, texture_right) == 0x20);
static_assert(offsetof(PrimitiveItem, texture_bottom) == 0x24);
static_assert(offsetof(PrimitiveItem, line_thickness) == 0x28);
static_assert(offsetof(PrimitiveItem, colour) == 0x2c);
static_assert(offsetof(PrimitiveItem, string_offset) == 0x30);
static_assert(offsetof(PrimitiveItem, clip_rect) == 0x34);
static_assert(offsetof(PrimitiveItem, item_flags) == 0x36);
static_assert(sizeof(PrimitiveItem) == 0x38);

struct FontGlyph {
    u16 left;
    u16 top;
    u16 right;
    u16 bottom;
    s16 offset;
    s16 width;
    s16 advance;
    u8 unused_00e[0x2];
};
static_assert(offsetof(FontGlyph, left) == 0x0);
static_assert(offsetof(FontGlyph, top) == 0x2);
static_assert(offsetof(FontGlyph, right) == 0x4);
static_assert(offsetof(FontGlyph, bottom) == 0x6);
static_assert(offsetof(FontGlyph, offset) == 0x8);
static_assert(offsetof(FontGlyph, width) == 0xa);
static_assert(offsetof(FontGlyph, advance) == 0xc);
static_assert(sizeof(FontGlyph) == 0x10);

struct ScreenRect {
    float x;
    float y;
    float width;
    float height;
};
static_assert(offsetof(ScreenRect, x) == 0x0);
static_assert(offsetof(ScreenRect, y) == 0x4);
static_assert(offsetof(ScreenRect, width) == 0x8);
static_assert(offsetof(ScreenRect, height) == 0xc);
static_assert(sizeof(ScreenRect) == 0x10);

struct PrimitiveVertex {
    float x;
    float y;
    float depth;
    u32 colour;
    float texture_x;
    float texture_y;
};
static_assert(offsetof(PrimitiveVertex, x) == 0x0);
static_assert(offsetof(PrimitiveVertex, y) == 0x4);
static_assert(offsetof(PrimitiveVertex, depth) == 0x8);
static_assert(offsetof(PrimitiveVertex, colour) == 0xc);
static_assert(offsetof(PrimitiveVertex, texture_x) == 0x10);
static_assert(offsetof(PrimitiveVertex, texture_y) == 0x14);
static_assert(sizeof(PrimitiveVertex) == 0x18);

} // namespace Core::Binding
