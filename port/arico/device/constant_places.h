// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "base/types.h"

/// Constant buffers keep what was written into them for as long as it counts. TLG_CONSTANT_PLACES=0: the game's way, as described here.
///
/// The game writes the new contents of a constant buffer into the next block of its frame ring and never looks back: the ring starts over when it is full, whether a buffer still
/// points to the block or not. At 30 pictures a second everything in use has been written again by then. With more pictures, in slow motion or while the game's step stands still it
/// has not, and the card reads another buffer's bytes. Here each new contents gets a place of its own in memory behind the ring (place_pool.h). It stays the buffer's until the next
/// contents replace it, and is used again when the card is done with the pictures that read it: what a graphics driver of a PC does for such a buffer.
///
/// Any thread takes and gives places without a lock. An update without room and any other kind of buffer go the game's way.
namespace Core::NativeDraw {

/// How much memory behind the ring the places need; 0: switched off.
u64 ConstantPlacesBytes();
/// The frame memory has moved to ours (vk/vk_card_memory.cpp), with the places' memory at `base`.
void KeepConstantPlaces(u64 base);
/// The recording of a picture starts (more than once in a picture is fine).
void NextPictureOfPlaces();
/// A new place for `size` bytes of the constant buffer `buffer`, whose present one is given back. 0: none, take a block of the ring. The caller points the buffer at it.
u64 NewConstantPlace(u64 buffer, u32 size);
/// The whole update of a constant buffer, as the contexts' UpdateSubresource does it: `data` in a new place, the buffer points there, as a new version, used in frame `stamp`. False: nothing was done.
bool UpdateInPlace(u64 buffer, u64 data, u32 stamp);
/// The game deletes `object` (any thread).
void ForgetConstantPlace(u64 object);

} // namespace Core::NativeDraw
