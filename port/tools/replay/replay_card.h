// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>

/// The graphics card a replay runs on
namespace Core::Replay {

/// Whether there is a card (and a driver) the game's renderer can start on; it stops the whole program where there is none. `why`: what is missing.
[[nodiscard]] bool HasCard(std::string& why);
/// Starts the game's Vulkan device and the store of its draw path, without a window. `card`: its number in the driver's list, -1: the one the game picks.
[[nodiscard]] bool OpenCard(int card, std::string& error);

} // namespace Core::Replay
