// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <span>

#include <nlohmann/json_fwd.hpp>

#include "arico/tracker/landings.h"
#include "arico/vk/vk_common.h"
#include "arico/vk/vk_storage.h"

/// What the card makes for the game's memory. The card never writes that memory itself: it writes a buffer of ours (a landing), and the processor copies that into the game's memory
/// once the card is done, before the game is told so (the end of every Stream::Wait). Until then whoever reads the range reads the landing.
namespace Core::Device::Landings {

/// A landing for `range`, whose memory is `game`. At the game's call, on its thread: landings are delivered in the order of these calls. `partly`: the card may leave some of the range
/// as it is (the output of a shader): it finds the contents from before there, and only what it changed is copied. False: no memory for it.
bool Make(const MemoryRange& range, const Storage::Memory& game, bool partly, Storage::Memory& out);
/// In the job that writes it, in front of the write. Does nothing for memory that is no landing.
void Begin(vk::CommandBuffer cmd, const Storage::Memory& landing);

/// Is there any landing the game's memory does not have yet?
[[nodiscard]] bool Any();
/// The newest landing that holds the whole range; false: read the game's memory. `recording`: the caller is on the recording side.
bool Find(const MemoryRange& range, bool recording, Storage::Memory& out);

/// Copies what the submissions up to `value` made into the game's memory
void Deliver(u64 value);

/// For the physics question's own parcel (Stream::NoteLanding), on its thread. Before the processor's first look at a landing the card has finished:
void MakeVisible(u64 id);
/// The parcel is over on the card: its landings go into the game's memory
void DeliverParcel(std::span<const Tracker::LandingList::Piece> pieces);
/// Not the parcel's end but that of submission `value` brings this landing to the game
void GoWith(u64 id, u64 value);
/// Once a frame
void Tick();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Device::Landings
