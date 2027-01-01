// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// The function tables of the game's own classes, as addresses of the unpacked game program.

#pragma once

#include "base/types.h"

namespace Core::Binding::At {

inline constexpr u64 CompoundShapeFunctions = 0x026bbf50; ///< a CompoundShape
inline constexpr u64 TriangleShapeFunctions = 0x026cd190; ///< a TriangleShape of the physics library
inline constexpr u64 ConditionEventFunctions = 0x026cfa80;
inline constexpr u64 QueryMeshJobFunctions = 0x026d0e70;
inline constexpr u64 NearestPointJobFunctions = 0x026d0e90;
inline constexpr u64 RayProbeCommandFunctions = 0x026d0eb0;
inline constexpr u64 ItemTestGroupFunctions = 0x026d0f60;
inline constexpr u64 DebugRecordFunctions = 0x026d0f88;
inline constexpr u64 SpreadCharacterJobFunctions = 0x026d1200;
inline constexpr u64 ManagerJobFunctions = 0x026d1220;
inline constexpr u64 EntityJobFunctions = 0x026d1240;
inline constexpr u64 ConsoleCommandFunctions = 0x026d1298;
inline constexpr u64 PhysicsMessageFunctions = 0x026d3e18;
inline constexpr u64 PhysicsCommandFunctions = 0x026d3e38;
inline constexpr u64 RayTestGroupFunctions = 0x026d4ec8;
inline constexpr u64 TaskObjectFunctions = 0x026d54b8;
inline constexpr u64 UpdateBonesJobFunctions = 0x026d57d8;
inline constexpr u64 BoundCallFunctions = 0x026d7010; ///< what a callback object calls: one plain function
inline constexpr u64 NodeCallbackFunctions = 0x026d7060; ///< a callback object that holds the data for its call
inline constexpr u64 JobRecordFunctions = 0x026d7090;
inline constexpr u64 ControllerJobFunctions = 0x026d7258;
inline constexpr u64 ReleaseCommandFunctions = 0x026d7478;
inline constexpr u64 FieldCommandFunctions = 0x026d7498;
inline constexpr u64 NameCommandFunctions = 0x026d74b8;
inline constexpr u64 VolumeTaskFunctions = 0x026da4d8;
inline constexpr u64 VertexModifierFunctions = 0x026dbfc8; ///< the special entry of a batch
inline constexpr u64 TricoBodySetupJobFunctions = 0x026dd298;
inline constexpr u64 ParticleRangeJobFunctions = 0x026dd2b8;
inline constexpr u64 BirdPartJobFunctions = 0x026de2b8;
inline constexpr u64 LinkCommandFunctions = 0x026df208;
inline constexpr u64 HoldCommandFunctions = 0x026df300;
inline constexpr u64 SplashSetups = 0x026e5b30;
inline constexpr u64 PushCommandFunctions = 0x026e5d60;
inline constexpr u64 ParticleIndexHolderFunctions = 0x026e6e28;
inline constexpr u64 BufferHolderFunctions = 0x026e6e48;
inline constexpr u64 CloudObjectFunctions = 0x026e74c0;
inline constexpr u64 TargetSetFunctions = 0x026e74e0;
inline constexpr u64 OcclusionHistoryFunctions = 0x026e7670;
inline constexpr u64 GraphCountVisitorFunctions = 0x026e7b10;
inline constexpr u64 GraphFillVisitorFunctions = 0x026e7b30;
inline constexpr u64 CharacterJobFunctions = 0x026e7b80;
inline constexpr u64 PostPhysicsJobFunctions = 0x026e7ba0;
inline constexpr u64 GraphCountRecordFunctions = 0x026e8278;
inline constexpr u64 GraphFillRecordFunctions = 0x026e8290;
inline constexpr u64 AllocatorFunctions = 0x026e9ff0;
inline constexpr u64 OwnSpaceHeapFunctions = 0x026ea040;
inline constexpr u64 PlainHeapFunctions = 0x026ea090;
inline constexpr u64 EmitterFinishedEventFunctions = 0x026ea9a0;
inline constexpr u64 RosterNineJobFunctions = 0x026eb110;
inline constexpr u64 BeginRosterZeroJobFunctions = 0x026eb150;
inline constexpr u64 RosterSevenJobFunctions = 0x026eb170;
inline constexpr u64 RosterEightJobFunctions = 0x026eb190;
inline constexpr u64 RosterZeroJobFunctions = 0x026eb1b0;
inline constexpr u64 RosterTwoJobFunctions = 0x026eb1d0;
inline constexpr u64 RosterThreeJobFunctions = 0x026eb1f0;
inline constexpr u64 TellStepJobFunctions = 0x026eb210;
inline constexpr u64 TellStepContextJobFunctions = 0x026eb230;
inline constexpr u64 WorldStepJobFunctions = 0x026eb250;
inline constexpr u64 CharacterStepJobFunctions = 0x026eb270;
inline constexpr u64 CullJobFunctions = 0x026ec300;
inline constexpr u64 CameraSnapshotFunctions = 0x026ec320;
inline constexpr u64 NodeRefreshJobFunctions = 0x026ed6a8;
inline constexpr u64 WorldSharedJobFunctions = 0x026ed6c8;
inline constexpr u64 FrameUpdateJobFunctions = 0x026ed6e8;
inline constexpr u64 DebugGroupFunctions = 0x026f0150;
inline constexpr u64 LightBufferFunctions = 0x026f0170;
inline constexpr u64 TileLightBufferFunctions = 0x026f0190;
inline constexpr u64 FileSystemFunctions = 0x026f08d8;
inline constexpr u64 CollisionCodecFunctions = 0x026f3860;
inline constexpr u64 CollisionFilterFunctions = 0x026f38a8;
inline constexpr u64 TriangleGeometryFunctions = 0x026f3b90; ///< a TriangleGeometry
inline constexpr u64 GameTriangleShapeFunctions = 0x026f3be8; ///< the game's own class of TriangleShape
inline constexpr u64 VoiceRecordFunctions = 0x026f3fb0;
inline constexpr u64 VoiceBankRecordFunctions = 0x026f3fd0;
inline constexpr u64 BankRecordFunctions = 0x026f40b8;
inline constexpr u64 PlacementRecordFunctions = 0x026f40d8;
inline constexpr u64 RecordFunctions = 0x026f40f8;
inline constexpr u64 GraphicsObjectFunctions = 0x026fe110;
inline constexpr u64 GraphicsContextFunctions = 0x026fe200; ///< the entry for Unmap in the function table of the graphics context
inline constexpr u64 FetchObjectFunctions = 0x026fe270; ///< the function table of a FetchObject
inline constexpr u64 SampledViewFunctions = 0x026fe3b0;
inline constexpr u64 GraphicsViewBaseFunctions = 0x026fe4b0;
inline constexpr u64 FinishReturnValue = 0x02700698;

} // namespace Core::Binding::At
