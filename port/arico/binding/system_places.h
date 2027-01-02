// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Places in the stack frames of the game's own system functions, counted down from the frame pointer. Known only from what our hooks in port/arico read there.

#pragma once

#include "base/types.h"

namespace Core::Binding {

/// the step that hands contacts to the entities
inline constexpr u64 ContactContextBelowFrame = 0x70;
/// the step that readies the probe grids: a GameArray of ProbeGrid addresses
inline constexpr u64 GridListBelowFrame = 0x50;

/// the foot pin markers of Trico's animation: the time in the animation
inline constexpr u64 PinTimeBelowFrame = 0xe0;
/// a sound event of an impact: the port it goes to and the hash of its name
inline constexpr u64 ImpactPortBelowFrame = 0x298;
inline constexpr u64 ImpactNameBelowFrame = 0x70;

/// the tick after the physics step: where an effect starts, and the message about an impact
inline constexpr u64 EffectPositionBelowFrame = 0x40;
inline constexpr u64 EffectRotationBelowFrame = 0x60;
inline constexpr u64 ImpactMessageBelowFrame = 0xd0;

/// the links of a body to an animation: the array of LinkEntry records (its address) and the matrix of the moved end
inline constexpr u64 LinkArrayBelowFrame = 0x1f0;
inline constexpr u64 LinkMatrixBelowFrame = 0x140;
/// a body that is snapped to its joints
inline constexpr u64 SnapBodyMatrixBelowFrame = 0x70;
inline constexpr u64 SnapJointMatrixBelowFrame = 0xb0;
inline constexpr u64 SnapOffsetBelowFrame = 0xf0;
inline constexpr u64 SnapPlaceBelowFrame = 0x1a0;
/// a chain that follows a body: the body's new place and rotation, how far it moved, and the counter of ticks (its address)
inline constexpr u64 ChainPlaceBelowFrame = 0x1d0;
inline constexpr u64 ChainRotationBelowFrame = 0x1b0;
inline constexpr u64 ChainMovedXBelowFrame = 0x218;
inline constexpr u64 ChainMovedYBelowFrame = 0x220;
inline constexpr u64 ChainMovedZBelowFrame = 0x228;
inline constexpr u64 ChainCounterBelowFrame = 0x200;
/// a joint that follows: its new place
inline constexpr u64 JointPlaceBelowFrame = 0x1e0;

/// the gathering of spear hits: the entry in work (array and byte offset in it), and where the spear sticks
inline constexpr u64 SpearEntriesBelowFrame = 0x1d0;
inline constexpr u64 SpearEntryOffsetBelowFrame = 0x200;
inline constexpr u64 StickDirectionBelowFrame = 0x140;
inline constexpr u64 StickPlaceBelowFrame = 0x150;
/// the search for the triangle a spear went through: what it works on and what it found
inline constexpr u64 SpearSetBelowFrame = 0x1e0;
inline constexpr u64 MeshHitIndexBelowFrame = 0x250;
inline constexpr u64 TriangleBelowFrame = 0x210;
inline constexpr u64 TriangleDepthBelowFrame = 0x208;
inline constexpr u64 TriangleUBelowFrame = 0x228;
inline constexpr u64 TriangleVBelowFrame = 0x230;
inline constexpr u64 TriangleHitXBelowFrame = 0x248;
inline constexpr u64 TriangleHitYBelowFrame = 0x240;
inline constexpr u64 TriangleHitZBelowFrame = 0x238;

/// the function that makes the paint colours: two tables of 8 entries, a colour and a value each, for Trico and for the spray
inline constexpr s64 PaintTricoColoursBelowFrame = 0x70;
inline constexpr s64 PaintTricoValuesBelowFrame = 0x6c;
inline constexpr s64 PaintSprayColoursBelowFrame = 0xb0;
inline constexpr s64 PaintSprayValuesBelowFrame = 0xac;

/// the loop that makes the additive difference of two poses: its weight, and the record of the pose stage it belongs to (its address)
inline constexpr u64 PoseDifferenceWeightBelowFrame = 0x58;
inline constexpr u64 PoseDifferenceCallBelowFrame = 0x88;
/// the loop that mixes two poses with a weight for each joint: the record of the pose stage, the two poses and the result (addresses)
inline constexpr u64 JointMixCallBelowFrame = 0x40;
inline constexpr u64 JointMixTopPoseBelowFrame = 0x48;
inline constexpr u64 JointMixResultBelowFrame = 0x50;
inline constexpr u64 JointMixLowerPoseBelowFrame = 0x60;
/// the loop over the ragdoll's bone rays: the solver, the cast request, where the request's last word comes from, the physics manager,
/// and the object the answer holds
inline constexpr u64 BoneRaySolverBelowFrame = 0x178;
inline constexpr u64 BoneRayRequestBelowFrame = 0xf0;
inline constexpr u64 BoneRayLastWordBelowFrame = 0x140;
inline constexpr u64 BoneRayManagerBelowFrame = 0x170;
inline constexpr u64 BoneRayHitObjectBelowFrame = 0x48;
/// an animation layer node that hands the pin prediction over: the record of its tick call (its address)
inline constexpr u64 PinCallBelowFrame = 0x40;

} // namespace Core::Binding
