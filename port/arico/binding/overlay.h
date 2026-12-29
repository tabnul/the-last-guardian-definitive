// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: overlay. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// the overlay of one side of the frame
struct OverlayBatch {
    GameArray layers; ///< of OverlayLayer
    u64 emptied_value; ///< set to 0 together with the counts; what it holds is not known
    u32 shape_count; ///< of all layers; each makes at most 0x60 vertices
    u32 quad_count; ///< each makes 6 vertices
    u32 triangle_count; ///< each makes 3 vertices
    u8 unused_02c[0xc];
    u64 buffers; ///< the GpuBuffers
    GameArray records; ///< of OverlayRecord, one for each layer
};
static_assert(offsetof(OverlayBatch, layers) == 0x0);
static_assert(offsetof(OverlayBatch, emptied_value) == 0x18);
static_assert(offsetof(OverlayBatch, shape_count) == 0x20);
static_assert(offsetof(OverlayBatch, quad_count) == 0x24);
static_assert(offsetof(OverlayBatch, triangle_count) == 0x28);
static_assert(offsetof(OverlayBatch, buffers) == 0x38);
static_assert(offsetof(OverlayBatch, records) == 0x40);

struct OverlayPoint {
    float x;
    float y;
};
static_assert(offsetof(OverlayPoint, x) == 0x0);
static_assert(offsetof(OverlayPoint, y) == 0x4);
static_assert(sizeof(OverlayPoint) == 0x8);

/// texture coordinates
struct OverlayTexel {
    float u;
    float v;
};
static_assert(offsetof(OverlayTexel, u) == 0x0);
static_assert(offsetof(OverlayTexel, v) == 0x4);
static_assert(sizeof(OverlayTexel) == 0x8);

struct OverlayLayer {
    GameArray shapes; ///< of OverlayShape
    GameArray quads; ///< of OverlayQuad
    GameArray triangles; ///< of OverlayTriangle
    u64 textures[2]; ///< counted references
    u8 unused_058[0x8];
    float rectangles[8];
    u32 texture_handle; ///< entry in the engine's table of textures
    u32 copied_word;
    u8 unused_088[0x8];
};
static_assert(offsetof(OverlayLayer, shapes) == 0x0);
static_assert(offsetof(OverlayLayer, quads) == 0x18);
static_assert(offsetof(OverlayLayer, triangles) == 0x30);
static_assert(offsetof(OverlayLayer, textures) == 0x48);
static_assert(offsetof(OverlayLayer, rectangles) == 0x60);
static_assert(offsetof(OverlayLayer, texture_handle) == 0x80);
static_assert(offsetof(OverlayLayer, copied_word) == 0x84);
static_assert(sizeof(OverlayLayer) == 0x90);

/// a ring of eight points around a centre
struct OverlayShape {
    OverlayPoint centre;
    OverlayPoint ring[8];
    u8 unused_048[0x8];
    OverlayTexel first_texel;
    OverlayTexel last_texel;
    u32 colour;
    u8 curved;
    u8 unused_065[0x7];
    float corner_weights[8]; ///< above 1 = the corner curves
    u8 unused_08c[0x4];
};
static_assert(offsetof(OverlayShape, centre) == 0x0);
static_assert(offsetof(OverlayShape, ring) == 0x8);
static_assert(offsetof(OverlayShape, first_texel) == 0x50);
static_assert(offsetof(OverlayShape, last_texel) == 0x58);
static_assert(offsetof(OverlayShape, colour) == 0x60);
static_assert(offsetof(OverlayShape, curved) == 0x64);
static_assert(offsetof(OverlayShape, corner_weights) == 0x6c);
static_assert(sizeof(OverlayShape) == 0x90);

struct OverlayQuad {
    OverlayPoint points[4];
    OverlayTexel first_texel;
    OverlayTexel last_texel;
    u32 colour;
    u8 unused_034[0xc];
};
static_assert(offsetof(OverlayQuad, points) == 0x0);
static_assert(offsetof(OverlayQuad, first_texel) == 0x20);
static_assert(offsetof(OverlayQuad, last_texel) == 0x28);
static_assert(offsetof(OverlayQuad, colour) == 0x30);
static_assert(sizeof(OverlayQuad) == 0x40);

struct OverlayTriangle {
    OverlayPoint points[3];
    OverlayTexel texels[3];
    u32 colours[3];
};
static_assert(offsetof(OverlayTriangle, points) == 0x0);
static_assert(offsetof(OverlayTriangle, texels) == 0x18);
static_assert(offsetof(OverlayTriangle, colours) == 0x30);
static_assert(sizeof(OverlayTriangle) == 0x3c);

/// what is drawn for one layer
struct OverlayRecord {
    u64 textures[2]; ///< counted references
    float rectangles[8];
    u32 texture_handle;
    u32 copied_word;
    u16 first_vertex;
    u16 triangle_count;
    u8 unused_03c[0x4];
};
static_assert(offsetof(OverlayRecord, textures) == 0x0);
static_assert(offsetof(OverlayRecord, rectangles) == 0x10);
static_assert(offsetof(OverlayRecord, texture_handle) == 0x30);
static_assert(offsetof(OverlayRecord, copied_word) == 0x34);
static_assert(offsetof(OverlayRecord, first_vertex) == 0x38);
static_assert(offsetof(OverlayRecord, triangle_count) == 0x3a);
static_assert(sizeof(OverlayRecord) == 0x40);

/// "the list the game's interface is drawn into"
struct UiDrawList {
    u8 unused_000[0x18];
    u64 state; ///< address of a UiState
};
static_assert(offsetof(UiDrawList, state) == 0x18);

/// "how the list's next entries are drawn"
struct UiState {
    u8 unused_000[0x84];
    u32 changed;
};
static_assert(offsetof(UiState, changed) == 0x84);

} // namespace Core::Binding
