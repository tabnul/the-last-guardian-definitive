// SPDX-License-Identifier: GPL-2.0-or-later
// The ragdoll's answer mixed into a character's pose (0x01622420, a step of the pose list after the physics). See ragdoll_blend.cpp.

#pragma once

#include "common/types.h"

namespace Core::NewEngine::RagdollBlend {

enum class Did : u32 { Left, Mixed, Nothing };
/// The whole step for (record, entry): `result` is what the game's returns. Left: nothing was changed, the game's code has to do it
[[nodiscard]] Did Step(u64 record, u64 entry, u64& result);
/// The joints `list` names (`count`) of the pose the ragdoll stands for, as 0x01de6b60 and 0x01e27080 make them (`ragdoll`, its place and turn, the node's flags + 0x30, the pose before).
/// `out` as the pose: joints from + 0x10. False: something the game's code would read is missing
[[nodiscard]] bool Joints(u64 ragdoll, const float* place, const float* turn, u32 flags, u64 pose, const u32* list, u32 count, u64 out);

} // namespace Core::NewEngine::RagdollBlend
