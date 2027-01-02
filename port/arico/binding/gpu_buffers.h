// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: gpu buffers. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// vertex or work buffers with their views, made when first needed
struct MeshBuffer {
    u8 unused_000[0x38];
    u64 holder; ///< the MeshBufferHolder, 0 = not made yet
    u8 unused_040[0x8];
    u64 vertex_buffer; ///< address of a VertexBuffer
    u64 index_buffer; ///< address of its IndexInfo, 0 = drawn without indices
    u8 unused_058[0x8];
    u64 entry_list; ///< address of entry_count addresses
    u32 entry_count;
    u8 unused_06c[0xc];
    u16 layout_word;
};
static_assert(offsetof(MeshBuffer, holder) == 0x38);
static_assert(offsetof(MeshBuffer, vertex_buffer) == 0x48);
static_assert(offsetof(MeshBuffer, index_buffer) == 0x50);
static_assert(offsetof(MeshBuffer, entry_list) == 0x60);
static_assert(offsetof(MeshBuffer, entry_count) == 0x68);
static_assert(offsetof(MeshBuffer, layout_word) == 0x78);

struct MeshBufferHolder {
    u8 unused_000[0x20];
    u64 buffers; ///< the GpuBuffers, 0 = being rebuilt
};
static_assert(offsetof(MeshBufferHolder, buffers) == 0x20);
static_assert(sizeof(MeshBufferHolder) == 0x28);

/// the GPU side of a MeshBuffer
struct GpuBuffers {
    u8 unused_000[0x48];
    u64 vertex_object; ///< a GpuBufferObject
    u64 index_object; ///< a GpuBufferObject, 0 = none
    u64 other_object; ///< a GpuBufferObject for the vertex shader, 0 = none; emptied each frame like the other two
    u64 streams; ///< address of a list of GpuBufferObject addresses, one a vertex stream
    u32 extra_object_count;
};
static_assert(offsetof(GpuBuffers, vertex_object) == 0x48);
static_assert(offsetof(GpuBuffers, index_object) == 0x50);
static_assert(offsetof(GpuBuffers, other_object) == 0x58);
static_assert(offsetof(GpuBuffers, streams) == 0x60);
static_assert(offsetof(GpuBuffers, extra_object_count) == 0x68);

struct GpuBufferObject {
    u8 unused_000[0x38];
    u64 buffer; ///< the MappedBufferHolder with the GPU's buffer, 0 = has to be made again
    u32 kind; ///< 1 and 2 = filled anew every frame; 2 = may grow
    u32 stride; ///< bytes of one entry
    u32 used_count; ///< entries filled this frame
    u8 unused_04c[0x4];
    u64 memory; ///< the filled bytes
    u32 memory_size; ///< bytes
    u8 unused_05c[0x24];
    u8 state_bits; ///< bit 1 = emptied since the last draw
};
static_assert(offsetof(GpuBufferObject, buffer) == 0x38);
static_assert(offsetof(GpuBufferObject, kind) == 0x40);
static_assert(offsetof(GpuBufferObject, stride) == 0x44);
static_assert(offsetof(GpuBufferObject, used_count) == 0x48);
static_assert(offsetof(GpuBufferObject, memory) == 0x50);
static_assert(offsetof(GpuBufferObject, memory_size) == 0x58);
static_assert(offsetof(GpuBufferObject, state_bits) == 0x80);

/// a buffer with its views
struct GpuBuffer {
    u8 unused_000[0x20];
    u64 buffer;
    u64 input_view; ///< shader view
    u64 write_view; ///< for compute shaders
    u8 unused_038[0x8];
    u32 stride;
};
static_assert(offsetof(GpuBuffer, buffer) == 0x20);
static_assert(offsetof(GpuBuffer, input_view) == 0x28);
static_assert(offsetof(GpuBuffer, write_view) == 0x30);
static_assert(offsetof(GpuBuffer, stride) == 0x40);

/// a GPU buffer the CPU can read
struct MappedBuffer {
    u8 unused_000[0x30];
    u64 data; ///< address of its memory
};
static_assert(offsetof(MappedBuffer, data) == 0x30);

struct MappedBufferHolder {
    u8 unused_000[0x20];
    u64 buffer; ///< the MappedBuffer
    u64 input_view; ///< what a shader reads the buffer through
    u8 unused_030[0x8];
    u64 upload_frame; ///< equal to the RenderDevice's frame_counter: nothing is uploaded again this frame
};
static_assert(offsetof(MappedBufferHolder, upload_frame) == 0x38);
static_assert(offsetof(MappedBufferHolder, buffer) == 0x20);
static_assert(offsetof(MappedBufferHolder, input_view) == 0x28);

/// places in GpuBuffers::streams that our code asks for by number; the lower ones are plain vertex streams
struct StreamNumber {
    enum : u32 {
        CloudDomePoints = 6,
        SkinnedFirst = 8, ///< the skinning shader's first output
        SkinnedSecond = 10, ///< its second output, only with extra constants
        SkinningExtraInput = 11,
        Wetness = 12, ///< wetness values, one a vertex
        OtherWetness = 13,
        SkinningConstants = 33,
        SkinningSecondInput = 35,
        SkinningThirdInput = 36,
        SkinnedThird = 37, ///< its third output
    };
};

} // namespace Core::Binding
