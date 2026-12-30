// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: constant buffer. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// bytes copied when a buffer object is kept for later: the whole object and what stands behind it, up to the next round size
/// (the game itself hands these objects over as plain memory)
constexpr u64 ConstantBufferCopyBytes = 0x200;

/// a buffer with shader constants
struct ConstantBuffer {
    u8 unused_000[0x2c];
    u32 updated_frame; ///< the context's frame_stamp at the last update
    u8 unused_030[0x30];
    u32 address_low; ///< the four descriptor words shaders read it through
    u32 address_high;
    u32 entry_count; ///< of 16 bytes
    u32 format_word;
    u8 unused_070[0xb4];
    s32 usage; ///< 1 = written by the processor
    u8 unused_128[0x38];
    s64 version;
    u8 unused_168[0x18];
    u32 byte_count;
    u8 unused_184[0x4];
    u8 access_flags;
};
static_assert(offsetof(ConstantBuffer, updated_frame) == 0x2c);
static_assert(offsetof(ConstantBuffer, address_low) == 0x60);
static_assert(offsetof(ConstantBuffer, address_high) == 0x64);
static_assert(offsetof(ConstantBuffer, entry_count) == 0x68);
static_assert(offsetof(ConstantBuffer, format_word) == 0x6c);
static_assert(offsetof(ConstantBuffer, usage) == 0x124);
static_assert(offsetof(ConstantBuffer, version) == 0x160);
static_assert(offsetof(ConstantBuffer, byte_count) == 0x180);
static_assert(offsetof(ConstantBuffer, access_flags) == 0x188);

struct ConstantHolder {
    u8 unused_000[0x38];
    u64 block; ///< the ConstantBlock
};
static_assert(offsetof(ConstantHolder, block) == 0x38);

struct ConstantBlock {
    u64 data;
    u8 unused_008[0x8];
    u64 buffer;
};
static_assert(offsetof(ConstantBlock, data) == 0x0);
static_assert(offsetof(ConstantBlock, buffer) == 0x10);

} // namespace Core::Binding
