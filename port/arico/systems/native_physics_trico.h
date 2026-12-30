// SPDX-License-Identifier: GPL-2.0-or-later
// Trico's physics tasks: the TricoPhysicsExt task
// bodies done by our code (call hooks, native_physics_trico.cpp). The ext object is the post-physics block's + 0x58 (*(Game) + 0x58).
//
// Just-before, debug: TLG_TRICO_BEFORE_SKIP=a,b,c,d,f,g,h,j; TLG_TRICO_BEFORE_DELAY_US=n delays the engine body while it is verified.
// Verify: TLG_TRICO_PHYSICS_VERIFY=after,anim,gather,before (or all): the engine's task runs and mid hooks at its call sites and stores compare what the
// engine computes there with what ours computes from the same state (floats bit for bit, branch choices, the objects called).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativePhysicsTrico {

/// Task:TricoPhysicsExtTick_JustAfterPhysicsEnd.
u64 PS4_SYSV_ABI JustAfter(u64, u64, u64, u64, u64, u64, u64, u64);
/// The body of the physics start in the scene gather: the spear manager (rdi = the ext's + 0x18 object).
u64 PS4_SYSV_ABI Gather(u64 m, u64, u64, u64, u64, u64, u64, u64);
/// JustBeforePhysicsStart's body: the ext (rdi = *(Game) + 0x58).
u64 PS4_SYSV_ABI Before(u64 p, u64, u64, u64, u64, u64, u64, u64);
/// Task:TricoPhysicsExtTick_AnimationPostPhysicsTick; its hook also runs the K2 census note the address had before (SR2).
u64 PS4_SYSV_ABI AnimPost(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

/// debug (race hunt, TLG_VKB_DEAD_VIEW_CHECK=1): an instance group (vt DebugGroupFunctions, inner + 0x38) whose view table the G-buffer plan read; the holder
/// delete hook logs a holder still listed in one of them.
void DbgNoteGroup(u64 inner, u64 group);
bool DbgViewCheckOn();
void DbgInstNote(u64 inner, const char* what);
/// TLG_INST_CLAIM=1: a source of the inner still flagged changed (0x10000000) without the mark: the engine loop must run to refresh it.
bool InstPendingClaimed(u64 inner);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativePhysicsTrico
