// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: graphics context. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct ViewportRect {
    float x;
    float y;
    float width;
    float height;
    float min_depth;
    float max_depth;
};
static_assert(offsetof(ViewportRect, x) == 0x0);
static_assert(offsetof(ViewportRect, y) == 0x4);
static_assert(offsetof(ViewportRect, width) == 0x8);
static_assert(offsetof(ViewportRect, height) == 0xc);
static_assert(offsetof(ViewportRect, min_depth) == 0x10);
static_assert(offsetof(ViewportRect, max_depth) == 0x14);
static_assert(sizeof(ViewportRect) == 0x18);

/// constants a draw takes straight from memory
struct InlineConstants {
    u64 block; ///< address of the constants
    u8 unused_008[0x10];
    u32 count;
    u8 unused_01c[0xc];
};
static_assert(offsetof(InlineConstants, block) == 0x0);
static_assert(offsetof(InlineConstants, count) == 0x18);
static_assert(sizeof(InlineConstants) == 0x28);

/// the function table of the graphics context: the functions our own loops still call
struct ContextFunctions {
    u8 unused_00[0x28];
    u64 set_constant_buffers;
    u64 set_samplers;
    u64 set_compute_shader;
    u64 set_shader_views;
    u64 set_write_views;
    u64 dispatch_with_fence;
    u64 dispatch;
    u8 unused_60[0x18];
    u64 wait_for_dispatches; ///< called between dispatches when the next one reads what the last one wrote
    u8 unused_80[0x8];
    u64 copy_buffer; ///< destination first
    u64 map_for_reading; ///< a result below 0 = failed
    u64 map_for_writing; ///< a result below 0 = failed
    u64 after_last_dispatch; ///< called once behind the last dispatch of a pass; what it does is not known
    u64 signal_label; ///< returns the label another queue waits for
    u64 wait_for_label;
    u64 set_compute_limit; ///< 0 = no limit again
    u64 keeps_compute_limit; ///< not 0 = the limit may not be changed now
    u64 unmap;
    u64 update_buffer;
};
static_assert(offsetof(ContextFunctions, set_constant_buffers) == 0x28);
static_assert(offsetof(ContextFunctions, set_samplers) == 0x30);
static_assert(offsetof(ContextFunctions, set_compute_shader) == 0x38);
static_assert(offsetof(ContextFunctions, set_shader_views) == 0x40);
static_assert(offsetof(ContextFunctions, set_write_views) == 0x48);
static_assert(offsetof(ContextFunctions, dispatch_with_fence) == 0x50);
static_assert(offsetof(ContextFunctions, dispatch) == 0x58);
static_assert(offsetof(ContextFunctions, wait_for_dispatches) == 0x78);
static_assert(offsetof(ContextFunctions, copy_buffer) == 0x88);
static_assert(offsetof(ContextFunctions, map_for_reading) == 0x90);
static_assert(offsetof(ContextFunctions, map_for_writing) == 0x98);
static_assert(offsetof(ContextFunctions, after_last_dispatch) == 0xa0);
static_assert(offsetof(ContextFunctions, signal_label) == 0xa8);
static_assert(offsetof(ContextFunctions, wait_for_label) == 0xb0);
static_assert(offsetof(ContextFunctions, set_compute_limit) == 0xb8);
static_assert(offsetof(ContextFunctions, keeps_compute_limit) == 0xc0);
static_assert(offsetof(ContextFunctions, unmap) == 0xc8);
static_assert(offsetof(ContextFunctions, update_buffer) == 0xd0);

/// How far into a context a hook looks before it takes an address for one: all of it up to here must lie in the game's memory
inline constexpr u64 GraphicsContextReach = 0x4800;
inline constexpr u64 AsyncContextReach = 0x1ce8;
inline constexpr u64 AsyncContextHead = 0x88; ///< the part a fence needs

/// the graphics context: the state the next draw is made with
struct GraphicsContext {
    u8 unused_000[0x30];
    u32 draws; ///< since the frame began
    u32 dispatches;
    u32 drawn_vertices;
    u32 dispatched_groups;
    u8 unused_040[0x18];
    u64 index_buffer;
    u32 index_format; ///< 0x39 = one of the two index types
    u32 index_type; ///< 0 = 16 bit, 1 = 32 bit
    u64 vertex_layout;
    u64 vertex_buffers[0x20];
    u32 vertex_strides[0x20];
    u32 vertex_offsets[0x20];
    u8 unused_270[0x8];
    u32 mode_bits;
    u8 unused_27c[0x4];
    u64 vertex_constant_buffers[0x10];
    u64 pixel_constant_buffers[0x10];
    u8 unused_380[0x180];
    u64 compute_constant_buffers[0x10];
    u64 vertex_shader_views[0x80]; ///< what the vertex shader reads
    u64 pixel_shader_views[0x80]; ///< what the pixel shader reads
    u8 unused_d80[0xc00];
    u64 compute_shader_views[0x80]; ///< what the compute shader reads
    u64 vertex_samplers[0x10];
    u64 pixel_samplers[0x10];
    u8 unused_1e80[0x180];
    u64 compute_samplers[0x10];
    u8 used_samplers[5]; ///< the first bytes of a mask per stage
    u8 changed_samplers; ///< a bit per entry of the upper half of pixel_samplers (8 to 15)
    u8 unused_2086[0x12];
    u64 compute_write_views[8];
    u32 write_view_start_counts[8]; ///< the count each output view starts with, all bits set = keep
    u64 constant_buffer_versions[0x70]; ///< of the bound buffers, 16 per stage
    u64 shader_view_versions[0x380]; ///< 128 per stage
    u64 sampler_versions[0x70]; ///< 16 per stage
    u64 write_view_versions[8];
    u32 back_buffer_index; ///< the swap chain image the context draws into
    u8 unused_443c[0x34];
    u64 index_base; ///< address of the indices that were set
    s32 index_base_type;
    u8 changed_bits; ///< bit 0 = the topology changed
    u8 unused_447d[0x3];
    u32 topology; ///< 4 = triangle list
    u32 target_count;
    u64 target_views[8];
    u8 targets_changed;
    u8 unused_44c9[0x7];
    u64 depth_view;
    u8 depth_view_changed;
    u8 unused_44d9[0xf];
    u32 viewport_count;
    ViewportRect viewports[0x10];
    u8 viewports_changed;
    u8 unused_466d[0x3];
    u64 compute_shader;
    u64 domain_shader;
    u64 more_shaders[2]; ///< of the stages between the vertex and the pixel shader, 0 = none
    u64 pixel_shader;
    u64 vertex_shader;
    u8 changed_shaders; ///< bit 0 = vertex, bit 1 = pixel
    u8 unused_46a1[0x3];
    u8 depth_state_changed;
    u8 unused_46a5[0x3];
    u32 depth_state_bits;
    u8 unused_46ac[0x1c];
    u64 rasterizer_state;
    u8 unused_46d0[0x8];
    u8 rasterizer_changed;
    u8 unused_46d9[0x7];
    u64 depth_stencil_state;
    u32 stencil_reference;
    u8 depth_stencil_changed;
    u8 unused_46ed[0x3];
    u64 blend_state;
    float blend_factors[4];
    u32 sample_mask;
    u8 blend_changed;
    u8 unused_470d[0x13];
    u32 cleared_word;
    s32 instance_count; ///< of the next draw
    u8 unused_4728[0x4];
    u32 stage_first_vertex[7];
    u32 stage_first_instance[7];
    u32 stage_vertex_register[7];
    u32 stage_instance_register[7];
    u32 first_vertex; ///< of the next draw
    u32 first_instance;
    u8 cleared_byte;
    u8 unused_47a5[0x7];
    u32 frame_stamp; ///< a constant buffer takes it over when it gets new contents
    u8 unused_47b0[0x4];
    u8 set_byte;
    u8 unused_47b5[0x1b];
    u64 command_cursor; ///< address the next command is written to
    u8 unused_47d8[0x2f4];
    u32 mode_bits_again;
    u8 unused_4ad0[0x448];
    u32 counter_range; ///< the place of its counters in the high half, their size in bytes in the low half
    u8 unused_4f1c[0xe014];
    u64 global_table;
    u8 unused_12f38[0x110];
    InlineConstants inline_constants[2];
    u8 unused_13098[0x20];
    u32 counter_base; ///< byte offset of the context's counters in the counter memory
    u8 unused_130bc[0xc];
    u32 draw_mode;
    u8 unused_130cc[0xc];
    u32 frame_parity; ///< 0 and 1 in turn
    u32 mode_parity; ///< frame_parity at the last change of the mode
    u64 last_target_view; ///< the view of colour target 7
};
static_assert(offsetof(GraphicsContext, draws) == 0x30);
static_assert(offsetof(GraphicsContext, dispatches) == 0x34);
static_assert(offsetof(GraphicsContext, drawn_vertices) == 0x38);
static_assert(offsetof(GraphicsContext, dispatched_groups) == 0x3c);
static_assert(offsetof(GraphicsContext, index_buffer) == 0x58);
static_assert(offsetof(GraphicsContext, index_format) == 0x60);
static_assert(offsetof(GraphicsContext, index_type) == 0x64);
static_assert(offsetof(GraphicsContext, vertex_layout) == 0x68);
static_assert(offsetof(GraphicsContext, vertex_buffers) == 0x70);
static_assert(offsetof(GraphicsContext, vertex_strides) == 0x170);
static_assert(offsetof(GraphicsContext, vertex_offsets) == 0x1f0);
static_assert(offsetof(GraphicsContext, mode_bits) == 0x278);
static_assert(offsetof(GraphicsContext, vertex_constant_buffers) == 0x280);
static_assert(offsetof(GraphicsContext, pixel_constant_buffers) == 0x300);
static_assert(offsetof(GraphicsContext, compute_constant_buffers) == 0x500);
static_assert(offsetof(GraphicsContext, vertex_shader_views) == 0x580);
static_assert(offsetof(GraphicsContext, pixel_shader_views) == 0x980);
static_assert(offsetof(GraphicsContext, compute_shader_views) == 0x1980);
static_assert(offsetof(GraphicsContext, vertex_samplers) == 0x1d80);
static_assert(offsetof(GraphicsContext, pixel_samplers) == 0x1e00);
static_assert(offsetof(GraphicsContext, compute_samplers) == 0x2000);
static_assert(offsetof(GraphicsContext, used_samplers) == 0x2080);
static_assert(offsetof(GraphicsContext, changed_samplers) == 0x2085);
static_assert(offsetof(GraphicsContext, compute_write_views) == 0x2098);
static_assert(offsetof(GraphicsContext, write_view_start_counts) == 0x20d8);
static_assert(offsetof(GraphicsContext, constant_buffer_versions) == 0x20f8);
static_assert(offsetof(GraphicsContext, shader_view_versions) == 0x2478);
static_assert(offsetof(GraphicsContext, sampler_versions) == 0x4078);
static_assert(offsetof(GraphicsContext, write_view_versions) == 0x43f8);
static_assert(offsetof(GraphicsContext, back_buffer_index) == 0x4438);
static_assert(offsetof(GraphicsContext, index_base) == 0x4470);
static_assert(offsetof(GraphicsContext, index_base_type) == 0x4478);
static_assert(offsetof(GraphicsContext, changed_bits) == 0x447c);
static_assert(offsetof(GraphicsContext, topology) == 0x4480);
static_assert(offsetof(GraphicsContext, target_count) == 0x4484);
static_assert(offsetof(GraphicsContext, target_views) == 0x4488);
static_assert(offsetof(GraphicsContext, targets_changed) == 0x44c8);
static_assert(offsetof(GraphicsContext, depth_view) == 0x44d0);
static_assert(offsetof(GraphicsContext, depth_view_changed) == 0x44d8);
static_assert(offsetof(GraphicsContext, viewport_count) == 0x44e8);
static_assert(offsetof(GraphicsContext, viewports) == 0x44ec);
static_assert(offsetof(GraphicsContext, viewports_changed) == 0x466c);
static_assert(offsetof(GraphicsContext, compute_shader) == 0x4670);
static_assert(offsetof(GraphicsContext, pixel_shader) == 0x4690);
static_assert(offsetof(GraphicsContext, vertex_shader) == 0x4698);
static_assert(offsetof(GraphicsContext, changed_shaders) == 0x46a0);
static_assert(offsetof(GraphicsContext, depth_state_changed) == 0x46a4);
static_assert(offsetof(GraphicsContext, depth_state_bits) == 0x46a8);
static_assert(offsetof(GraphicsContext, rasterizer_state) == 0x46c8);
static_assert(offsetof(GraphicsContext, rasterizer_changed) == 0x46d8);
static_assert(offsetof(GraphicsContext, depth_stencil_state) == 0x46e0);
static_assert(offsetof(GraphicsContext, stencil_reference) == 0x46e8);
static_assert(offsetof(GraphicsContext, depth_stencil_changed) == 0x46ec);
static_assert(offsetof(GraphicsContext, blend_state) == 0x46f0);
static_assert(offsetof(GraphicsContext, blend_factors) == 0x46f8);
static_assert(offsetof(GraphicsContext, sample_mask) == 0x4708);
static_assert(offsetof(GraphicsContext, blend_changed) == 0x470c);
static_assert(offsetof(GraphicsContext, cleared_word) == 0x4720);
static_assert(offsetof(GraphicsContext, instance_count) == 0x4724);
static_assert(offsetof(GraphicsContext, stage_first_vertex) == 0x472c);
static_assert(offsetof(GraphicsContext, stage_first_instance) == 0x4748);
static_assert(offsetof(GraphicsContext, stage_vertex_register) == 0x4764);
static_assert(offsetof(GraphicsContext, stage_instance_register) == 0x4780);
static_assert(offsetof(GraphicsContext, first_vertex) == 0x479c);
static_assert(offsetof(GraphicsContext, first_instance) == 0x47a0);
static_assert(offsetof(GraphicsContext, cleared_byte) == 0x47a4);
static_assert(offsetof(GraphicsContext, frame_stamp) == 0x47ac);
static_assert(offsetof(GraphicsContext, set_byte) == 0x47b4);
static_assert(offsetof(GraphicsContext, command_cursor) == 0x47d0);
static_assert(offsetof(GraphicsContext, mode_bits_again) == 0x4acc);
static_assert(offsetof(GraphicsContext, counter_range) == 0x4f18);
static_assert(offsetof(GraphicsContext, global_table) == 0x12f30);
static_assert(offsetof(GraphicsContext, inline_constants) == 0x13048);
static_assert(offsetof(GraphicsContext, domain_shader) == 0x4678);
static_assert(offsetof(GraphicsContext, more_shaders) == 0x4680);
static_assert(offsetof(GraphicsContext, counter_base) == 0x130b8);
static_assert(offsetof(GraphicsContext, draw_mode) == 0x130c8);
static_assert(offsetof(GraphicsContext, frame_parity) == 0x130d8);
static_assert(offsetof(GraphicsContext, mode_parity) == 0x130dc);
static_assert(offsetof(GraphicsContext, last_target_view) == 0x130e0);
/// The bytes from target_count up to the last target view: cleared in one go when no color target is set
constexpr u64 TargetListSize = offsetof(GraphicsContext, targets_changed) - offsetof(GraphicsContext, target_count);
/// The context's tables of a shader stage (0 = vertex, 1 = pixel, 5 = compute): where they start in the record.
constexpr u64 ConstantBuffersOfStage(u32 stage) {
    return offsetof(GraphicsContext, vertex_constant_buffers) + stage * sizeof(GraphicsContext::vertex_constant_buffers);
}
constexpr u64 ShaderViewsOfStage(u32 stage) {
    return offsetof(GraphicsContext, vertex_shader_views) + stage * sizeof(GraphicsContext::vertex_shader_views);
}
constexpr u64 SamplersOfStage(u32 stage) {
    return offsetof(GraphicsContext, vertex_samplers) + stage * sizeof(GraphicsContext::vertex_samplers);
}
static_assert(ConstantBuffersOfStage(1) == offsetof(GraphicsContext, pixel_constant_buffers) && ConstantBuffersOfStage(5) == offsetof(GraphicsContext, compute_constant_buffers));
static_assert(ShaderViewsOfStage(1) == offsetof(GraphicsContext, pixel_shader_views) && ShaderViewsOfStage(5) == offsetof(GraphicsContext, compute_shader_views));
static_assert(SamplersOfStage(1) == offsetof(GraphicsContext, pixel_samplers) && SamplersOfStage(5) == offsetof(GraphicsContext, compute_samplers));

/// the context of the async compute queue
struct AsyncContext {
    u8 unused_000[0x34];
    u32 dispatches; ///< since the frame began
    u8 unused_038[0x4];
    u32 dispatched_groups;
    u8 unused_040[0xd8];
    u64 global_table;
    u8 unused_120[0x18];
    u32 table_words[0x600]; ///< what goes into the shader's resource table
    u8 unused_1938[0x8];
    u32 counter_range; ///< the place of its counters in the high half, their size in bytes in the low half
    u32 extra_word;
    u8 unused_1948[0x334];
    u8 active;
    u8 unused_1c7d[0xb];
    u32 queue;
    u8 unused_1c8c[0x84];
    u64 compute_shader;
    u64 compute_inputs[0x80];
    u64 compute_outputs[8];
    u32 output_start_counts[8]; ///< the count each output view starts with
    u64 samplers[0x10];
    u64 constant_buffers[0x10];
    u64 constant_buffer_versions[0x10];
    u32 counter_base; ///< as in GraphicsContext
    u32 frame_stamp; ///< a resource takes it over when it is used
    u8 unused_2300[0x10];
    u8 constants_in_frame_memory; ///< not 0: a constant buffer's new block comes from the FrameMemory
};
static_assert(offsetof(AsyncContext, constants_in_frame_memory) == 0x2310);
static_assert(offsetof(AsyncContext, dispatches) == 0x34);
static_assert(offsetof(AsyncContext, dispatched_groups) == 0x3c);
static_assert(offsetof(AsyncContext, global_table) == 0x118);
static_assert(offsetof(AsyncContext, table_words) == 0x138);
static_assert(offsetof(AsyncContext, counter_range) == 0x1940);
static_assert(offsetof(AsyncContext, extra_word) == 0x1944);
static_assert(offsetof(AsyncContext, active) == 0x1c7c);
static_assert(offsetof(AsyncContext, queue) == 0x1c88);
static_assert(offsetof(AsyncContext, compute_shader) == 0x1d10);
static_assert(offsetof(AsyncContext, compute_inputs) == 0x1d18);
static_assert(offsetof(AsyncContext, compute_outputs) == 0x2118);
static_assert(offsetof(AsyncContext, output_start_counts) == 0x2158);
static_assert(offsetof(AsyncContext, samplers) == 0x2178);
static_assert(offsetof(AsyncContext, constant_buffers) == 0x21f8);
static_assert(offsetof(AsyncContext, constant_buffer_versions) == 0x2278);
static_assert(offsetof(AsyncContext, counter_base) == 0x22f8);
static_assert(offsetof(AsyncContext, frame_stamp) == 0x22fc);

/// How much of a GraphicsContext our pass workers copy: everything our draw path reads or writes, rounded up.
inline constexpr size_t GraphicsContextCopyBytes = 0x13100;
static_assert(GraphicsContextCopyBytes >= sizeof(GraphicsContext));
/// Where the part of a GraphicsContext ends that the pass loops write their buffers and views to.
inline constexpr size_t GraphicsContextTablesEnd = offsetof(GraphicsContext, pixel_shader_views) + sizeof(GraphicsContext::pixel_shader_views);
static_assert(GraphicsContextTablesEnd == 0xd80);

} // namespace Core::Binding
