// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Birds" (32768): the bird head's post-animation tick (BirdHeadPostAnimTick, a long one in the row where the bird head is)
// cut into more pieces for our workers. Bit 1: the triangle trace (0x01a1d400) in portions of the records, each into a grid of its own, the grids
// merged by the rule the game merges its two halves with (the nearer distance, the first one on a tie). Bit 2: the five segment lists (the game:
// four jobs and the tick's own thread, then a wait for all five) as one list of elements; an element writes only its own mask.
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "common/types.h"

namespace Core::NewEngine::BirdRays {

void Switch(bool wanted);
void SetBits(u32 bits);
void SetCheck(bool on);
/// Every segment element of the head (+ 0x290 lists) marked, by this thread and the workers; false: not ours now, the game's jobs do it
[[nodiscard]] bool Segments(u64 head);
/// The time of one segment pass, for the report (ours and the game's)
void SegmentsTook(u64 ns);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::BirdRays
