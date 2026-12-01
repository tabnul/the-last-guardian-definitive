// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A15, Trico's physics tasks (2026-11-30, documents/tlg/native plan/engine/engine-ownership-plan.md): the TricoPhysicsExt task
// bodies done by our code (call hooks, native_physics_trico.cpp). The ext object is the post-physics block's + 0x58 (*(0x06832568) + 0x58).
//
// Off: TLG_LEGACY_PHYSICS=1 (all of A15) or TLG_LEGACY_TRICO_PHYSICS=1 (this part), or per task TLG_TRICO_PHYSICS_OFF=after,anim,gather,before.
// Just-before (0x01ab07b0) is opt-in: TLG_TRICO_BEFORE=1 (debug: TLG_TRICO_BEFORE_SKIP=a,b,c,d,f,g,h,j; TLG_TRICO_BEFORE_DELAY_US=n delays the engine body).
// Verify: TLG_TRICO_PHYSICS_VERIFY=after,anim,gather,before (or all): the engine's task runs and mid hooks at its call sites and stores compare what the
// engine computes there with what ours computes from the same state (floats bit for bit, branch choices, the objects called).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativePhysicsTrico {

/// Task:TricoPhysicsExtTick_JustAfterPhysicsEnd (ghidra 0x0124c710).
u64 PS4_SYSV_ABI JustAfter(u64, u64, u64, u64, u64, u64, u64, u64);
/// GatherScene_PhysicsStart's body (ghidra 0x01aa06d0): the spear manager (rdi = the ext's + 0x18 object).
u64 PS4_SYSV_ABI Gather(u64 m, u64, u64, u64, u64, u64, u64, u64);
/// JustBeforePhysicsStart's body (ghidra 0x01ab07b0): the ext (rdi = *(0x06832568) + 0x58).
u64 PS4_SYSV_ABI Before(u64 p, u64, u64, u64, u64, u64, u64, u64);
/// Task:TricoPhysicsExtTick_AnimationPostPhysicsTick (ghidra 0x01249ed0); its hook also runs the K2 census note the address had before (SR2).
u64 PS4_SYSV_ABI AnimPost(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);

/// debug (race hunt, TLG_VKB_DEAD_VIEW_CHECK=1): an instance group (vt 0x026f0150, inner + 0x38) whose view table the G-buffer plan read; the holder
/// delete hook (0x01c450a0) logs a holder still listed in one of them.
void DbgNoteGroup(u64 inner, u64 group);
bool DbgViewCheckOn();
void DbgInstNote(u64 inner, const char* what);
/// TLG_INST_CLAIM=1: a source of the inner still flagged changed (0x10000000) without the mark: the engine loop must run to refresh it.
bool InstPendingClaimed(u64 inner);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativePhysicsTrico
