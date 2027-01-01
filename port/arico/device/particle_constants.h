// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"

/// Which records a particle dispatch works on, kept from the moment the game writes its constants: the memory they go to is slow to read right after.
namespace Core::Device::ParticleConstants {

/// The constant buffer `buffer` was just updated from `source` (the game gave it new memory and a new version). Kept for the dispatches that follow on this thread, when it has
/// the size of the particles' block: its number of records and the first one.
void Note(u64 buffer, u64 source);

/// For a dispatch that is recorded later, on another thread: asked at the game's call, given to that thread while it records (null: over)
struct Given {
    bool known{};
    u32 count{}, first{};
};
/// What was noted for the buffer with this id, in this memory; on a thread that records for another one what it was given
[[nodiscard]] Given Noted(u64 buffer_id, u64 address);
void Give(const Given* constants);

} // namespace Core::Device::ParticleConstants
