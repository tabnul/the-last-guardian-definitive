// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: graphics view. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a view a shader writes to
struct GpuOutputView {
    u8 unused_000[0x54];
    u8 descriptor[0x20];
    u32 buffer_descriptor[4]; ///< the words the graphics card reads, for a buffer
    u32 counter_slot; ///< which of the context's eight counters it was bound with, all ones = none
    u32 count; ///< the count of appended entries it starts with
};
static_assert(offsetof(GpuOutputView, descriptor) == 0x54);
static_assert(offsetof(GpuOutputView, buffer_descriptor) == 0x74);
static_assert(offsetof(GpuOutputView, counter_slot) == 0x84);
static_assert(offsetof(GpuOutputView, count) == 0x88);

/// how a texture is looked at, by a shader or as a target
struct GraphicsView {
    u8 unused_000[0x8];
    u64 references;
    u64 id; ///< counts up with every view made
    u32 kind;
    u8 unused_01c[0x4];
    u64 owner_link;
    u32 unset_word; ///< a new view gets this and the next word in one write
    u32 frame_stamp; ///< the frame that used it last, all bits set = not used yet
    u64 texture;
    u8 unused_038[0x8];
    u32 format;
    u32 dimension;
    u32 first_layer;
    u8 more_format[8]; ///< filled from the description the view is made from
    u8 unused_054[0x44];
};
static_assert(offsetof(GraphicsView, references) == 0x8);
static_assert(offsetof(GraphicsView, id) == 0x10);
static_assert(offsetof(GraphicsView, kind) == 0x18);
static_assert(offsetof(GraphicsView, owner_link) == 0x20);
static_assert(offsetof(GraphicsView, unset_word) == 0x28);
static_assert(offsetof(GraphicsView, frame_stamp) == 0x2c);
static_assert(offsetof(GraphicsView, texture) == 0x30);
static_assert(offsetof(GraphicsView, format) == 0x40);
static_assert(offsetof(GraphicsView, dimension) == 0x44);
static_assert(offsetof(GraphicsView, first_layer) == 0x48);
static_assert(offsetof(GraphicsView, more_format) == 0x4c);
static_assert(sizeof(GraphicsView) == 0x98);

/// a GraphicsView used as a colour target: what follows its dimension
struct ColorTargetView {
    u8 unused_000[0x48];
    u32 range[3]; ///< which part of the texture
    u32 register_block[14]; ///< the target's register words as the game made them
};
static_assert(offsetof(ColorTargetView, range) == 0x48);
static_assert(offsetof(ColorTargetView, register_block) == 0x54);

/// a GraphicsView used as a depth target: what follows its dimension
struct DepthTargetView {
    u8 unused_000[0x48];
    u32 flags; ///< bit 0 = depth is only read, bit 1 = stencil is only read
    u32 range[3]; ///< as in ColorTargetView
    u32 register_block[13]; ///< the target's register words as the game made them
};
static_assert(offsetof(DepthTargetView, flags) == 0x48);
static_assert(offsetof(DepthTargetView, range) == 0x4c);
static_assert(offsetof(DepthTargetView, register_block) == 0x58);

/// what a view is made from
struct ViewDescription {
    u32 format;
    u32 dimension;
    u32 range[3];
};
static_assert(offsetof(ViewDescription, format) == 0x0);
static_assert(offsetof(ViewDescription, dimension) == 0x4);
static_assert(offsetof(ViewDescription, range) == 0x8);

/// a graphics API view a shader reads through
struct ShaderView {
    u8 unused_000[0x58];
    u8 descriptor[0x20];
    u32 buffer_descriptor[4]; ///< the words the graphics card reads, for a buffer
};
static_assert(offsetof(ShaderView, descriptor) == 0x58);
static_assert(offsetof(ShaderView, buffer_descriptor) == 0x78);

/// a buffer or a texture of the graphics library
struct GraphicsTexture {
    u8 unused_000[0x8];
    u64 references;
    u64 id;
    u64 tag; ///< only the lower half is shown in our log
    u8 unused_020[0x8];
    u32 delete_delay; ///< frames the game still waits before it frees the object
    u32 frame_stamp; ///< the frame it was last used in
    u64 memory;
    u64 memory_size;
    u64 stencil_memory;
    u64 depth_tile_memory; ///< the small extra surface of a depth target, 0 = none
    u8 unused_050[0x8];
    u64 clear_mask_memory; ///< the small extra surface of a colour target, 0 = none
    u32 buffer_descriptor[4]; ///< how a shader sees a buffer: address, stride, count
    u32 texture_descriptor[8]; ///< how a shader sees a texture; bits 13 to 26 of word 4: the pitch in pixels, minus 1
    u8 unused_090[0x20];
    u32 color_block[16]; ///< register words as a colour target, for the whole texture; 11 and 12 are the clear color
    u32 depth_block[12]; ///< register words as a depth target, for the whole texture
    u32 before_kind; ///< not known; read together with the kind
    u32 kind; ///< 1 = buffer, 2 = 1D texture, 3 = 2D texture, 4 = 3D texture
    u8 unused_128[0xc];
    u32 target_uses; ///< a bit per use as a target: from bit 6 the colour slots, bit 14 = depth
    u8 unused_138[0xc];
    u32 copied_word_a;
    u8 unused_148[0x4];
    u32 clear_state; ///< 0 = never cleared
    u32 clear_color[2]; ///< the packed color of the last clear
    u32 clear_depth;
    u8 clear_stencil;
    u8 unused_15d[0x3];
    u32 version;
    u8 unused_164[0x14];
    u32 copied_word_b;
    u32 copied_word_c;
    u32 width; ///< the description starts here; its layout depends on the kind
    u32 height;
    u32 more_description[8]; ///< the rest: format, usage and bind flags; for a 2D texture word 3 is the sample count
};
static_assert(offsetof(GraphicsTexture, references) == 0x8);
static_assert(offsetof(GraphicsTexture, id) == 0x10);
static_assert(offsetof(GraphicsTexture, tag) == 0x18);
static_assert(offsetof(GraphicsTexture, delete_delay) == 0x28);
static_assert(offsetof(GraphicsTexture, frame_stamp) == 0x2c);
static_assert(offsetof(GraphicsTexture, memory) == 0x30);
static_assert(offsetof(GraphicsTexture, memory_size) == 0x38);
static_assert(offsetof(GraphicsTexture, stencil_memory) == 0x40);
static_assert(offsetof(GraphicsTexture, depth_tile_memory) == 0x48);
static_assert(offsetof(GraphicsTexture, clear_mask_memory) == 0x58);
static_assert(offsetof(GraphicsTexture, buffer_descriptor) == 0x60);
static_assert(offsetof(GraphicsTexture, texture_descriptor) == 0x70);
static_assert(offsetof(GraphicsTexture, color_block) == 0xb0);
static_assert(offsetof(GraphicsTexture, depth_block) == 0xf0);
static_assert(offsetof(GraphicsTexture, before_kind) == 0x120);
static_assert(offsetof(GraphicsTexture, kind) == 0x124);
static_assert(offsetof(GraphicsTexture, target_uses) == 0x134);
static_assert(offsetof(GraphicsTexture, copied_word_a) == 0x144);
static_assert(offsetof(GraphicsTexture, clear_state) == 0x14c);
static_assert(offsetof(GraphicsTexture, clear_color) == 0x150);
static_assert(offsetof(GraphicsTexture, clear_depth) == 0x158);
static_assert(offsetof(GraphicsTexture, clear_stencil) == 0x15c);
static_assert(offsetof(GraphicsTexture, version) == 0x160);
static_assert(offsetof(GraphicsTexture, copied_word_b) == 0x178);
static_assert(offsetof(GraphicsTexture, copied_word_c) == 0x17c);
static_assert(offsetof(GraphicsTexture, width) == 0x180);
static_assert(offsetof(GraphicsTexture, height) == 0x184);
static_assert(offsetof(GraphicsTexture, more_description) == 0x188);

/// The part of a resource that an update or a copy covers: the first texel (or byte) and the one after the last
struct CopyBox {
    u32 left;
    u32 top;
    u32 front;
    u32 right;
    u32 bottom;
    u32 back;
};
static_assert(sizeof(CopyBox) == 24);

/// Where a buffer lies: the address in the first two words of its descriptor
[[nodiscard]] inline u64 BufferAddress(u32 first_word, u32 second_word) {
    return (static_cast<u64>(second_word) & 0xfff) << 32 | first_word;
}

/// What a Map hands out
struct MappedMemory {
    u64 pointer;
    u32 row_bytes; ///< of a buffer: its size
    u32 slice_bytes;
};
static_assert(sizeof(MappedMemory) == 16);

/// What a view is asked for of a resource whose kind and size the game has just filled in, or is about to
struct RenderDataSource {
    u8 unused_000[0x40];
    u32 kind; ///< 1 or 2: a buffer
    u32 element_size;
    u8 unused_048[0x10];
    u64 size_and_uses; ///< the size in the low word, bits for the uses in the high word
    u32 bind_flags;
    u8 unused_064[0x20];
    u32 view_format;
};
static_assert(offsetof(RenderDataSource, kind) == 0x40);
static_assert(offsetof(RenderDataSource, element_size) == 0x44);
static_assert(offsetof(RenderDataSource, size_and_uses) == 0x58);
static_assert(offsetof(RenderDataSource, bind_flags) == 0x60);
static_assert(offsetof(RenderDataSource, view_format) == 0x84);

/// What a buffer is made from
struct BufferDescription {
    u32 size;
    u32 usage; ///< 1 = its contents never change
    u32 bind_flags;
    u32 processor_access;
    u32 more_flags;
    u32 structure_size;
};
static_assert(offsetof(BufferDescription, usage) == 0x4);
static_assert(offsetof(BufferDescription, bind_flags) == 0x8);
static_assert(offsetof(BufferDescription, processor_access) == 0xc);
static_assert(offsetof(BufferDescription, more_flags) == 0x10);
static_assert(offsetof(BufferDescription, structure_size) == 0x14);

/// What a flat texture is made from; the texture keeps it from GraphicsTexture::width on.
struct TextureDescription {
    u32 width;
    u32 height;
    u32 mip_count;
    u32 layer_count;
    u32 format;
    u32 sample_count;
    u32 sample_quality;
    u32 usage;
    u32 bind_flags;
    u32 processor_access;
    u32 more_flags;
};
static_assert(offsetof(TextureDescription, layer_count) == 0xc);
static_assert(offsetof(TextureDescription, sample_count) == 0x14);
static_assert(offsetof(TextureDescription, usage) == 0x1c);
static_assert(offsetof(TextureDescription, bind_flags) == 0x20);
static_assert(offsetof(TextureDescription, processor_access) == 0x24);
static_assert(offsetof(TextureDescription, more_flags) == 0x28);

/// What a texture of one row (without height and depth) is made from
struct RowTextureDescription {
    u32 width;
    u32 mip_count;
    u32 layer_count;
    u32 format;
    u32 usage;
};
static_assert(offsetof(RowTextureDescription, usage) == 0x10);

/// What a volume texture is made from
struct VolumeTextureDescription {
    u32 width;
    u32 height;
    u32 depth;
    u32 mip_count;
    u32 format;
    u32 usage;
    u32 bind_flags;
    u32 processor_access;
    u32 more_flags;
};
static_assert(offsetof(VolumeTextureDescription, usage) == 0x14);
static_assert(offsetof(VolumeTextureDescription, bind_flags) == 0x18);
static_assert(offsetof(VolumeTextureDescription, more_flags) == 0x20);

} // namespace Core::Binding
