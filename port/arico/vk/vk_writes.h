// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <span>

#include "arico/device/device_interface.h"

/// New contents the processor gave the game's buffers and textures, on their way to the card: files read, maps, updates, and the writes the game makes into its memory without
/// telling its device. Everything goes as a copy in the order of the game's calls; a buffer the card reads in the game's memory needs none.
namespace Core::Device::Writes {

/// A range of buffer memory has new contents
void Buffer(const MemoryRange& range, Writer writer);
/// The game is done with a map of this range. A large buffer is compared with what it held before, and only what changed is copied.
void Unmapped(const MemoryRange& range);

/// The game's memory of a texture has new contents, or `file` holds them. `subresource`: AllSubresources, or one part. False: they could not be taken over (counted).
bool TextureChanged(TextureId id, u32 subresource, std::span<const u8> file);
/// The game wrote one part of a texture through a map
Result TextureRows(TextureId id, u32 subresource, const TextureData& data);
/// A file was read to `range`; `data`: where its bytes are when they are not there
void FileLoaded(const MemoryRange& range, bool texture_file, const u8* data);

/// The game moved a texture to other memory, as a new object: from mip `first_mip` of the old one on
Result TextureMoved(TextureId to, TextureId from, u32 first_mip);
/// The game moves a block of its memory now, on this thread. False: the card has the newer contents, so the move must be a copy in the order of the work.
bool MoveNow(u64 destination, u64 source, u64 bytes);

/// Gives all volume textures their contents again
u32 VolumesAgain();

/// Puts the counters into /stats
/// Rows and moves of a texture that were not made
[[nodiscard]] u64 RowsRefused() noexcept;
[[nodiscard]] u64 MovesRefused() noexcept;
void Publish();

} // namespace Core::Device::Writes
