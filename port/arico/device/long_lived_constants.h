// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "base/types.h"

/// Constant buffers that live longer than the frame memory their values are in.
///
/// The game gives a constant buffer a block of the frame ring at every update and never looks at the block again. The ring starts over when it is full and overwrites what is there.
/// At the game's own 30 pictures a second everything that is still in use has been updated again by then. Values the game only updates at its fixed step are not when many more
/// pictures are drawn: the card then reads another buffer's bytes. So every block is noted here, and one that is still in use when the ring has come part of the way round moves to
/// memory the ring never reaches.
namespace Core::NativeDraw {

/// The frame memory gave out `address`. Called under the allocator's lock.
void NoteFrameBlock(u64 allocator, u64 address);
/// The constant buffer `buffer` reads its `size` bytes from `block` of the frame memory from now on. Best called before the bytes are written: it takes a lock, and a lock waits
/// for all earlier stores to card memory.
void NoteLongLived(u64 buffer, u64 block, u32 size);
/// The same for a buffer the game's own code has just updated: the block is the one its descriptor names.
void NoteUpdatedConstants(u64 buffer);
/// Once per picture, before its recording: the blocks the ring would reach soon move.
void RenewLongLived();
/// The game deletes `object`.
void ForgetLongLived(u64 object);
/// The frame memory has moved to ours (vk/vk_card_memory.cpp), with `bytes` at `base` behind it for the blocks that move.
void KeepLongLivedConstants(u64 base, u64 bytes);

} // namespace Core::NativeDraw
