// SPDX-License-Identifier: GPL-2.0-or-later
// The short number names, sizes in bytes and the calling convention of the game's own code.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s8 = std::int8_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;
using f32 = float;
using f64 = double;

/// Four 32 bit words that travel as one value (a 128 bit register).
using u128 = std::array<u64, 2>;

/// An address in the game's memory, which is an address of this process too.
using VAddr = std::uintptr_t;

/// The calling convention of the game's code, on Windows and Linux alike.
#define PS4_SYSV_ABI __attribute__((sysv_abi))

namespace Base {
/// `value` rounded up to a multiple of `step`.
template <typename T>
[[nodiscard]] constexpr T RoundedUp(T value, std::size_t step) {
    return static_cast<T>((value + (step - 1)) / step * step);
}
} // namespace Base

constexpr unsigned long long operator""_KB(unsigned long long count) { return count << 10; }
constexpr unsigned long long operator""_MB(unsigned long long count) { return count << 20; }
constexpr unsigned long long operator""_GB(unsigned long long count) { return count << 30; }
