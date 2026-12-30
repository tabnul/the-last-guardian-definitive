// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: instancing. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// an object drawn many times
struct InstanceSystem {
    u8 unused_000[0x38];
    u64 group;
    u8 system_flags[4];
    u8 unused_044[0x5c];
    u32 cull_shader; ///< index in the device's compute_shaders
    u32 second_cull_shader;
    u8 unused_0a8[0x4];
    u32 update_shader;
};
static_assert(offsetof(InstanceSystem, group) == 0x38);
static_assert(offsetof(InstanceSystem, system_flags) == 0x40);
static_assert(offsetof(InstanceSystem, cull_shader) == 0xa0);
static_assert(offsetof(InstanceSystem, second_cull_shader) == 0xa4);
static_assert(offsetof(InstanceSystem, update_shader) == 0xac);

/// a drawn table of GPU views
struct InstanceGroup {
    u8 unused_000[0x20];
    s32 ring_index; ///< the buffer in use
    u8 unused_024[0x4];
    u64 instances; ///< a GpuBufferObject
    u64 update_inputs; ///< array of GpuBufferObject addresses
    u32 update_input_count;
    u8 unused_03c[0xc];
    u64 update_outputs; ///< array of GpuBuffer addresses
    u32 update_output_count;
    u8 unused_054[0xc];
    u64 update_uploader;
    u64 other_inputs;
    u8 unused_070[0x28];
    u64 second_cull_uploader;
    u64 cull_inputs; ///< array of GpuBufferObject addresses
    u32 cull_input_count;
    u8 unused_0ac[0xc];
    u64 ring_buffers; ///< array of GpuBuffer addresses
    u32 ring_buffer_count;
    u8 unused_0c4[0xc];
    u64 cull_uploader;
    u64 draw_views; ///< array of buffers the vertex shader reads
    u32 draw_view_count;
    u8 unused_0e4[0xc];
    u64 draw_uploader;
    u8 unused_0f8[0x18];
    u64 indirect_buffer; ///< the arguments of the draws
    u64 indirect_write_view;
    u8 unused_120[0x48];
    u64 pass_write_views[9];
    u64 view_tables[9];
    u64 ring_tables[2];
    u8 unused_208[0x90];
    u32 indirect_count;
    u8 unused_29c[0x4];
    u64 copy_destination;
    u64 second_copy_destination;
    u64 copy_source;
    u64 second_copy_source;
    u8 unused_2c0[0x10];
    u32 copied;
};
static_assert(offsetof(InstanceGroup, ring_index) == 0x20);
static_assert(offsetof(InstanceGroup, instances) == 0x28);
static_assert(offsetof(InstanceGroup, update_inputs) == 0x30);
static_assert(offsetof(InstanceGroup, update_input_count) == 0x38);
static_assert(offsetof(InstanceGroup, update_outputs) == 0x48);
static_assert(offsetof(InstanceGroup, update_output_count) == 0x50);
static_assert(offsetof(InstanceGroup, update_uploader) == 0x60);
static_assert(offsetof(InstanceGroup, other_inputs) == 0x68);
static_assert(offsetof(InstanceGroup, second_cull_uploader) == 0x98);
static_assert(offsetof(InstanceGroup, cull_inputs) == 0xa0);
static_assert(offsetof(InstanceGroup, cull_input_count) == 0xa8);
static_assert(offsetof(InstanceGroup, ring_buffers) == 0xb8);
static_assert(offsetof(InstanceGroup, ring_buffer_count) == 0xc0);
static_assert(offsetof(InstanceGroup, cull_uploader) == 0xd0);
static_assert(offsetof(InstanceGroup, draw_views) == 0xd8);
static_assert(offsetof(InstanceGroup, draw_view_count) == 0xe0);
static_assert(offsetof(InstanceGroup, draw_uploader) == 0xf0);
static_assert(offsetof(InstanceGroup, indirect_buffer) == 0x110);
static_assert(offsetof(InstanceGroup, indirect_write_view) == 0x118);
static_assert(offsetof(InstanceGroup, pass_write_views) == 0x168);
static_assert(offsetof(InstanceGroup, view_tables) == 0x1b0);
static_assert(offsetof(InstanceGroup, ring_tables) == 0x1f8);
static_assert(offsetof(InstanceGroup, indirect_count) == 0x298);
static_assert(offsetof(InstanceGroup, copy_destination) == 0x2a0);
static_assert(offsetof(InstanceGroup, second_copy_destination) == 0x2a8);
static_assert(offsetof(InstanceGroup, copy_source) == 0x2b0);
static_assert(offsetof(InstanceGroup, second_copy_source) == 0x2b8);
static_assert(offsetof(InstanceGroup, copied) == 0x2d0);

/// brings the constants of an InstanceGroup to the graphics card
struct InstanceUploader {
    u8 unused_000[0x8];
    u64 staged_source;
    s32 staged_byte_count;
    u8 unused_014[0x4];
    u64 staged_destinations[2];
    s32 staged_index;
};
static_assert(offsetof(InstanceUploader, staged_source) == 0x8);
static_assert(offsetof(InstanceUploader, staged_byte_count) == 0x10);
static_assert(offsetof(InstanceUploader, staged_destinations) == 0x18);
static_assert(offsetof(InstanceUploader, staged_index) == 0x28);

struct InstanceBlock {
    u8 unused_000[0x8];
    u32 byte_count;
    u8 unused_00c[0x4];
    u64 constant_buffer;
};
static_assert(offsetof(InstanceBlock, byte_count) == 0x8);
static_assert(offsetof(InstanceBlock, constant_buffer) == 0x10);

struct InstancePassConstants {
    u8 unused_000[0x4];
    u32 last_instance; ///< the number of instances - 1
    u32 pass_index;
    u8 unused_00c[0x14];
};
static_assert(offsetof(InstancePassConstants, last_instance) == 0x4);
static_assert(offsetof(InstancePassConstants, pass_index) == 0x8);
static_assert(sizeof(InstancePassConstants) == 0x20);

/// the constants all instanced objects share
struct InstanceConstants {
    u8 unused_000[0x8];
    u64 holder_block;
    u8 scene_constants[0x5b0];
    u64 scene_constant_buffer;
    u8 unused_5c8[0x8];
    InstancePassConstants pass_constants;
    u64 pass_constant_buffer;
};
static_assert(offsetof(InstanceConstants, holder_block) == 0x8);
static_assert(offsetof(InstanceConstants, scene_constants) == 0x10);
static_assert(offsetof(InstanceConstants, scene_constant_buffer) == 0x5c0);
static_assert(offsetof(InstanceConstants, pass_constants) == 0x5d0);
static_assert(offsetof(InstanceConstants, pass_constant_buffer) == 0x5f0);

/// One indirect draw in the buffer an instanced level is drawn from: InstanceViewCount of them follow each other for every level, one per view.
struct IndirectDrawRecord {
    u32 words[6];
};
static_assert(sizeof(IndirectDrawRecord) == 0x18);
inline constexpr u32 InstanceViewCount = 9;

} // namespace Core::Binding
