// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: shader binary. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// the start of a vertex shader as the game keeps it; its tables follow it
struct VertexShaderBinary {
    u8 unused_000[0x3];
    u8 input_usage_count; ///< entries of 4 bytes, the first of the tables
    u8 unused_004[0x4];
    u32 registers[7]; ///< the shader's register words
    u8 input_count; ///< entries of 4 bytes, the second table
    u8 output_count; ///< entries of 2 bytes, the third table: meaning, place
    u8 unused_026[0x1];
    u8 first_registers; ///< the registers for the first vertex (low half) and the first instance (high half), 0 = none
    u32 tables[1];
};
static_assert(offsetof(VertexShaderBinary, input_usage_count) == 0x3);
static_assert(offsetof(VertexShaderBinary, registers) == 0x8);
static_assert(offsetof(VertexShaderBinary, input_count) == 0x24);
static_assert(offsetof(VertexShaderBinary, output_count) == 0x25);
static_assert(offsetof(VertexShaderBinary, first_registers) == 0x27);
static_assert(offsetof(VertexShaderBinary, tables) == 0x28);

/// the start of a pixel shader as the game keeps it; its tables follow it
struct PixelShaderBinary {
    u8 unused_000[0x3];
    u8 input_usage_count; ///< entries of 4 bytes, the first of the tables
    u8 unused_004[0x4];
    u32 registers[12]; ///< the shader's register words
    u8 input_count; ///< entries of 2 bytes, the second table
    u8 unused_039[0x3];
    u32 tables[1];
};
static_assert(offsetof(PixelShaderBinary, input_usage_count) == 0x3);
static_assert(offsetof(PixelShaderBinary, registers) == 0x8);
static_assert(offsetof(PixelShaderBinary, input_count) == 0x38);
static_assert(offsetof(PixelShaderBinary, tables) == 0x3c);

/// a shader object of the graphics library
struct GraphicsShader {
    u8 unused_000[0x10];
    u64 id; ///< never used again, also after the shader is gone
    u8 unused_018[0x14];
    u32 frame_stamp; ///< the frame that used it last
    u8 inputs[0xb0];  ///< what the shader reads, by name and place
    u32 constant_buffers_used; ///< a bit per slot
    u32 samplers_used; ///< a bit per slot
    u8 unused_0e8[0x8];
    u64 views_used[2]; ///< a bit per slot
    u32 write_views_used; ///< a bit per slot
    u8 unused_104[0x2];
    u8 has_resource_table; ///< the shader reads its resources through one table in memory
    u8 unused_107[0x1];
    u32 resource_table_words; ///< the size of that table
    u8 unused_10c[0x4];
    u64 fetch_object; ///< the FetchObject of a vertex shader, 0 = not made yet
    u8 vertex_offset_register; ///< where the shader finds the first vertex, 0 = nowhere
    u8 instance_offset_register; ///< where it finds the first instance, 0 = nowhere
    u8 unused_11a[0x6];
    u64 binary; ///< VertexShaderBinary or PixelShaderBinary, 0 = never loaded
    u8 unused_128[0x2f8]; ///< (a compute shader: AsyncShaderPlaces)
    u64 second_form; ///< a vertex shader: another form of it, 0 = none
};
static_assert(offsetof(GraphicsShader, id) == 0x10);
static_assert(offsetof(GraphicsShader, frame_stamp) == 0x2c);
static_assert(offsetof(GraphicsShader, inputs) == 0x30);
static_assert(offsetof(GraphicsShader, constant_buffers_used) == 0xe0);
static_assert(offsetof(GraphicsShader, samplers_used) == 0xe4);
static_assert(offsetof(GraphicsShader, views_used) == 0xf0);
static_assert(offsetof(GraphicsShader, write_views_used) == 0x100);
static_assert(offsetof(GraphicsShader, has_resource_table) == 0x106);
static_assert(offsetof(GraphicsShader, resource_table_words) == 0x108);
static_assert(offsetof(GraphicsShader, fetch_object) == 0x110);
static_assert(offsetof(GraphicsShader, vertex_offset_register) == 0x118);
static_assert(offsetof(GraphicsShader, instance_offset_register) == 0x119);
static_assert(offsetof(GraphicsShader, binary) == 0x120);
static_assert(offsetof(GraphicsShader, second_form) == 0x420);

/// the small shader part that fetches the vertices
struct FetchObject {
    u64 function_table;
    u64 references;
    u64 id;
    u32 kind;
    u8 unused_01c[0x4];
    u64 owner;
    u64 place;
    u64 program; ///< the address of its code
    u8 unused_038[0x8];
    u32 program_word; ///< merged into the vertex shader's first resource word when it is not 0
    u8 unused_044[0x4];
    u32 step_rates[2]; ///< how many instances share one value, 0 = not set
};
static_assert(sizeof(FetchObject) == 0x50);
static_assert(offsetof(FetchObject, id) == 0x10);
static_assert(offsetof(FetchObject, kind) == 0x18);
static_assert(offsetof(FetchObject, place) == 0x28);
static_assert(offsetof(FetchObject, program) == 0x30);
static_assert(offsetof(FetchObject, program_word) == 0x40);
static_assert(offsetof(FetchObject, step_rates) == 0x48);
inline constexpr u32 kFetchObjectKind = 0x1b;
inline constexpr u64 kFetchProgramMemory = 6; ///< the kind of memory the game asks for when it makes the program of a fetch object

/// what the game's writer of a fetch object's program is told
struct FetchProgramRequest {
    u16 bytes; ///< room for the program
    u16 unused_002;
    u8 first_register;       ///< the first scalar register it may use
    u8 descriptors_per_load; ///< how many buffer descriptors it holds at once
    u16 input_total;
    u32 program_word; ///< see FetchObject
    u32 unused_00c;
    u64 step_modes; ///< per input: 0 per vertex, 1 per instance, 2 and 3 per step_rates of the FetchObject
    u8 input_count;
    u8 vertex_offset_register;   ///< 0 = none
    u8 instance_offset_register; ///< 0 = none
    u8 unused_01b;
    u32 input_usage_count;
    u64 inputs;      ///< the second table of the VertexShaderBinary
    u64 input_usage; ///< its first table
    u64 element_count;
    u64 places; ///< per input: the element of the input layout it reads
};
static_assert(offsetof(FetchProgramRequest, first_register) == 0x4);
static_assert(offsetof(FetchProgramRequest, program_word) == 0x8);
static_assert(offsetof(FetchProgramRequest, step_modes) == 0x10);
static_assert(offsetof(FetchProgramRequest, input_count) == 0x18);
static_assert(offsetof(FetchProgramRequest, input_usage_count) == 0x1c);
static_assert(offsetof(FetchProgramRequest, inputs) == 0x20);
static_assert(offsetof(FetchProgramRequest, element_count) == 0x30);
static_assert(sizeof(FetchProgramRequest) == 0x40);

/// where a compute shader of the async context finds its inputs; it stands behind the GraphicsShader at 0x130. A place is an index of the table, with bit 15 a register, all bits set = nowhere. A register of 0xff = nowhere
struct AsyncShaderPlaces {
    u16 table_words;
    u8 unused_002[0x5];
    u8 table_register;
    u8 part_registers[4];
    u8 global_table_register;
    u8 counter_range_register;
    u8 extra_word_register;
    u8 unused_00f[0x7];
    u16 first_part; ///< where part_registers[0] points to, in words of the table
    u8 unused_018[0x2];
    u16 other_parts[3];
    u8 unused_020[0x2];
    u16 views[0x80];
    u16 write_views[0x10];
    u16 samplers[0x10];
    u16 constant_buffers[0x10];
};
static_assert(offsetof(AsyncShaderPlaces, table_words) == 0x0);
static_assert(offsetof(AsyncShaderPlaces, table_register) == 0x7);
static_assert(offsetof(AsyncShaderPlaces, part_registers) == 0x8);
static_assert(offsetof(AsyncShaderPlaces, global_table_register) == 0xc);
static_assert(offsetof(AsyncShaderPlaces, counter_range_register) == 0xd);
static_assert(offsetof(AsyncShaderPlaces, extra_word_register) == 0xe);
static_assert(offsetof(AsyncShaderPlaces, first_part) == 0x16);
static_assert(offsetof(AsyncShaderPlaces, other_parts) == 0x1a);
static_assert(offsetof(AsyncShaderPlaces, views) == 0x22);
static_assert(offsetof(AsyncShaderPlaces, write_views) == 0x122);
static_assert(offsetof(AsyncShaderPlaces, samplers) == 0x142);
static_assert(offsetof(AsyncShaderPlaces, constant_buffers) == 0x162);
static_assert(sizeof(AsyncShaderPlaces) == 0x182);
/// Where they stand in a compute shader (counted from the start of the GraphicsShader).
inline constexpr u64 AsyncShaderPlacesStart = 0x130;

/// One entry of the table in a shader's binary that says which registers its inputs arrive in.
struct ShaderInputUse {
    u8 type; ///< what arrives: a descriptor, a table of them, the vertex fetch code
    u8 slot;
    u8 start_register;
    u8 flags; ///< bit 0: a texture's descriptor (8 words) instead of a buffer's (4)
};
static_assert(sizeof(ShaderInputUse) == 4);

} // namespace Core::Binding
