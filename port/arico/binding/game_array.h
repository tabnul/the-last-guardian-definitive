// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the list type most other records use. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a list of the game: one block of memory and how much of it is used
struct GameArray {
    u64 data; ///< address of the first entry
    u32 count; ///< entries in use
    u32 capacity; ///< entries the block has room for
    u32 allocator; ///< index of the allocator the block comes from
    u32 lock; ///< spin lock, 0 = free, 1 = held (not every array uses it)
};
static_assert(offsetof(GameArray, data) == 0x0);
static_assert(offsetof(GameArray, count) == 0x8);
static_assert(offsetof(GameArray, capacity) == 0xc);
static_assert(offsetof(GameArray, allocator) == 0x10);
static_assert(offsetof(GameArray, lock) == 0x14);
static_assert(sizeof(GameArray) == 0x18);

/// The address of entry `index` in a plain row of `T` that starts at `first` (the numbers of a vector, the rows of a matrix)
template <typename T>
constexpr u64 ItemAt(u64 first, u64 index) {
    return first + index * sizeof(T);
}

} // namespace Core::Binding
