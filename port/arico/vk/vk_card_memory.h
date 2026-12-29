// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "arico/vk/vk_storage.h"

/// The game's memory outside the buffers and images of the card: the card never touches it, the processor copies it at its use (Stream::Snapshot, Stream::GameRead). The frame ring
/// (the memory the game fills anew every frame) is memory of our own that the processor and the card both use.
namespace Core::Device::CardMemory {

/// Connects the storage of the draw path to the card, once the card is open; false before that (the object is then made at its first use)
bool Open();
[[nodiscard]] bool IsOpen() noexcept;

/// Constants in the frame ring are read from there by the card: the game writes them once per frame. Anywhere else the game may write the next values before the card reads
/// these, so constants up to this size are copied at the call; larger ones are read from their buffer. The frame recorder (vk_trace.cpp) follows the same rule.
constexpr u64 MostCopiedConstants = 64u << 10;

/// Where a range is: in the frame ring (`own`), or in the game's memory (`game`); not Found() when it is in neither
[[nodiscard]] Storage::Memory GameMemory(u64 address, u64 bytes);
/// The range in the frame ring; false: it is not (all) there
[[nodiscard]] bool InRing(u64 address, u64 bytes, Storage::Memory& out);

/// Moves the frame ring into our own memory that the processor writes and the card reads (the card's, or else the computer's): `bytes` and `start` stand in the game's record of the ring, whose base address becomes ours. Once; true when
/// it is there.
bool PlaceRing(u32 bytes, u64& start);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Device::CardMemory
