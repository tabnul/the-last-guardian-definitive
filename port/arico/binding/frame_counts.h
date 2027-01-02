// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: frame counts. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// what the attach update gets each frame
struct AttachUpdate {
    u8 unused_000[0x4];
    float step; ///< seconds
};
static_assert(offsetof(AttachUpdate, step) == 0x4);

/// a character held by another (Trico's mouth, a soldier's grip)
struct AttachState {
    u8 unused_000[0x68];
    u64 owner; ///< the held character's AttachedMover
};
static_assert(offsetof(AttachState, owner) == 0x68);

struct AttachedMover {
    u8 unused_000[0xba0];
    float position_delta[3]; ///< the move asked for this frame
};
static_assert(offsetof(AttachedMover, position_delta) == 0xba0);

/// a breakable object that waits before it changes state
struct BreakableDelay {
    u8 unused_000[0x198];
    s32 updates_left;
};
static_assert(offsetof(BreakableDelay, updates_left) == 0x198);

/// the step a part of an animation runs by
struct WorkRecord {
    u8 unused_000[0x14];
    float step; ///< seconds
    float rate; ///< 1 / step
};
static_assert(offsetof(WorkRecord, step) == 0x14);
static_assert(offsetof(WorkRecord, rate) == 0x18);
static_assert(sizeof(WorkRecord) == 0x1c);

struct RigClock {
    u8 unused_000[0xc];
    float step; ///< seconds
};
static_assert(offsetof(RigClock, step) == 0xc);

struct RigAnimation {
    u8 unused_000[0x148];
    WorkRecord default_work; ///< used when no record of the list matches
};
static_assert(offsetof(RigAnimation, default_work) == 0x148);

struct RigInstance {
    u8 unused_000[0x58];
    u64 clock; ///< the RigClock
    u8 unused_060[0x8];
    u64 animation; ///< the RigAnimation
    u8 unused_070[0x168];
    u32 ready;
};
static_assert(offsetof(RigInstance, clock) == 0x58);
static_assert(offsetof(RigInstance, animation) == 0x68);
static_assert(offsetof(RigInstance, ready) == 0x1d8);

/// a soldier hit by Trico
struct ImpactPort {
    u8 unused_000[0x7c];
    s32 updates_since_hit;
};
static_assert(offsetof(ImpactPort, updates_since_hit) == 0x7c);

/// settings of particles that Trico's wind pushes
struct ParticleWindLimits {
    u8 unused_000[0xc8];
    float largest_growth; ///< what the speed can gain in one frame
};
static_assert(offsetof(ParticleWindLimits, largest_growth) == 0xc8);

/// a character that turns with the ground under it
struct GroundFollower {
    u8 unused_000[0xfc];
    float direction_kept; ///< part of the old direction left after one frame
};
static_assert(offsetof(GroundFollower, direction_kept) == 0xfc);

/// the correction that keeps a character's body at the right place above the ground
struct BodyCorrection {
    u8 unused_000[0x5e0];
    float body_position[3]; ///< in the world
};
static_assert(offsetof(BodyCorrection, body_position) == 0x5e0);

/// how the boy turns
struct TurnSettings {
    u8 unused_000[0x5c];
    float speed_kept; ///< part of the turning speed left after one frame; 1: all of it
    float speed_gain; ///< 0: none
    float first_speed; ///< the largest float: no limit
};
static_assert(offsetof(TurnSettings, speed_kept) == 0x5c);
static_assert(offsetof(TurnSettings, speed_gain) == 0x60);
static_assert(offsetof(TurnSettings, first_speed) == 0x64);

/// a flying bat
struct BatFlight {
    u8 unused_000[0x360];
    s32 updates_left; ///< until the new direction is reached
};
static_assert(offsetof(BatFlight, updates_left) == 0x360);

} // namespace Core::Binding
