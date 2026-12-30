// Written by testdata/orders/ne_table.py from the study of the task orders (26 December 2026); do not edit by hand.
// TASK(name, part): the 120 tasks of a step in play; parts: 1 start, 2 positions, 3 decide, 4 move, 5 physics, 6 settle, 7 question, 8 boy, late part, 9 picture, 10 effects, 11 scripts, 12 sound, 13 other
TASK("ControllerPrepareTick", 1)
TASK("DelayPrepareTick", 1)
TASK("EventBeginFrame", 1)
TASK("Game", 1)
TASK("MenuManagerInstance", 1)
TASK("OverlayScreenTick", 1)
TASK("RegionTick", 1)
TASK("ScriptMgr", 1)
TASK("TrackingExtManagerTick", 1)
TASK("mission_commands", 1)
TASK("DemoManager", 2)
TASK("GameObjectManagerTick", 2)
TASK("PathManager", 2)
TASK("SmallAnimalNaviPointManager", 2)
TASK("World", 2)
TASK("WorldTransform", 2)
TASK("WorldVolumes", 2)
TASK("Ai2InterestsTick", 3)
TASK("Ai2PlayerEntityBridgeTick", 3)
TASK("Ai2PrepareScriptTick", 3)
TASK("Ai2PrepareTick", 3)
TASK("Ai2Tick", 3)
TASK("ControllerTick", 3)
TASK("SensorPrepareTick", 3)
TASK("SmallAnimalPrepareTick", 3)
TASK("VolumeManager", 3)
TASK("_FurControlManager", 3)
TASK("mission_commands_break", 3)
TASK("navmeshmanager", 3)
TASK("Ai2PhysicsTick", 4)
TASK("Ai2PrePhysicsTick", 4)
TASK("AnimationTick", 4)
TASK("BirdHeadPostAnimTick", 4)
TASK("CharacterAnimationUpdateBonesTask", 4)
TASK("EventPrePhysics", 4)
TASK("PhysicsCharacterPreProc", 4)
TASK("RBPenetrationSolverPreProcess", 4)
TASK("RBSnoopPreProcess", 4)
TASK("RagdollPrePhysics", 4)
TASK("RagdollStart", 4)
TASK("SensorPrePhysicsTick", 4)
TASK("TimerExtTick", 4)
TASK("TricoPhysicsExtTick_GatherScene_PhysicsStart", 4)
TASK("TricoPhysicsExtTick_JustBeforePhysicsStart", 4)
TASK("WindSwingTick", 4)
TASK("PhysicsBegin", 5)
TASK("PhysicsBeginPhase0", 5)
TASK("PhysicsEnd", 5)
TASK("PhysicsEndPhase0", 5)
TASK("PhysicsUpdatePhase0", 5)
TASK("AnimPostPhysics", 6)
TASK("CameraManagerAfterAnimeTick", 6)
TASK("EnvironmentMgr", 6)
TASK("Event", 6)
TASK("PhysicsBatchRaycast", 6)
TASK("PhysicsCharacterColliderFeedback", 6)
TASK("PhysicsCharacterPostProc", 6)
TASK("RBPenetrationSolverPostProcess", 6)
TASK("RBSnoopPostProcess", 6)
TASK("RBSnoopTick", 6)
TASK("RagdollPostPhysics", 6)
TASK("SensorPostPhysicsTick", 6)
TASK("TricoPhysicsExtTick_JustAfterPhysicsEnd", 6)
TASK("WaterSamplerTick", 6)
TASK("DelayPostPhysicsComputeFrame", 7)
TASK("DelayPostPhysicsComputeGather", 7)
TASK("PointTrackerManagerTick", 7)
TASK("SmallAnimalPreComputeFrameTick", 7)
TASK("CameraManager", 8)
TASK("DelayAnimPostPhysicsTick", 8)
TASK("DelayAnimWorldUpdateTick", 8)
TASK("DelayPostPhysicsCollectComputeResults", 8)
TASK("DelayProxyPostPhysicsTick", 8)
TASK("DelayRagdollPostPhysicsTick", 8)
TASK("DelaySensorPostPhysicsTick", 8)
TASK("MeshSectionAfterQueryTick", 8)
TASK("MeshSectionBeforeQueryTick", 8)
TASK("MeshSectionNearestQueryTick", 8)
TASK("TrackingExtManagerUpdate", 8)
TASK("TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults", 8)
TASK("TricoPhysicsExtTick_AnimationPostPhysicsTick", 8)
TASK("AreaFxTick", 9)
TASK("ComputeFrame", 9)
TASK("FlipScreen", 9)
TASK("FramerateLimitter", 9)
TASK("GatherSceneOnly", 9)
TASK("Modifier", 9)
TASK("PrepareMaterial", 9)
TASK("PrepareScene", 9)
TASK("PrepareSkin", 9)
TASK("SceneCull", 9)
TASK("SceneDraw", 9)
TASK("_GuideSystemTask", 9)
TASK("_SpellSystemTask", 9)
TASK("_SubtitleSystemTask", 9)
TASK("CondorMiscColorExtPrepareTick", 10)
TASK("CondorMiscColorExtTick", 10)
TASK("ParticleColSim", 10)
TASK("ParticleProc", 10)
TASK("ParticleSim", 10)
TASK("TricoParticleGen", 10)
TASK("TricoParticlePrepare", 10)
TASK("TricoParticleProc", 10)
TASK("TricoParticleSim", 10)
TASK("BehindPhysicsScriptTick", 11)
TASK("CondEvalTask", 11)
TASK("LuaTick", 11)
TASK("ScriptMgrGc", 11)
TASK("SndTickSub", 12)
TASK("SoundMgr", 12)
TASK("SoundMgrPre", 12)
TASK("soundtask", 12)
TASK("Ai2DebugDispTick", 13)
TASK("CharacterAnimationDebugDispTask", 13)
TASK("RenderFrame", 13)
TASK("Resource", 13)
TASK("TricoParticleGather", 13)
TASK("TricoPhysicsExtBarrier_SceneGraphChangeEnd", 13)
TASK("WorldPostAnim", 13)
TASK("pamanagertask", 13)
// ORDER(first, second, kind): N needed, O needed but only inside one character or object, X only the shared piece is concerned, W ours and not the game's, S not read, but it makes sense, C needed in two rare cases (the camera read by scripts),
// G falls away by design, R the game has it and reading found no reason, L the game has it by way of other tasks and nobody read this pair yet
ORDER(17, 20, 'N') // Ai2InterestsTick > Ai2PrepareTick
ORDER(29, 104, 'N') // Ai2PhysicsTick > BehindPhysicsScriptTick
ORDER(30, 34, 'N') // Ai2PrePhysicsTick > EventPrePhysics
ORDER(19, 21, 'N') // Ai2PrepareScriptTick > Ai2Tick
ORDER(19, 22, 'N') // Ai2PrepareScriptTick > ControllerTick
ORDER(20, 19, 'N') // Ai2PrepareTick > Ai2PrepareScriptTick
ORDER(21, 29, 'N') // Ai2Tick > Ai2PhysicsTick
ORDER(21, 30, 'N') // Ai2Tick > Ai2PrePhysicsTick
ORDER(21, 104, 'N') // Ai2Tick > BehindPhysicsScriptTick
ORDER(21, 45, 'N') // Ai2Tick > PhysicsBegin
ORDER(21, 40, 'N') // Ai2Tick > SensorPrePhysicsTick
ORDER(21, 27, 'N') // Ai2Tick > mission_commands_break
ORDER(21, 28, 'N') // Ai2Tick > navmeshmanager
ORDER(50, 65, 'N') // AnimPostPhysics > DelayPostPhysicsComputeGather
ORDER(31, 30, 'N') // AnimationTick > Ai2PrePhysicsTick
ORDER(31, 113, 'N') // AnimationTick > CharacterAnimationDebugDispTask
ORDER(31, 34, 'N') // AnimationTick > EventPrePhysics
ORDER(31, 49, 'N') // AnimationTick > PhysicsUpdatePhase0
ORDER(31, 40, 'N') // AnimationTick > SensorPrePhysicsTick
ORDER(31, 67, 'N') // AnimationTick > SmallAnimalPreComputeFrameTick
ORDER(104, 106, 'N') // BehindPhysicsScriptTick > LuaTick
ORDER(104, 61, 'N') // BehindPhysicsScriptTick > SensorPostPhysicsTick
ORDER(68, 51, 'N') // CameraManager > CameraManagerAfterAnimeTick
ORDER(68, 90, 'N') // CameraManager > SceneCull
ORDER(51, 50, 'N') // CameraManagerAfterAnimeTick > AnimPostPhysics
ORDER(51, 104, 'N') // CameraManagerAfterAnimeTick > BehindPhysicsScriptTick
ORDER(33, 51, 'N') // CharacterAnimationUpdateBonesTask > CameraManagerAfterAnimeTick
ORDER(82, 64, 'N') // ComputeFrame > DelayPostPhysicsComputeFrame
ORDER(82, 84, 'N') // ComputeFrame > FramerateLimitter
ORDER(95, 96, 'N') // CondorMiscColorExtPrepareTick > CondorMiscColorExtTick
ORDER(0, 17, 'N') // ControllerPrepareTick > Ai2InterestsTick
ORDER(0, 20, 'N') // ControllerPrepareTick > Ai2PrepareTick
ORDER(70, 18, 'N') // DelayAnimWorldUpdateTick > Ai2PlayerEntityBridgeTick
ORDER(70, 68, 'N') // DelayAnimWorldUpdateTick > CameraManager
ORDER(70, 89, 'N') // DelayAnimWorldUpdateTick > PrepareSkin
ORDER(70, 90, 'N') // DelayAnimWorldUpdateTick > SceneCull
ORDER(71, 76, 'N') // DelayPostPhysicsCollectComputeResults > MeshSectionBeforeQueryTick
ORDER(71, 77, 'N') // DelayPostPhysicsCollectComputeResults > MeshSectionNearestQueryTick
ORDER(71, 87, 'N') // DelayPostPhysicsCollectComputeResults > PrepareMaterial
ORDER(71, 90, 'N') // DelayPostPhysicsCollectComputeResults > SceneCull
ORDER(71, 78, 'N') // DelayPostPhysicsCollectComputeResults > TrackingExtManagerUpdate
ORDER(71, 44, 'N') // DelayPostPhysicsCollectComputeResults > WindSwingTick
ORDER(65, 64, 'N') // DelayPostPhysicsComputeGather > DelayPostPhysicsComputeFrame
ORDER(1, 65, 'N') // DelayPrepareTick > DelayPostPhysicsComputeGather
ORDER(1, 8, 'N') // DelayPrepareTick > TrackingExtManagerTick
ORDER(1, 42, 'N') // DelayPrepareTick > TricoPhysicsExtTick_GatherScene_PhysicsStart
ORDER(72, 74, 'N') // DelayProxyPostPhysicsTick > DelaySensorPostPhysicsTick
ORDER(74, 1, 'N') // DelaySensorPostPhysicsTick > DelayPrepareTick
ORDER(10, 68, 'N') // DemoManager > CameraManager
ORDER(10, 16, 'N') // DemoManager > WorldVolumes
ORDER(53, 52, 'N') // Event > EnvironmentMgr
ORDER(53, 59, 'N') // Event > RBSnoopTick
ORDER(53, 108, 'N') // Event > SndTickSub
ORDER(2, 86, 'N') // EventBeginFrame > Modifier
ORDER(2, 7, 'N') // EventBeginFrame > ScriptMgr
ORDER(2, 110, 'N') // EventBeginFrame > SoundMgrPre
ORDER(2, 9, 'N') // EventBeginFrame > mission_commands
ORDER(34, 45, 'N') // EventPrePhysics > PhysicsBegin
ORDER(34, 37, 'N') // EventPrePhysics > RBSnoopPreProcess
ORDER(83, 84, 'N') // FlipScreen > FramerateLimitter
ORDER(3, 68, 'N') // Game > CameraManager
ORDER(3, 7, 'N') // Game > ScriptMgr
ORDER(11, 12, 'N') // GameObjectManagerTick > PathManager
ORDER(11, 13, 'N') // GameObjectManagerTick > SmallAnimalNaviPointManager
ORDER(11, 25, 'N') // GameObjectManagerTick > VolumeManager
ORDER(85, 88, 'N') // GatherSceneOnly > PrepareScene
ORDER(85, 90, 'N') // GatherSceneOnly > SceneCull
ORDER(106, 53, 'N') // LuaTick > Event
ORDER(4, 31, 'N') // MenuManagerInstance > AnimationTick
ORDER(4, 106, 'N') // MenuManagerInstance > LuaTick
ORDER(4, 88, 'N') // MenuManagerInstance > PrepareScene
ORDER(4, 14, 'N') // MenuManagerInstance > World
ORDER(4, 15, 'N') // MenuManagerInstance > WorldTransform
ORDER(76, 75, 'N') // MeshSectionBeforeQueryTick > MeshSectionAfterQueryTick
ORDER(77, 72, 'N') // MeshSectionNearestQueryTick > DelayProxyPostPhysicsTick
ORDER(86, 87, 'N') // Modifier > PrepareMaterial
ORDER(86, 88, 'N') // Modifier > PrepareScene
ORDER(5, 3, 'N') // OverlayScreenTick > Game
ORDER(5, 88, 'N') // OverlayScreenTick > PrepareScene
ORDER(98, 97, 'N') // ParticleProc > ParticleColSim
ORDER(98, 99, 'N') // ParticleProc > ParticleSim
ORDER(98, 16, 'N') // ParticleProc > WorldVolumes
ORDER(12, 21, 'N') // PathManager > Ai2Tick
ORDER(12, 31, 'N') // PathManager > AnimationTick
ORDER(45, 104, 'N') // PhysicsBegin > BehindPhysicsScriptTick
ORDER(45, 46, 'N') // PhysicsBegin > PhysicsBeginPhase0
ORDER(46, 49, 'N') // PhysicsBeginPhase0 > PhysicsUpdatePhase0
ORDER(55, 64, 'N') // PhysicsCharacterColliderFeedback > DelayPostPhysicsComputeFrame
ORDER(56, 61, 'N') // PhysicsCharacterPostProc > SensorPostPhysicsTick
ORDER(56, 63, 'N') // PhysicsCharacterPostProc > WaterSamplerTick
ORDER(48, 53, 'N') // PhysicsEndPhase0 > Event
ORDER(48, 108, 'N') // PhysicsEndPhase0 > SndTickSub
ORDER(49, 54, 'N') // PhysicsUpdatePhase0 > PhysicsBatchRaycast
ORDER(49, 48, 'N') // PhysicsUpdatePhase0 > PhysicsEndPhase0
ORDER(66, 64, 'N') // PointTrackerManagerTick > DelayPostPhysicsComputeFrame
ORDER(87, 91, 'N') // PrepareMaterial > SceneDraw
ORDER(88, 81, 'N') // PrepareScene > AreaFxTick
ORDER(88, 104, 'N') // PrepareScene > BehindPhysicsScriptTick
ORDER(88, 106, 'N') // PrepareScene > LuaTick
ORDER(88, 91, 'N') // PrepareScene > SceneDraw
ORDER(88, 93, 'N') // PrepareScene > _SpellSystemTask
ORDER(89, 65, 'N') // PrepareSkin > DelayPostPhysicsComputeGather
ORDER(89, 91, 'N') // PrepareSkin > SceneDraw
ORDER(59, 58, 'N') // RBSnoopTick > RBSnoopPostProcess
ORDER(38, 115, 'N') // RagdollPrePhysics > Resource
ORDER(38, 117, 'N') // RagdollPrePhysics > TricoPhysicsExtBarrier_SceneGraphChangeEnd
ORDER(6, 24, 'N') // RegionTick > SmallAnimalPrepareTick
ORDER(6, 117, 'N') // RegionTick > TricoPhysicsExtBarrier_SceneGraphChangeEnd
ORDER(6, 27, 'N') // RegionTick > mission_commands_break
ORDER(90, 91, 'N') // SceneCull > SceneDraw
ORDER(90, 27, 'N') // SceneCull > mission_commands_break
ORDER(91, 82, 'N') // SceneDraw > ComputeFrame
ORDER(7, 106, 'N') // ScriptMgr > LuaTick
ORDER(7, 88, 'N') // ScriptMgr > PrepareScene
ORDER(7, 15, 'N') // ScriptMgr > WorldTransform
ORDER(40, 61, 'N') // SensorPrePhysicsTick > SensorPostPhysicsTick
ORDER(23, 20, 'N') // SensorPrepareTick > Ai2PrepareTick
ORDER(23, 1, 'N') // SensorPrepareTick > DelayPrepareTick
ORDER(13, 20, 'N') // SmallAnimalNaviPointManager > Ai2PrepareTick
ORDER(13, 31, 'N') // SmallAnimalNaviPointManager > AnimationTick
ORDER(67, 82, 'N') // SmallAnimalPreComputeFrameTick > ComputeFrame
ORDER(110, 104, 'N') // SoundMgrPre > BehindPhysicsScriptTick
ORDER(110, 109, 'N') // SoundMgrPre > SoundMgr
ORDER(8, 64, 'N') // TrackingExtManagerTick > DelayPostPhysicsComputeFrame
ORDER(78, 68, 'N') // TrackingExtManagerUpdate > CameraManager
ORDER(78, 90, 'N') // TrackingExtManagerUpdate > SceneCull
ORDER(78, 44, 'N') // TrackingExtManagerUpdate > WindSwingTick
ORDER(116, 101, 'N') // TricoParticleGather > TricoParticlePrepare
ORDER(100, 103, 'N') // TricoParticleGen > TricoParticleSim
ORDER(101, 91, 'N') // TricoParticlePrepare > SceneDraw
ORDER(102, 100, 'N') // TricoParticleProc > TricoParticleGen
ORDER(102, 101, 'N') // TricoParticleProc > TricoParticlePrepare
ORDER(117, 43, 'N') // TricoPhysicsExtBarrier_SceneGraphChangeEnd > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(117, 111, 'N') // TricoPhysicsExtBarrier_SceneGraphChangeEnd > soundtask
ORDER(80, 89, 'N') // TricoPhysicsExtTick_AnimationPostPhysicsTick > PrepareSkin
ORDER(80, 90, 'N') // TricoPhysicsExtTick_AnimationPostPhysicsTick > SceneCull
ORDER(25, 20, 'N') // VolumeManager > Ai2PrepareTick
ORDER(25, 31, 'N') // VolumeManager > AnimationTick
ORDER(25, 68, 'N') // VolumeManager > CameraManager
ORDER(25, 24, 'N') // VolumeManager > SmallAnimalPrepareTick
ORDER(44, 89, 'N') // WindSwingTick > PrepareSkin
ORDER(44, 90, 'N') // WindSwingTick > SceneCull
ORDER(44, 91, 'N') // WindSwingTick > SceneDraw
ORDER(14, 97, 'N') // World > ParticleColSim
ORDER(14, 99, 'N') // World > ParticleSim
ORDER(15, 10, 'N') // WorldTransform > DemoManager
ORDER(15, 98, 'N') // WorldTransform > ParticleProc
ORDER(15, 12, 'N') // WorldTransform > PathManager
ORDER(15, 13, 'N') // WorldTransform > SmallAnimalNaviPointManager
ORDER(15, 25, 'N') // WorldTransform > VolumeManager
ORDER(16, 6, 'N') // WorldVolumes > RegionTick
ORDER(16, 90, 'N') // WorldVolumes > SceneCull
ORDER(16, 100, 'N') // WorldVolumes > TricoParticleGen
ORDER(16, 101, 'N') // WorldVolumes > TricoParticlePrepare
ORDER(92, 106, 'N') // _GuideSystemTask > LuaTick
ORDER(92, 94, 'N') // _GuideSystemTask > _SubtitleSystemTask
ORDER(93, 92, 'N') // _SpellSystemTask > _GuideSystemTask
ORDER(94, 104, 'N') // _SubtitleSystemTask > BehindPhysicsScriptTick
ORDER(94, 106, 'N') // _SubtitleSystemTask > LuaTick
ORDER(9, 88, 'N') // mission_commands > PrepareScene
ORDER(9, 15, 'N') // mission_commands > WorldTransform
ORDER(27, 43, 'N') // mission_commands_break > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(27, 93, 'N') // mission_commands_break > _SpellSystemTask
ORDER(111, 104, 'N') // soundtask > BehindPhysicsScriptTick
ORDER(111, 93, 'N') // soundtask > _SpellSystemTask
ORDER(31, 32, 'O') // AnimationTick > BirdHeadPostAnimTick
ORDER(31, 45, 'O') // AnimationTick > PhysicsBegin
ORDER(31, 46, 'O') // AnimationTick > PhysicsBeginPhase0
ORDER(31, 37, 'O') // AnimationTick > RBSnoopPreProcess
ORDER(31, 38, 'O') // AnimationTick > RagdollPrePhysics
ORDER(31, 39, 'O') // AnimationTick > RagdollStart
ORDER(31, 43, 'O') // AnimationTick > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(33, 36, 'O') // CharacterAnimationUpdateBonesTask > RBPenetrationSolverPreProcess
ORDER(33, 41, 'O') // CharacterAnimationUpdateBonesTask > TimerExtTick
ORDER(22, 31, 'O') // ControllerTick > AnimationTick
ORDER(69, 70, 'O') // DelayAnimPostPhysicsTick > DelayAnimWorldUpdateTick
ORDER(70, 80, 'O') // DelayAnimWorldUpdateTick > TricoPhysicsExtTick_AnimationPostPhysicsTick
ORDER(70, 44, 'O') // DelayAnimWorldUpdateTick > WindSwingTick
ORDER(72, 73, 'O') // DelayProxyPostPhysicsTick > DelayRagdollPostPhysicsTick
ORDER(73, 69, 'O') // DelayRagdollPostPhysicsTick > DelayAnimPostPhysicsTick
ORDER(55, 56, 'O') // PhysicsCharacterColliderFeedback > PhysicsCharacterPostProc
ORDER(56, 50, 'O') // PhysicsCharacterPostProc > AnimPostPhysics
ORDER(56, 60, 'O') // PhysicsCharacterPostProc > RagdollPostPhysics
ORDER(47, 55, 'O') // PhysicsEnd > PhysicsCharacterColliderFeedback
ORDER(47, 57, 'O') // PhysicsEnd > RBPenetrationSolverPostProcess
ORDER(47, 62, 'O') // PhysicsEnd > TricoPhysicsExtTick_JustAfterPhysicsEnd
ORDER(48, 47, 'O') // PhysicsEndPhase0 > PhysicsEnd
ORDER(37, 45, 'O') // RBSnoopPreProcess > PhysicsBegin
ORDER(60, 50, 'O') // RagdollPostPhysics > AnimPostPhysics
ORDER(38, 45, 'O') // RagdollPrePhysics > PhysicsBegin
ORDER(39, 45, 'O') // RagdollStart > PhysicsBegin
ORDER(39, 46, 'O') // RagdollStart > PhysicsBeginPhase0
ORDER(13, 24, 'O') // SmallAnimalNaviPointManager > SmallAnimalPrepareTick
ORDER(13, 16, 'O') // SmallAnimalNaviPointManager > WorldVolumes
ORDER(24, 31, 'O') // SmallAnimalPrepareTick > AnimationTick
ORDER(42, 45, 'O') // TricoPhysicsExtTick_GatherScene_PhysicsStart > PhysicsBegin
ORDER(43, 45, 'O') // TricoPhysicsExtTick_JustBeforePhysicsStart > PhysicsBegin
ORDER(44, 43, 'O') // WindSwingTick > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(14, 17, 'O') // World > Ai2InterestsTick
ORDER(14, 31, 'O') // World > AnimationTick
ORDER(14, 16, 'O') // World > WorldVolumes
ORDER(15, 23, 'O') // WorldTransform > SensorPrepareTick
ORDER(15, 14, 'O') // WorldTransform > World
ORDER(15, 16, 'O') // WorldTransform > WorldVolumes
ORDER(16, 31, 'O') // WorldVolumes > AnimationTick
ORDER(16, 70, 'O') // WorldVolumes > DelayAnimWorldUpdateTick
ORDER(16, 42, 'O') // WorldVolumes > TricoPhysicsExtTick_GatherScene_PhysicsStart
ORDER(16, 26, 'O') // WorldVolumes > _FurControlManager
ORDER(26, 31, 'O') // _FurControlManager > AnimationTick
ORDER(32, 45, 'X') // BirdHeadPostAnimTick > PhysicsBegin
ORDER(68, 45, 'X') // CameraManager > PhysicsBegin
ORDER(97, 45, 'X') // ParticleColSim > PhysicsBegin
ORDER(13, 45, 'X') // SmallAnimalNaviPointManager > PhysicsBegin
ORDER(24, 45, 'X') // SmallAnimalPrepareTick > PhysicsBegin
ORDER(19, 107, 'W') // Ai2PrepareScriptTick > ScriptMgrGc
ORDER(21, 107, 'W') // Ai2Tick > ScriptMgrGc
ORDER(104, 53, 'W') // BehindPhysicsScriptTick > Event
ORDER(70, 21, 'W') // DelayAnimWorldUpdateTick > Ai2Tick
ORDER(31, 33, 'S') // AnimationTick > CharacterAnimationUpdateBonesTask
ORDER(31, 35, 'S') // AnimationTick > PhysicsCharacterPreProc
ORDER(33, 45, 'S') // CharacterAnimationUpdateBonesTask > PhysicsBegin
ORDER(35, 45, 'S') // PhysicsCharacterPreProc > PhysicsBegin
ORDER(39, 33, 'S') // RagdollStart > CharacterAnimationUpdateBonesTask
ORDER(68, 21, 'C') // CameraManager > Ai2Tick
ORDER(68, 43, 'G') // CameraManager > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(1, 21, 'G') // DelayPrepareTick > Ai2Tick
ORDER(85, 31, 'G') // GatherSceneOnly > AnimationTick
ORDER(90, 43, 'G') // SceneCull > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(7, 107, 'G') // ScriptMgr > ScriptMgrGc
ORDER(107, 17, 'G') // ScriptMgrGc > Ai2InterestsTick
ORDER(107, 53, 'G') // ScriptMgrGc > Event
ORDER(112, 30, 'R') // Ai2DebugDispTick > Ai2PrePhysicsTick
ORDER(17, 95, 'R') // Ai2InterestsTick > CondorMiscColorExtPrepareTick
ORDER(29, 93, 'R') // Ai2PhysicsTick > _SpellSystemTask
ORDER(30, 43, 'R') // Ai2PrePhysicsTick > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(21, 112, 'R') // Ai2Tick > Ai2DebugDispTick
ORDER(50, 118, 'R') // AnimPostPhysics > WorldPostAnim
ORDER(31, 112, 'R') // AnimationTick > Ai2DebugDispTick
ORDER(31, 87, 'R') // AnimationTick > PrepareMaterial
ORDER(31, 89, 'R') // AnimationTick > PrepareSkin
ORDER(32, 112, 'R') // BirdHeadPostAnimTick > Ai2DebugDispTick
ORDER(33, 38, 'R') // CharacterAnimationUpdateBonesTask > RagdollPrePhysics
ORDER(82, 114, 'R') // ComputeFrame > RenderFrame
ORDER(105, 85, 'R') // CondEvalTask > GatherSceneOnly
ORDER(70, 74, 'R') // DelayAnimWorldUpdateTick > DelaySensorPostPhysicsTick
ORDER(71, 79, 'R') // DelayPostPhysicsCollectComputeResults > TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults
ORDER(3, 0, 'R') // Game > ControllerPrepareTick
ORDER(3, 11, 'R') // Game > GameObjectManagerTick
ORDER(3, 15, 'R') // Game > WorldTransform
ORDER(85, 1, 'R') // GatherSceneOnly > DelayPrepareTick
ORDER(75, 72, 'R') // MeshSectionAfterQueryTick > DelayProxyPostPhysicsTick
ORDER(86, 45, 'R') // Modifier > PhysicsBegin
ORDER(12, 50, 'R') // PathManager > AnimPostPhysics
ORDER(12, 28, 'R') // PathManager > navmeshmanager
ORDER(54, 55, 'R') // PhysicsBatchRaycast > PhysicsCharacterColliderFeedback
ORDER(54, 108, 'R') // PhysicsBatchRaycast > SndTickSub
ORDER(54, 62, 'R') // PhysicsBatchRaycast > TricoPhysicsExtTick_JustAfterPhysicsEnd
ORDER(35, 33, 'R') // PhysicsCharacterPreProc > CharacterAnimationUpdateBonesTask
ORDER(35, 66, 'R') // PhysicsCharacterPreProc > PointTrackerManagerTick
ORDER(35, 37, 'R') // PhysicsCharacterPreProc > RBSnoopPreProcess
ORDER(35, 38, 'R') // PhysicsCharacterPreProc > RagdollPrePhysics
ORDER(47, 53, 'R') // PhysicsEnd > Event
ORDER(47, 108, 'R') // PhysicsEnd > SndTickSub
ORDER(36, 45, 'R') // RBPenetrationSolverPreProcess > PhysicsBegin
ORDER(39, 35, 'R') // RagdollStart > PhysicsCharacterPreProc
ORDER(114, 83, 'R') // RenderFrame > FlipScreen
ORDER(90, 88, 'R') // SceneCull > PrepareScene
ORDER(90, 89, 'R') // SceneCull > PrepareSkin
ORDER(91, 52, 'R') // SceneDraw > EnvironmentMgr
ORDER(40, 93, 'R') // SensorPrePhysicsTick > _SpellSystemTask
ORDER(110, 17, 'R') // SoundMgrPre > Ai2InterestsTick
ORDER(103, 116, 'R') // TricoParticleSim > TricoParticleGather
ORDER(79, 68, 'R') // TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults > CameraManager
ORDER(79, 90, 'R') // TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults > SceneCull
ORDER(79, 44, 'R') // TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults > WindSwingTick
ORDER(43, 29, 'R') // TricoPhysicsExtTick_JustBeforePhysicsStart > Ai2PhysicsTick
ORDER(25, 28, 'R') // VolumeManager > navmeshmanager
ORDER(14, 119, 'R') // World > pamanagertask
ORDER(16, 116, 'R') // WorldVolumes > TricoParticleGather
ORDER(119, 31, 'R') // pamanagertask > AnimationTick
ORDER(112, 50, 'L') // Ai2DebugDispTick > AnimPostPhysics
ORDER(112, 45, 'L') // Ai2DebugDispTick > PhysicsBegin
ORDER(112, 46, 'L') // Ai2DebugDispTick > PhysicsBeginPhase0
ORDER(112, 48, 'L') // Ai2DebugDispTick > PhysicsEndPhase0
ORDER(17, 112, 'L') // Ai2InterestsTick > Ai2DebugDispTick
ORDER(17, 33, 'L') // Ai2InterestsTick > CharacterAnimationUpdateBonesTask
ORDER(17, 96, 'L') // Ai2InterestsTick > CondorMiscColorExtTick
ORDER(17, 83, 'L') // Ai2InterestsTick > FlipScreen
ORDER(17, 66, 'L') // Ai2InterestsTick > PointTrackerManagerTick
ORDER(17, 89, 'L') // Ai2InterestsTick > PrepareSkin
ORDER(17, 114, 'L') // Ai2InterestsTick > RenderFrame
ORDER(17, 91, 'L') // Ai2InterestsTick > SceneDraw
ORDER(17, 41, 'L') // Ai2InterestsTick > TimerExtTick
ORDER(20, 51, 'L') // Ai2PrepareTick > CameraManagerAfterAnimeTick
ORDER(20, 33, 'L') // Ai2PrepareTick > CharacterAnimationUpdateBonesTask
ORDER(20, 106, 'L') // Ai2PrepareTick > LuaTick
ORDER(20, 89, 'L') // Ai2PrepareTick > PrepareSkin
ORDER(20, 114, 'L') // Ai2PrepareTick > RenderFrame
ORDER(20, 91, 'L') // Ai2PrepareTick > SceneDraw
ORDER(20, 41, 'L') // Ai2PrepareTick > TimerExtTick
ORDER(21, 92, 'L') // Ai2Tick > _GuideSystemTask
ORDER(21, 93, 'L') // Ai2Tick > _SpellSystemTask
ORDER(31, 29, 'L') // AnimationTick > Ai2PhysicsTick
ORDER(31, 51, 'L') // AnimationTick > CameraManagerAfterAnimeTick
ORDER(31, 83, 'L') // AnimationTick > FlipScreen
ORDER(31, 106, 'L') // AnimationTick > LuaTick
ORDER(31, 114, 'L') // AnimationTick > RenderFrame
ORDER(31, 41, 'L') // AnimationTick > TimerExtTick
ORDER(104, 108, 'L') // BehindPhysicsScriptTick > SndTickSub
ORDER(32, 30, 'L') // BirdHeadPostAnimTick > Ai2PrePhysicsTick
ORDER(32, 34, 'L') // BirdHeadPostAnimTick > EventPrePhysics
ORDER(68, 92, 'L') // CameraManager > _GuideSystemTask
ORDER(51, 53, 'L') // CameraManagerAfterAnimeTick > Event
ORDER(51, 106, 'L') // CameraManagerAfterAnimeTick > LuaTick
ORDER(33, 52, 'L') // CharacterAnimationUpdateBonesTask > EnvironmentMgr
ORDER(33, 53, 'L') // CharacterAnimationUpdateBonesTask > Event
ORDER(33, 106, 'L') // CharacterAnimationUpdateBonesTask > LuaTick
ORDER(33, 54, 'L') // CharacterAnimationUpdateBonesTask > PhysicsBatchRaycast
ORDER(33, 46, 'L') // CharacterAnimationUpdateBonesTask > PhysicsBeginPhase0
ORDER(33, 56, 'L') // CharacterAnimationUpdateBonesTask > PhysicsCharacterPostProc
ORDER(33, 47, 'L') // CharacterAnimationUpdateBonesTask > PhysicsEnd
ORDER(33, 48, 'L') // CharacterAnimationUpdateBonesTask > PhysicsEndPhase0
ORDER(33, 49, 'L') // CharacterAnimationUpdateBonesTask > PhysicsUpdatePhase0
ORDER(33, 58, 'L') // CharacterAnimationUpdateBonesTask > RBSnoopPostProcess
ORDER(33, 59, 'L') // CharacterAnimationUpdateBonesTask > RBSnoopTick
ORDER(33, 115, 'L') // CharacterAnimationUpdateBonesTask > Resource
ORDER(33, 108, 'L') // CharacterAnimationUpdateBonesTask > SndTickSub
ORDER(33, 62, 'L') // CharacterAnimationUpdateBonesTask > TricoPhysicsExtTick_JustAfterPhysicsEnd
ORDER(33, 43, 'L') // CharacterAnimationUpdateBonesTask > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(33, 63, 'L') // CharacterAnimationUpdateBonesTask > WaterSamplerTick
ORDER(33, 92, 'L') // CharacterAnimationUpdateBonesTask > _GuideSystemTask
ORDER(33, 93, 'L') // CharacterAnimationUpdateBonesTask > _SpellSystemTask
ORDER(105, 50, 'L') // CondEvalTask > AnimPostPhysics
ORDER(105, 31, 'L') // CondEvalTask > AnimationTick
ORDER(105, 45, 'L') // CondEvalTask > PhysicsBegin
ORDER(105, 46, 'L') // CondEvalTask > PhysicsBeginPhase0
ORDER(105, 55, 'L') // CondEvalTask > PhysicsCharacterColliderFeedback
ORDER(105, 56, 'L') // CondEvalTask > PhysicsCharacterPostProc
ORDER(105, 48, 'L') // CondEvalTask > PhysicsEndPhase0
ORDER(105, 90, 'L') // CondEvalTask > SceneCull
ORDER(0, 33, 'L') // ControllerPrepareTick > CharacterAnimationUpdateBonesTask
ORDER(0, 91, 'L') // ControllerPrepareTick > SceneDraw
ORDER(22, 29, 'L') // ControllerTick > Ai2PhysicsTick
ORDER(22, 51, 'L') // ControllerTick > CameraManagerAfterAnimeTick
ORDER(22, 33, 'L') // ControllerTick > CharacterAnimationUpdateBonesTask
ORDER(22, 83, 'L') // ControllerTick > FlipScreen
ORDER(22, 106, 'L') // ControllerTick > LuaTick
ORDER(22, 35, 'L') // ControllerTick > PhysicsCharacterPreProc
ORDER(22, 89, 'L') // ControllerTick > PrepareSkin
ORDER(22, 114, 'L') // ControllerTick > RenderFrame
ORDER(22, 91, 'L') // ControllerTick > SceneDraw
ORDER(69, 81, 'L') // DelayAnimPostPhysicsTick > AreaFxTick
ORDER(69, 1, 'L') // DelayAnimPostPhysicsTick > DelayPrepareTick
ORDER(69, 106, 'L') // DelayAnimPostPhysicsTick > LuaTick
ORDER(69, 88, 'L') // DelayAnimPostPhysicsTick > PrepareScene
ORDER(69, 92, 'L') // DelayAnimPostPhysicsTick > _GuideSystemTask
ORDER(69, 93, 'L') // DelayAnimPostPhysicsTick > _SpellSystemTask
ORDER(70, 106, 'L') // DelayAnimWorldUpdateTick > LuaTick
ORDER(70, 92, 'L') // DelayAnimWorldUpdateTick > _GuideSystemTask
ORDER(71, 81, 'L') // DelayPostPhysicsCollectComputeResults > AreaFxTick
ORDER(71, 106, 'L') // DelayPostPhysicsCollectComputeResults > LuaTick
ORDER(71, 88, 'L') // DelayPostPhysicsCollectComputeResults > PrepareScene
ORDER(71, 114, 'L') // DelayPostPhysicsCollectComputeResults > RenderFrame
ORDER(71, 92, 'L') // DelayPostPhysicsCollectComputeResults > _GuideSystemTask
ORDER(71, 93, 'L') // DelayPostPhysicsCollectComputeResults > _SpellSystemTask
ORDER(1, 92, 'L') // DelayPrepareTick > _GuideSystemTask
ORDER(10, 1, 'L') // DemoManager > DelayPrepareTick
ORDER(3, 33, 'L') // Game > CharacterAnimationUpdateBonesTask
ORDER(11, 33, 'L') // GameObjectManagerTick > CharacterAnimationUpdateBonesTask
ORDER(11, 1, 'L') // GameObjectManagerTick > DelayPrepareTick
ORDER(11, 41, 'L') // GameObjectManagerTick > TimerExtTick
ORDER(85, 29, 'L') // GatherSceneOnly > Ai2PhysicsTick
ORDER(85, 21, 'L') // GatherSceneOnly > Ai2Tick
ORDER(85, 51, 'L') // GatherSceneOnly > CameraManagerAfterAnimeTick
ORDER(85, 113, 'L') // GatherSceneOnly > CharacterAnimationDebugDispTask
ORDER(85, 33, 'L') // GatherSceneOnly > CharacterAnimationUpdateBonesTask
ORDER(85, 87, 'L') // GatherSceneOnly > PrepareMaterial
ORDER(85, 89, 'L') // GatherSceneOnly > PrepareSkin
ORDER(85, 28, 'L') // GatherSceneOnly > navmeshmanager
ORDER(4, 33, 'L') // MenuManagerInstance > CharacterAnimationUpdateBonesTask
ORDER(75, 45, 'L') // MeshSectionAfterQueryTick > PhysicsBegin
ORDER(75, 90, 'L') // MeshSectionAfterQueryTick > SceneCull
ORDER(76, 21, 'L') // MeshSectionBeforeQueryTick > Ai2Tick
ORDER(76, 45, 'L') // MeshSectionBeforeQueryTick > PhysicsBegin
ORDER(76, 56, 'L') // MeshSectionBeforeQueryTick > PhysicsCharacterPostProc
ORDER(76, 48, 'L') // MeshSectionBeforeQueryTick > PhysicsEndPhase0
ORDER(77, 112, 'L') // MeshSectionNearestQueryTick > Ai2DebugDispTick
ORDER(77, 106, 'L') // MeshSectionNearestQueryTick > LuaTick
ORDER(77, 88, 'L') // MeshSectionNearestQueryTick > PrepareScene
ORDER(77, 114, 'L') // MeshSectionNearestQueryTick > RenderFrame
ORDER(77, 92, 'L') // MeshSectionNearestQueryTick > _GuideSystemTask
ORDER(77, 93, 'L') // MeshSectionNearestQueryTick > _SpellSystemTask
ORDER(86, 50, 'L') // Modifier > AnimPostPhysics
ORDER(86, 65, 'L') // Modifier > DelayPostPhysicsComputeGather
ORDER(86, 53, 'L') // Modifier > Event
ORDER(86, 106, 'L') // Modifier > LuaTick
ORDER(86, 54, 'L') // Modifier > PhysicsBatchRaycast
ORDER(86, 46, 'L') // Modifier > PhysicsBeginPhase0
ORDER(86, 55, 'L') // Modifier > PhysicsCharacterColliderFeedback
ORDER(86, 56, 'L') // Modifier > PhysicsCharacterPostProc
ORDER(86, 48, 'L') // Modifier > PhysicsEndPhase0
ORDER(86, 49, 'L') // Modifier > PhysicsUpdatePhase0
ORDER(86, 108, 'L') // Modifier > SndTickSub
ORDER(86, 63, 'L') // Modifier > WaterSamplerTick
ORDER(54, 50, 'L') // PhysicsBatchRaycast > AnimPostPhysics
ORDER(54, 64, 'L') // PhysicsBatchRaycast > DelayPostPhysicsComputeFrame
ORDER(54, 56, 'L') // PhysicsBatchRaycast > PhysicsCharacterPostProc
ORDER(45, 106, 'L') // PhysicsBegin > LuaTick
ORDER(35, 50, 'L') // PhysicsCharacterPreProc > AnimPostPhysics
ORDER(35, 46, 'L') // PhysicsCharacterPreProc > PhysicsBeginPhase0
ORDER(35, 56, 'L') // PhysicsCharacterPreProc > PhysicsCharacterPostProc
ORDER(35, 47, 'L') // PhysicsCharacterPreProc > PhysicsEnd
ORDER(35, 48, 'L') // PhysicsCharacterPreProc > PhysicsEndPhase0
ORDER(88, 53, 'L') // PrepareScene > Event
ORDER(88, 108, 'L') // PrepareScene > SndTickSub
ORDER(90, 29, 'L') // SceneCull > Ai2PhysicsTick
ORDER(90, 81, 'L') // SceneCull > AreaFxTick
ORDER(90, 83, 'L') // SceneCull > FlipScreen
ORDER(90, 106, 'L') // SceneCull > LuaTick
ORDER(90, 114, 'L') // SceneCull > RenderFrame
ORDER(90, 92, 'L') // SceneCull > _GuideSystemTask
ORDER(90, 93, 'L') // SceneCull > _SpellSystemTask
ORDER(7, 33, 'L') // ScriptMgr > CharacterAnimationUpdateBonesTask
ORDER(107, 33, 'L') // ScriptMgrGc > CharacterAnimationUpdateBonesTask
ORDER(40, 52, 'L') // SensorPrePhysicsTick > EnvironmentMgr
ORDER(40, 58, 'L') // SensorPrePhysicsTick > RBSnoopPostProcess
ORDER(23, 51, 'L') // SensorPrepareTick > CameraManagerAfterAnimeTick
ORDER(23, 33, 'L') // SensorPrepareTick > CharacterAnimationUpdateBonesTask
ORDER(23, 106, 'L') // SensorPrepareTick > LuaTick
ORDER(23, 89, 'L') // SensorPrepareTick > PrepareSkin
ORDER(23, 91, 'L') // SensorPrepareTick > SceneDraw
ORDER(13, 33, 'L') // SmallAnimalNaviPointManager > CharacterAnimationUpdateBonesTask
ORDER(13, 1, 'L') // SmallAnimalNaviPointManager > DelayPrepareTick
ORDER(13, 106, 'L') // SmallAnimalNaviPointManager > LuaTick
ORDER(13, 88, 'L') // SmallAnimalNaviPointManager > PrepareScene
ORDER(24, 29, 'L') // SmallAnimalPrepareTick > Ai2PhysicsTick
ORDER(24, 51, 'L') // SmallAnimalPrepareTick > CameraManagerAfterAnimeTick
ORDER(24, 113, 'L') // SmallAnimalPrepareTick > CharacterAnimationDebugDispTask
ORDER(24, 33, 'L') // SmallAnimalPrepareTick > CharacterAnimationUpdateBonesTask
ORDER(24, 106, 'L') // SmallAnimalPrepareTick > LuaTick
ORDER(24, 87, 'L') // SmallAnimalPrepareTick > PrepareMaterial
ORDER(110, 20, 'L') // SoundMgrPre > Ai2PrepareTick
ORDER(110, 21, 'L') // SoundMgrPre > Ai2Tick
ORDER(110, 50, 'L') // SoundMgrPre > AnimPostPhysics
ORDER(110, 31, 'L') // SoundMgrPre > AnimationTick
ORDER(110, 51, 'L') // SoundMgrPre > CameraManagerAfterAnimeTick
ORDER(110, 33, 'L') // SoundMgrPre > CharacterAnimationUpdateBonesTask
ORDER(110, 65, 'L') // SoundMgrPre > DelayPostPhysicsComputeGather
ORDER(110, 53, 'L') // SoundMgrPre > Event
ORDER(110, 106, 'L') // SoundMgrPre > LuaTick
ORDER(110, 45, 'L') // SoundMgrPre > PhysicsBegin
ORDER(110, 46, 'L') // SoundMgrPre > PhysicsBeginPhase0
ORDER(110, 55, 'L') // SoundMgrPre > PhysicsCharacterColliderFeedback
ORDER(110, 48, 'L') // SoundMgrPre > PhysicsEndPhase0
ORDER(110, 49, 'L') // SoundMgrPre > PhysicsUpdatePhase0
ORDER(110, 89, 'L') // SoundMgrPre > PrepareSkin
ORDER(110, 38, 'L') // SoundMgrPre > RagdollPrePhysics
ORDER(110, 91, 'L') // SoundMgrPre > SceneDraw
ORDER(110, 67, 'L') // SoundMgrPre > SmallAnimalPreComputeFrameTick
ORDER(110, 108, 'L') // SoundMgrPre > SndTickSub
ORDER(110, 62, 'L') // SoundMgrPre > TricoPhysicsExtTick_JustAfterPhysicsEnd
ORDER(110, 43, 'L') // SoundMgrPre > TricoPhysicsExtTick_JustBeforePhysicsStart
ORDER(110, 63, 'L') // SoundMgrPre > WaterSamplerTick
ORDER(110, 92, 'L') // SoundMgrPre > _GuideSystemTask
ORDER(110, 28, 'L') // SoundMgrPre > navmeshmanager
ORDER(110, 111, 'L') // SoundMgrPre > soundtask
ORDER(100, 64, 'L') // TricoParticleGen > DelayPostPhysicsComputeFrame
ORDER(100, 52, 'L') // TricoParticleGen > EnvironmentMgr
ORDER(100, 84, 'L') // TricoParticleGen > FramerateLimitter
ORDER(100, 114, 'L') // TricoParticleGen > RenderFrame
ORDER(100, 91, 'L') // TricoParticleGen > SceneDraw
ORDER(103, 64, 'L') // TricoParticleSim > DelayPostPhysicsComputeFrame
ORDER(103, 52, 'L') // TricoParticleSim > EnvironmentMgr
ORDER(103, 83, 'L') // TricoParticleSim > FlipScreen
ORDER(103, 84, 'L') // TricoParticleSim > FramerateLimitter
ORDER(103, 114, 'L') // TricoParticleSim > RenderFrame
ORDER(103, 91, 'L') // TricoParticleSim > SceneDraw
ORDER(79, 50, 'L') // TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults > AnimPostPhysics
ORDER(79, 45, 'L') // TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults > PhysicsBegin
ORDER(79, 46, 'L') // TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults > PhysicsBeginPhase0
ORDER(79, 56, 'L') // TricoPhysicsExtTick_AfterDelayPostPhysicsCollectComputeResults > PhysicsCharacterPostProc
ORDER(80, 106, 'L') // TricoPhysicsExtTick_AnimationPostPhysicsTick > LuaTick
ORDER(43, 92, 'L') // TricoPhysicsExtTick_JustBeforePhysicsStart > _GuideSystemTask
ORDER(25, 112, 'L') // VolumeManager > Ai2DebugDispTick
ORDER(25, 33, 'L') // VolumeManager > CharacterAnimationUpdateBonesTask
ORDER(25, 106, 'L') // VolumeManager > LuaTick
ORDER(25, 88, 'L') // VolumeManager > PrepareScene
ORDER(25, 89, 'L') // VolumeManager > PrepareSkin
ORDER(25, 114, 'L') // VolumeManager > RenderFrame
ORDER(44, 106, 'L') // WindSwingTick > LuaTick
ORDER(14, 81, 'L') // World > AreaFxTick
ORDER(14, 113, 'L') // World > CharacterAnimationDebugDispTask
ORDER(14, 33, 'L') // World > CharacterAnimationUpdateBonesTask
ORDER(14, 1, 'L') // World > DelayPrepareTick
ORDER(14, 106, 'L') // World > LuaTick
ORDER(14, 35, 'L') // World > PhysicsCharacterPreProc
ORDER(14, 87, 'L') // World > PrepareMaterial
ORDER(14, 88, 'L') // World > PrepareScene
ORDER(14, 114, 'L') // World > RenderFrame
ORDER(15, 112, 'L') // WorldTransform > Ai2DebugDispTick
ORDER(15, 81, 'L') // WorldTransform > AreaFxTick
ORDER(15, 113, 'L') // WorldTransform > CharacterAnimationDebugDispTask
ORDER(15, 33, 'L') // WorldTransform > CharacterAnimationUpdateBonesTask
ORDER(15, 95, 'L') // WorldTransform > CondorMiscColorExtPrepareTick
ORDER(15, 96, 'L') // WorldTransform > CondorMiscColorExtTick
ORDER(15, 74, 'L') // WorldTransform > DelaySensorPostPhysicsTick
ORDER(15, 83, 'L') // WorldTransform > FlipScreen
ORDER(15, 106, 'L') // WorldTransform > LuaTick
ORDER(15, 35, 'L') // WorldTransform > PhysicsCharacterPreProc
ORDER(15, 66, 'L') // WorldTransform > PointTrackerManagerTick
ORDER(15, 87, 'L') // WorldTransform > PrepareMaterial
ORDER(15, 88, 'L') // WorldTransform > PrepareScene
ORDER(15, 36, 'L') // WorldTransform > RBPenetrationSolverPreProcess
ORDER(15, 114, 'L') // WorldTransform > RenderFrame
ORDER(15, 41, 'L') // WorldTransform > TimerExtTick
ORDER(15, 119, 'L') // WorldTransform > pamanagertask
ORDER(16, 81, 'L') // WorldVolumes > AreaFxTick
ORDER(16, 33, 'L') // WorldVolumes > CharacterAnimationUpdateBonesTask
ORDER(16, 1, 'L') // WorldVolumes > DelayPrepareTick
ORDER(16, 106, 'L') // WorldVolumes > LuaTick
ORDER(16, 35, 'L') // WorldVolumes > PhysicsCharacterPreProc
ORDER(16, 87, 'L') // WorldVolumes > PrepareMaterial
ORDER(16, 88, 'L') // WorldVolumes > PrepareScene
ORDER(16, 114, 'L') // WorldVolumes > RenderFrame
ORDER(16, 41, 'L') // WorldVolumes > TimerExtTick
ORDER(26, 113, 'L') // _FurControlManager > CharacterAnimationDebugDispTask
ORDER(26, 33, 'L') // _FurControlManager > CharacterAnimationUpdateBonesTask
ORDER(26, 106, 'L') // _FurControlManager > LuaTick
ORDER(26, 89, 'L') // _FurControlManager > PrepareSkin
ORDER(26, 91, 'L') // _FurControlManager > SceneDraw
ORDER(9, 81, 'L') // mission_commands > AreaFxTick
ORDER(9, 33, 'L') // mission_commands > CharacterAnimationUpdateBonesTask
ORDER(9, 106, 'L') // mission_commands > LuaTick
ORDER(27, 106, 'L') // mission_commands_break > LuaTick
ORDER(27, 92, 'L') // mission_commands_break > _GuideSystemTask
ORDER(119, 50, 'L') // pamanagertask > AnimPostPhysics
ORDER(119, 48, 'L') // pamanagertask > PhysicsEndPhase0
ORDER(111, 53, 'L') // soundtask > Event
