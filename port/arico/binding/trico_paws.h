// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: trico paws. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct ToeJoint {
    u8 bytes[0x20];
};
static_assert(offsetof(ToeJoint, bytes) == 0x0);
static_assert(sizeof(ToeJoint) == 0x20);

struct TricoToe {
    u64 rig; ///< the ToeRig
    u8 unused_008[0x8];
    u64 joint_numbers; ///< four u32, places in ToePose::joint_matrices
    u8 unused_018[0xa8];
    u64 joints; ///< four ToeJoint
    u8 unused_0c8[0xf0];
    u64 planes; ///< three of 4 floats
    u8 unused_1c0[0x110];
};
static_assert(offsetof(TricoToe, rig) == 0x0);
static_assert(offsetof(TricoToe, joint_numbers) == 0x10);
static_assert(offsetof(TricoToe, joints) == 0xc0);
static_assert(offsetof(TricoToe, planes) == 0x1b8);
static_assert(sizeof(TricoToe) == 0x2d0);

struct ToeRig {
    u8 unused_000[0x8];
    u64 pose; ///< the ToePose
};
static_assert(offsetof(ToeRig, pose) == 0x8);

struct ToePose {
    u8 unused_000[0x140];
    u64 joint_matrices; ///< a row of 4 x 4 matrices
};
static_assert(offsetof(ToePose, joint_matrices) == 0x140);

struct TricoPaw {
    u8 unused_000[0x10];
    TricoToe toes[3];
    u8 unused_880[0xe0];
};
static_assert(offsetof(TricoPaw, toes) == 0x10);
static_assert(sizeof(TricoPaw) == 0x960);

/// the block of the module that moves the four paws
struct PawBlock {
    u8 unused_000[0x1370];
    TricoPaw paws[4];
};
static_assert(offsetof(PawBlock, paws) == 0x1370);

} // namespace Core::Binding
