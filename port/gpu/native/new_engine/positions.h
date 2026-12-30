// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's positions (see engine.h): the places, boxes and "shown" of all objects, only where something changed.
//
// The game goes over its tree of some ten thousand objects twice a step, object by object, child list by child list; almost all of them have nothing to do, and nearly the whole time is
// waiting for memory. Here the tree is written down once as flat lists (every object behind its parent). A walk reads the first 64 bytes of each object (its marks) and nothing more of one
// that is at rest. Three functions of the game change the tree; our hooks on them have the lists they touch written anew.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Positions {

/// Task:WorldTransform, after the queue of attachments: every object below the world whose place is old gets its new one. The caller holds the world's read lock. How many were made new
u32 Places(u64 world);
/// Task:WorldVolumes: last step's matrix, "shown", box. The caller holds the world's read lock. The number of objects
u32 Boxes(u64 world);
/// Somebody else went over `node` and what is below it (0x01d1c3b0 / 0x01d1c410 outside our two walks): its tree is looked at whole for two steps
void Touched(u64 node);

[[nodiscard]] u64 FindHandler(const char* name);
/// Every object left at rest is looked at after all, and compared with what the full walk would give (/new_engine?check=1; slow)
void SetCheck(bool on);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Positions
