// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"

/// Hook side: what the game does to the contents of its buffers and textures, one function per device call, each handed to the device layer (device/device.h).
///
/// Plain numbers only: the hook files include Windows headers, whose macros break the interface's own header.
namespace Core::Device::Hook {

/// The game mapped a buffer: `type` and `usage` are Direct3D 11's numbers, `memory` is what it was handed, `own_memory` says that this is the buffer's own
void MapBuffer(u64 buffer, u32 type, u32 usage, u64 memory, u64 bytes, bool own_memory);
/// The writes into a mapped range are finished: at its Unmap, or at the thread's next GPU work when the game never calls it
void UnmapBuffer(u64 memory, u64 bytes);
/// The game's UpdateSubresource wrote [memory, memory + bytes) of a buffer; the new contents are there
void WriteBuffer(u64 buffer, u64 memory, u64 bytes);
/// The game wrote one subresource in the texture's own memory
void UpdateTexture(u64 texture, u32 subresource);
/// The game filled the block a texture Map gave it; `width` and `height` are the texture's (mip 0)
/// (false: it was refused, the texture keeps its old contents)
bool WriteTexture(u64 texture, u32 subresource, const u8* data, u32 row_bytes, u32 slice_bytes, u32 width, u32 height);
/// The game mapped a staging texture to read it: the newest finished copy goes to `out`
void ReadTexture(u64 texture, u32 subresource, u8* out, u32 row_bytes, u32 slice_bytes);
/// A copy into a staging texture was made
void PrepareReadback(u64 texture, u32 subresource);
/// The game keeps a pointer to this buffer's memory
void ShareBuffer(u64 buffer);
/// A file was read into [address, address + bytes); `data`: its bytes when they are not there
void LoadMemory(u64 address, u64 bytes, bool texture_file, const u8* data = nullptr);
/// The game moved texture `from` to new memory as texture `to`, from mip `first_mip` on
void MoveTexture(u32 queue, u64 to, u64 from, u32 first_mip);
/// The game's memory manager moves a block. False: the contents are not in the memory but on the card, so the move has to be a copy in the order of the work
[[nodiscard]] bool MoveRange(u64 destination, u64 source, u64 bytes);

} // namespace Core::Device::Hook
