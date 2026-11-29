// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A12 (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the game's animation tick done by our code.
// TLG_LEGACY_ENGINE_ANIMATION=1 gives it back to the engine.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeAnimation {

/// A12a, `Task:AnimationTick`'s execute (ghidra 0x01d0ded0): the animation manager's two module sets brought up to date (added / removed / released modules,
/// under the manager's mutex and its two spin locks), the character extensions sorted by (stage, priority), each update module run once
/// (`FUN_01cbeb80`, with the frame step), and one engine job per character extension (callback 0x01caa310, one job group per stage). Call hook "anim_tick"
/// (the K2 census hook's place: its debug note is kept).
u64 PS4_SYSV_ABI AnimationTick(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 return_address, u64 caller_rsp);

/// A12d, an animation extension's post-physics body (ghidra 0x015a3130, slot + 0x50): graph evaluation, pose stages, root motion onto the entity, next
/// pose. Mid hook "anim_post_physics_body" at its entry (the step arrives in xmm0); continues at a bare `ret`.
u64 PS4_SYSV_ABI PostPhysicsBody(GuestHooks::MidContext* c);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeAnimation
