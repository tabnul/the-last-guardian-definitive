// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A15 (2026-11-30): the game's side of physics done by our code (Havok's own code stays the game's: middleware).
// Part 1: the rigid-body watch passes (RBSnoopPreProcess / PostProcess bodies 0x01dc7d00 / 0x01dc7f80) and the physics manager's update
// and end steps (0x01db9040 / 0x01db96a0). Parts 2-6: phases, character pre / post, ragdolls, penetration solver, watch tick, and the
// physics start step PhysicsBegin 0x01db53b0 (world swap, four rosters, eight parallel walks). TLG_LEGACY_PHYSICS=1 gives all back to the
// engine; TLG_PHYSICS_OFF=snoop,update,end,phases,character,ragdoll,solver_pre,solver_post,snoop_tick,character_pre,begin per part;
// TLG_PHYSICS_VERIFY=snoop checks the watch passes against the engine's.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativePhysics {

u64 FindHandler(const char* name);
nlohmann::json Report();
/// New engine, part "lean": each walk's time, shared out and alone
nlohmann::json LeanReport();

} // namespace Core::NativePhysics
