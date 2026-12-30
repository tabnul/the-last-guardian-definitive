// SPDX-License-Identifier: GPL-2.0-or-later
// The game's side of physics done by our code (Havok's own code stays the game's: middleware).
// Part 1: the rigid-body watch passes (RBSnoopPreProcess / PostProcess) and the physics manager's update
// and end steps. Parts 2-6: phases, character pre / post, ragdolls, penetration solver, watch tick, and the
// physics start step PhysicsBegin (world swap, four rosters, eight parallel walks).
// TLG_PHYSICS_VERIFY=snoop checks the watch passes against the engine's.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativePhysics {

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativePhysics
