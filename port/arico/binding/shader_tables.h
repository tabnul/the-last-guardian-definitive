// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: shader tables. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// one entry of the render device's shader tables
struct ShaderSlot {
    u64 shader; ///< the shader object
    u8 unused_008[0x8];
};
static_assert(offsetof(ShaderSlot, shader) == 0x0);
static_assert(sizeof(ShaderSlot) == 0x10);

/// one built shader of the render device's lists
struct ShaderEntry {
    u8 unused_000[0x8];
    u64 owned_object; ///< released with the entry; our code does not show what it is
    u8 unused_010[0x8];
    u64 second_owned_object;
    u8 unused_020[0x8];
    u64 shader;
    u32 use_default; ///< not 0: draw with the default shader instead
    u8 unused_034[0x4];
    u64 ready_function; ///< the game calls it when the shader is built
    u32 key; ///< the flags the shader was built for
    u8 unused_044[0x4];
};
static_assert(offsetof(ShaderEntry, owned_object) == 0x8);
static_assert(offsetof(ShaderEntry, second_owned_object) == 0x18);
static_assert(offsetof(ShaderEntry, shader) == 0x28);
static_assert(offsetof(ShaderEntry, use_default) == 0x30);
static_assert(offsetof(ShaderEntry, ready_function) == 0x38);
static_assert(offsetof(ShaderEntry, key) == 0x40);
static_assert(sizeof(ShaderEntry) == 0x48);

/// the built variants of one post-processing mode
struct ShaderVariantList {
    GameArray entries; ///< pointers to ShaderEntry
    u8 unused_018[0x8];
    u32 default_shader; ///< index in compute_shaders
    u8 unused_024[0x4];
    u64 builder; ///< the two objects the game's "build this shader" function takes
    u64 source;
};
static_assert(offsetof(ShaderVariantList, entries) == 0x0);
static_assert(offsetof(ShaderVariantList, default_shader) == 0x20);
static_assert(offsetof(ShaderVariantList, builder) == 0x28);
static_assert(offsetof(ShaderVariantList, source) == 0x30);
static_assert(sizeof(ShaderVariantList) == 0x38);

/// a vertex and a pixel shader made for a kind of material
struct ShaderVariant {
    u8 unused_000[0x8];
    u64 vertex_shader;
    u8 unused_010[0x8];
    u64 pixel_shader;
};
static_assert(offsetof(ShaderVariant, vertex_shader) == 0x8);
static_assert(offsetof(ShaderVariant, pixel_shader) == 0x18);

/// "what the game compiles a shader of one class from"
struct ShaderDescription {
    u8 unused_000[0x8];
    u32 class_index;
    u8 unused_00c[0x4];
    u64 file_name; ///< text
    u64 entry_point; ///< text
    u64 defines; ///< ShaderDefines, up to the first without a name; 0 = none
};
static_assert(offsetof(ShaderDescription, class_index) == 0x8);
static_assert(offsetof(ShaderDescription, file_name) == 0x10);
static_assert(offsetof(ShaderDescription, entry_point) == 0x18);
static_assert(offsetof(ShaderDescription, defines) == 0x20);

struct ShaderDefine {
    u64 name; ///< text
    u64 value; ///< text
};
static_assert(sizeof(ShaderDefine) == 0x10);

/// Any shader object, as far as the reports read its name from it.
struct NamedShader {
    u8 unused_000[0x10];
    u32 id;
    u8 unused_014[0x4];
    u32 tag; ///< low byte: 0xb vertex, 0xc pixel, 0xd compute
    u8 unused_01c[0x8c];
    u64 first_resource_name; ///< text
    u8 unused_0b0[0x8];
    u64 code; ///< where the program starts
};
static_assert(offsetof(NamedShader, id) == 0x10);
static_assert(offsetof(NamedShader, tag) == 0x18);
static_assert(offsetof(NamedShader, first_resource_name) == 0xa8);
static_assert(offsetof(NamedShader, code) == 0xb8);

/// "a request for a shader kept on disk, as far as the reports read it"
struct StoredShaderRequest {
    u8 unused_000[0x8];
    u32 key;
};
static_assert(offsetof(StoredShaderRequest, key) == 0x8);

} // namespace Core::Binding
