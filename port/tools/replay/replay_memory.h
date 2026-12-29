// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <map>
#include <string>

#include "base/types.h"

/// The game's memory, in a replay: one block of our own that has room for every range a trace names. The graphics card reaches it the way it reaches the game's (the runtime
/// functions the device layer asks for memory with are answered from here, replay_memory.cpp).
///
/// First `Note` every range, then `Build`; from then on `At` gives the place a recorded address has here. Ranges that lie close together stay as far apart as they were.
namespace Core::Replay::Memory {

void Note(u64 address, u64 bytes);
[[nodiscard]] bool Build(std::string& error);
/// 0 for an address nobody noted
[[nodiscard]] u64 At(u64 address);
[[nodiscard]] u64 Bytes(); ///< of the whole block

} // namespace Core::Replay::Memory
