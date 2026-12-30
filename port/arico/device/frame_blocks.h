// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/device_interface.h"
#include "base/types.h"

/// Blocks of the game's own frame memory for new contents of a buffer the card may still read, and pointing the game's buffer at them.
namespace Core::NativeDraw {

/// `original`: the game's own per-frame allocator, called under a lock because our threads use it too. `host_memory`: the block has to be in the computer's own memory
/// (the game reads its copies of the scene constants back).
u64 LockedFrameAlloc(u64 original, u64 allocator, u64 size, u64 alignment, bool host_memory = false);
/// Where a block of the game's own frame memory comes from. `memory` 0: not there yet.
struct FrameBlocks {
    u64 device{};
    u64 memory{};
    u64 allocate{}; ///< the game's own allocator, for LockedFrameAlloc
};
FrameBlocks OpenFrameBlocks();
/// The address in the two descriptor words at `object + first_word` becomes `address`; the other bits of the second word stay.
void PointDescriptor(u64 object, u64 first_word, u64 address);
/// The constant buffer `buffer` of `size` bytes reads its values from `block` from now on, as a new version.
void PointConstantBuffer(const FrameBlocks& blocks, u64 buffer, u64 block, u32 size);
/// The buffer counts as a new one for everything that remembers versions.
void NewBufferVersion(const FrameBlocks& blocks, u64 buffer);
/// A write into a buffer's memory that no map announces.
void DirectWrite(u64 buffer, u64 memory, u64 bytes, Core::Device::Writer writer);

/// The frame ring has moved to our own memory (vk/vk_card_memory.cpp): its old place, `bytes` at `address`, serves the blocks that must be in the computer's memory.
void KeepOldRing(u64 address, u64 bytes);

} // namespace Core::NativeDraw
