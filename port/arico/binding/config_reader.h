// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: config reader. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct ConfigReader {
    u64 file_text;
    u32 file_size;
    u32 place; ///< 0 at the start
    u32 second_place; ///< 0 at the start
    u32 line; ///< 1 at the start
    u8 cleared_byte;
    u8 word[0x400]; ///< the word read last
    u8 separators[2]; ///< characters between words: a space and a tab
    u8 unused_41b[0x21];
    u32 separator_count;
    u8 state_bits; ///< bit 2 = give the same word again
};
static_assert(offsetof(ConfigReader, file_text) == 0x0);
static_assert(offsetof(ConfigReader, file_size) == 0x8);
static_assert(offsetof(ConfigReader, place) == 0xc);
static_assert(offsetof(ConfigReader, second_place) == 0x10);
static_assert(offsetof(ConfigReader, line) == 0x14);
static_assert(offsetof(ConfigReader, cleared_byte) == 0x18);
static_assert(offsetof(ConfigReader, word) == 0x19);
static_assert(offsetof(ConfigReader, separators) == 0x419);
static_assert(offsetof(ConfigReader, separator_count) == 0x43c);
static_assert(offsetof(ConfigReader, state_bits) == 0x440);

} // namespace Core::Binding
