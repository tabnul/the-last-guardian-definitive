// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the ragdoll's answer in a character's pose. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/animation.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// how the ragdoll's bones become the joints of the skeleton
struct RagdollSkeletonSetup {
    u8 unused_000[0x20];
    GameArray parents; ///< u32 for each joint, all bits set = none
    GameArray mapped; ///< RagdollJointMap records
    GameArray chains; ///< RagdollJointChain records
    GameArray outer; ///< u32 each: joints further out, which follow their parent
};
static_assert(offsetof(RagdollSkeletonSetup, parents) == 0x20);
static_assert(offsetof(RagdollSkeletonSetup, mapped) == 0x38);
static_assert(offsetof(RagdollSkeletonSetup, chains) == 0x50);
static_assert(offsetof(RagdollSkeletonSetup, outer) == 0x68);

/// a joint that takes a bone's place
struct RagdollJointMap {
    u32 bone;
    u32 joint;
    u8 unused_008[0x48];
};
static_assert(offsetof(RagdollJointMap, bone) == 0x0);
static_assert(offsetof(RagdollJointMap, joint) == 0x4);
static_assert(sizeof(RagdollJointMap) == 0x50);

/// joints between two bones, turned so that their end meets the next bone
struct RagdollJointChain {
    u32 bone; ///< the one the first joint hangs on
    u32 next_bone;
    u32 first_joint;
    u32 last_joint;
    PoseBone offset; ///< of the first joint beside its bone; state and name are not read
    float next_offset[4]; ///< where the end meets the next bone, beside that bone
    u8 unused_060[0x30];
};
static_assert(offsetof(RagdollJointChain, bone) == 0x0);
static_assert(offsetof(RagdollJointChain, next_bone) == 0x4);
static_assert(offsetof(RagdollJointChain, first_joint) == 0x8);
static_assert(offsetof(RagdollJointChain, last_joint) == 0xc);
static_assert(offsetof(RagdollJointChain, offset) == 0x10);
static_assert(offsetof(RagdollJointChain, next_offset) == 0x50);
static_assert(sizeof(RagdollJointChain) == 0x90);

/// the ragdoll of a model; starts with the fields of SceneNode
struct RagdollObject {
    u8 unused_000[0x238];
    u32 ready; ///< 0: no answer is taken from it
    u8 unused_23c[0x4];
    GameArray bodies; ///< RagdollBodyNode addresses, by bone
    u64 mix_source; ///< 0: no answer is made
    u8 unused_260[0x48];
    u64 kept_places; ///< 0 = none, else u32 for each joint: not 0 = it may keep the pose's place
    u8 unused_2b0[0xc8];
    RagdollSkeletonSetup setup;
};
static_assert(offsetof(RagdollObject, ready) == 0x238);
static_assert(offsetof(RagdollObject, bodies) == 0x240);
static_assert(offsetof(RagdollObject, mix_source) == 0x258);
static_assert(offsetof(RagdollObject, kept_places) == 0x2a8);
static_assert(offsetof(RagdollObject, setup) == 0x378);

/// a bone of the ragdoll; starts with the fields of SceneNode
struct RagdollBodyNode {
    u8 unused_000[0x238];
    u32 ready; ///< 0: its place is not taken
};
static_assert(offsetof(RagdollBodyNode, ready) == 0x238);

/// the component of a ragdoll that says whether its answer is wanted
struct RagdollPart {
    u8 unused_000[0x4c];
    u32 mix_off; ///< 1 = the pose is left as it is
};
static_assert(offsetof(RagdollPart, mix_off) == 0x4c);

/// what the entry of the mixing job points at
struct RagdollMixSettings {
    u8 unused_000[0x30];
    u32 flags; ///< 2 = joints but the first keep the pose's place, 4 = only those marked in RagdollObject.kept_places
    u8 place_bits; ///< bit 0: the place and turn the pose stages moved are left out
};
static_assert(offsetof(RagdollMixSettings, flags) == 0x30);
static_assert(offsetof(RagdollMixSettings, place_bits) == 0x34);

} // namespace Core::Binding
