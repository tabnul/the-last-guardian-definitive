// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: mesh. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct PartGeometry {
    u8 unused_000[0x40];
    u64 texture;
    u8 unused_048[0x8];
    u64 fallback_material; ///< address; used when the part has none
    u8 unused_058[0x18];
    u64 blend_values;
    u8 blend_bits;
};
static_assert(offsetof(PartGeometry, texture) == 0x40);
static_assert(offsetof(PartGeometry, fallback_material) == 0x50);
static_assert(offsetof(PartGeometry, blend_values) == 0x70);
static_assert(offsetof(PartGeometry, blend_bits) == 0x78);

/// also holds indices; the vertex rings of the primitive drawer are the same record
struct VertexBuffer {
    u8 unused_000[0x38];
    u64 owner; ///< address of a BufferOwner; none = the data is at the address below
    u32 storage_kind; ///< 1 and 2: the data is its own
    u32 stride;
    u32 vertex_count;
    u8 unused_04c[0x4];
    u64 data; ///< address
    u32 byte_count;
};
static_assert(offsetof(VertexBuffer, owner) == 0x38);
static_assert(offsetof(VertexBuffer, storage_kind) == 0x40);
static_assert(offsetof(VertexBuffer, stride) == 0x44);
static_assert(offsetof(VertexBuffer, vertex_count) == 0x48);
static_assert(offsetof(VertexBuffer, data) == 0x50);
static_assert(offsetof(VertexBuffer, byte_count) == 0x58);

struct BufferOwner {
    u8 unused_000[0x20];
    u64 buffer; ///< address of a MappedBuffer
};
static_assert(offsetof(BufferOwner, buffer) == 0x20);

} // namespace Core::Binding
