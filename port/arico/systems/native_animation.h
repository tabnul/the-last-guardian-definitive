// SPDX-License-Identifier: GPL-2.0-or-later
// The game's animation tick done by our code.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeAnimation {

/// A12a, `Task:AnimationTick`'s execute: the animation manager's two module sets brought up to date (added / removed / released modules,
/// under the manager's mutex and its two spin locks), the character extensions sorted by (stage, priority), each update module run once
/// (`UpdateModule`, with the frame step), and one engine job per character extension (callback CharacterJob, one job group per stage). Call hook "anim_tick"
/// (the K2 census hook's place: its debug note is kept).
u64 PS4_SYSV_ABI AnimationTick(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 return_address, u64 caller_rsp);

/// A12d, an animation extension's post-physics body (slot + 0x50): graph evaluation, pose stages, root motion onto the entity, next
/// pose. Mid hook "anim_post_physics_body" at its entry (the step arrives in xmm0); continues at a bare `ret`.
u64 PS4_SYSV_ABI PostPhysicsBody(GuestHooks::MidContext* c);

u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeAnimation
