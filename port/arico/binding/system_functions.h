// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the tables of virtual functions of the objects the game system code steps. Known only from which function our own code in
// port/arico/systems calls for what. The offset of a field is the slot: Vcall(object, offsetof(TaskFunctions, run)).

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// of a SceneNode
struct SceneNodeFunctions {
    u8 unused_000[0x28];
    u64 attach; ///< (node, child): a node or a component becomes its child; under the world's write lock
    u8 unused_030[0x8];
    u64 placement_changed; ///< (node): what follows from its placement is made new
};
static_assert(offsetof(SceneNodeFunctions, attach) == 0x28);
static_assert(offsetof(SceneNodeFunctions, placement_changed) == 0x38);

/// of a task the frame's task list runs
struct TaskFunctions {
    u8 unused_000[0x28];
    u64 run; ///< (task)
};
static_assert(offsetof(TaskFunctions, run) == 0x28);

/// of the pool that runs jobs
struct JobPoolFunctions {
    u8 unused_000[0x70];
    u64 submit; ///< (pool, job)
};
static_assert(offsetof(JobPoolFunctions, submit) == 0x70);

/// of an AiEntity
struct AiEntityFunctions {
    u8 unused_000[0x50];
    u64 prepare; ///< (entity, step): float step
    u8 unused_058[0x8];
    u64 probe; ///< (entity, step): float step
    u64 physics_step; ///< (entity, step): float step
    u8 unused_070[0x28];
    u64 update; ///< (entity, step): float step
    u64 update_character; ///< (entity, step): float step
};
static_assert(offsetof(AiEntityFunctions, prepare) == 0x50);
static_assert(offsetof(AiEntityFunctions, probe) == 0x60);
static_assert(offsetof(AiEntityFunctions, physics_step) == 0x68);
static_assert(offsetof(AiEntityFunctions, update) == 0x98);
static_assert(offsetof(AiEntityFunctions, update_character) == 0xa0);

/// of an entry of the ControllerSet
struct ControllerFunctions {
    u8 unused_000[0x50];
    u64 prepare; ///< (controller)
};
static_assert(offsetof(ControllerFunctions, prepare) == 0x50);

/// of a controller of the CameraManager
struct CameraControllerFunctions {
    u8 unused_000[0x38];
    u64 use_camera; ///< (controller, game camera)
    u8 unused_040[0x20];
    u64 paused_step; ///< (controller): in place of its step while time stands still
};
static_assert(offsetof(CameraControllerFunctions, use_camera) == 0x38);
static_assert(offsetof(CameraControllerFunctions, paused_step) == 0x60);

/// of a NodeTask
struct NodeTaskFunctions {
    u8 unused_000[0x30];
    u64 has_work; ///< (task): 0 = nothing to do this frame
    u64 run; ///< (task)
    u64 run_shown; ///< (task): after run, when it has a shown object
};
static_assert(offsetof(NodeTaskFunctions, has_work) == 0x30);
static_assert(offsetof(NodeTaskFunctions, run) == 0x38);
static_assert(offsetof(NodeTaskFunctions, run_shown) == 0x40);

/// of a Sensor; each (sensor, step), float step
struct SensorFunctions {
    u8 unused_000[0x50];
    u64 prepare;
    u64 step;
    u64 after_step;
};
static_assert(offsetof(SensorFunctions, prepare) == 0x50);
static_assert(offsetof(SensorFunctions, step) == 0x58);
static_assert(offsetof(SensorFunctions, after_step) == 0x60);

/// of a body of water
struct WaterBodyFunctions {
    u8 unused_000[0x48];
    u64 sample; ///< (body, draw list, frame time)
};
static_assert(offsetof(WaterBodyFunctions, sample) == 0x48);

/// of the game's file system
struct FileSystemFunctions {
    u8 unused_000[0x60];
    u64 find; ///< (files, path): 0 = nothing there
    u8 unused_068[0x38];
    u64 list_folder; ///< (files, path, 0, list, 0)
    u8 unused_0a8[0x40];
    u64 chunk_places_changed; ///< (files)
};
static_assert(offsetof(FileSystemFunctions, find) == 0x60);
static_assert(offsetof(FileSystemFunctions, list_folder) == 0xa0);
static_assert(offsetof(FileSystemFunctions, chunk_places_changed) == 0xe8);

/// of the GameApp
struct AppFunctions {
    u8 unused_000[0x20];
    u64 loading_changed; ///< (app, 1 = done, 0 = started)
    u8 unused_028[0x40];
    u64 start_fade; ///< (app, kind, fades out, step)
    u64 allocate_space; ///< (app, bytes): the memory of a heap, 0 = none
    u8 unused_078[0x8];
    u64 end_frame; ///< (app)
    u64 start; ///< (app), when its arguments are read: 0 = the game cannot run
    u64 shut_down; ///< (app)
    u8 unused_098[0x8];
    u64 before_config; ///< (app), when its log is made and before its settings are read: 0 = the game cannot run
    u8 unused_0a8[0x10];
    u64 draw_frame; ///< (app)
    u64 update_frame; ///< (app)
};
static_assert(offsetof(AppFunctions, loading_changed) == 0x20);
static_assert(offsetof(AppFunctions, start_fade) == 0x68);
static_assert(offsetof(AppFunctions, allocate_space) == 0x70);
static_assert(offsetof(AppFunctions, end_frame) == 0x80);
static_assert(offsetof(AppFunctions, start) == 0x88);
static_assert(offsetof(AppFunctions, shut_down) == 0x90);
static_assert(offsetof(AppFunctions, before_config) == 0xa0);
static_assert(offsetof(AppFunctions, draw_frame) == 0xb8);
static_assert(offsetof(AppFunctions, update_frame) == 0xc0);

/// of the PhysicsManager
struct PhysicsManagerFunctions {
    u8 unused_000[0x50];
    u64 begin_step; ///< (manager)
    u64 step; ///< (manager, StepInfo)
    u64 update; ///< (manager, StepInfo)
    u64 collect_step; ///< (manager, StepInfo)
    u8 unused_070[0x8];
    u64 end_step; ///< (manager)
    u64 cast; ///< (manager, query): a ray or a shape through the world
    u8 unused_088[0x8];
    u64 find_bodies; ///< (manager, query)
    u64 ask_body_triangles; ///< (manager, question): the triangles of one thing in a box
    u8 unused_0a0[0xb0];
    u64 before_flush; ///< (manager)
    u64 after_flush; ///< (manager)
};
static_assert(offsetof(PhysicsManagerFunctions, begin_step) == 0x50);
static_assert(offsetof(PhysicsManagerFunctions, step) == 0x58);
static_assert(offsetof(PhysicsManagerFunctions, update) == 0x60);
static_assert(offsetof(PhysicsManagerFunctions, collect_step) == 0x68);
static_assert(offsetof(PhysicsManagerFunctions, end_step) == 0x78);
static_assert(offsetof(PhysicsManagerFunctions, cast) == 0x80);
static_assert(offsetof(PhysicsManagerFunctions, find_bodies) == 0x90);
static_assert(offsetof(PhysicsManagerFunctions, ask_body_triangles) == 0x98);
static_assert(offsetof(PhysicsManagerFunctions, before_flush) == 0x150);
static_assert(offsetof(PhysicsManagerFunctions, after_flush) == 0x158);

/// of an object the PhysicsManager tells of its step
struct SteppedBodyFunctions {
    u8 unused_000[0x30];
    u64 step_begins; ///< (object, address of the StepInfo's address): the first round at a step's begin
    u64 step_begins_second; ///< (object, StepInfo): the second round
    u64 step_told; ///< (object, StepInfo)
};
static_assert(offsetof(SteppedBodyFunctions, step_begins) == 0x30);
static_assert(offsetof(SteppedBodyFunctions, step_begins_second) == 0x38);
static_assert(offsetof(SteppedBodyFunctions, step_told) == 0x40);

/// of a PhysicsCharacter
struct PhysicsCharacterFunctions {
    u8 unused_000[0x48];
    u64 after_animation; ///< (character)
    u8 unused_050[0x8];
    u64 step; ///< (character, step): float step
    u64 after_step; ///< (character, step): float step
};
static_assert(offsetof(PhysicsCharacterFunctions, after_animation) == 0x48);
static_assert(offsetof(PhysicsCharacterFunctions, step) == 0x58);
static_assert(offsetof(PhysicsCharacterFunctions, after_step) == 0x60);

/// of a Ragdoll; each (ragdoll, owner, step), float step
struct RagdollFunctions {
    u8 unused_000[0x48];
    u64 update;
    u64 before_step;
    u64 after_step;
};
static_assert(offsetof(RagdollFunctions, update) == 0x48);
static_assert(offsetof(RagdollFunctions, before_step) == 0x50);
static_assert(offsetof(RagdollFunctions, after_step) == 0x58);

/// of the maker of the physics worlds and of what lives in them
struct WorldMakerFunctions {
    u8 unused_000[0x20];
    u64 remove_roster_six_shape; ///< (maker, shape)
    u8 unused_028[0x28];
    u64 remove_roster_seven_shape; ///< (maker, shape)
    u8 unused_058[0x10];
    u64 remove_roster_eight_shape; ///< (maker, shape)
    u8 unused_070[0x8];
    u64 make_world; ///< (maker, source, 0): the world
    u64 remove; ///< (maker, a world or a character's shape)
};
static_assert(offsetof(WorldMakerFunctions, remove_roster_six_shape) == 0x20);
static_assert(offsetof(WorldMakerFunctions, remove_roster_seven_shape) == 0x50);
static_assert(offsetof(WorldMakerFunctions, remove_roster_eight_shape) == 0x68);
static_assert(offsetof(WorldMakerFunctions, make_world) == 0x78);
static_assert(offsetof(WorldMakerFunctions, remove) == 0x80);

/// of the game's graphics object
struct GraphicsFunctions {
    u8 unused_000[0x18];
    u64 compute_work; ///< (graphics, view, 1): the frame's compute work told
};
static_assert(offsetof(GraphicsFunctions, compute_work) == 0x18);

/// of a PhysicsExtension
struct PhysicsExtensionFunctions {
    u8 unused_000[0x50];
    u64 step; ///< (extension, step): float step
};
static_assert(offsetof(PhysicsExtensionFunctions, step) == 0x50);

/// of a proxy in the DelayedTasks
struct DelayedProxyFunctions {
    u8 unused_000[0x68];
    u64 step; ///< (proxy, step): float step
};
static_assert(offsetof(DelayedProxyFunctions, step) == 0x68);

/// of the table with the names of the shape kinds
struct KindTableFunctions {
    u8 unused_000[0x28];
    u64 name_of; ///< (table, kind, text when it has none): the text
};
static_assert(offsetof(KindTableFunctions, name_of) == 0x28);

/// of an object in the step set or the synced set of a TricoPhysics
struct StepEntryFunctions {
    u8 unused_000[0x48];
    u64 step; ///< (object)
    u64 sync; ///< (object)
};
static_assert(offsetof(StepEntryFunctions, step) == 0x48);
static_assert(offsetof(StepEntryFunctions, sync) == 0x50);

/// of what a DebugHook tells
struct DebugTargetFunctions {
    u8 unused_000[0x18];
    u64 told; ///< (target, hook)
};
static_assert(offsetof(DebugTargetFunctions, told) == 0x18);

/// of the SoundManager
struct SoundManagerFunctions {
    u8 unused_000[0x20];
    u64 before_tick; ///< (manager)
    u64 tick; ///< (manager)
    u8 unused_030[0x28];
    u64 set_mode; ///< (manager, mode)
    u64 mode; ///< (manager): the mode
    u8 unused_068[0x8];
    u64 runs_backwards; ///< (manager): not 0 = the fast fade goes down
    u8 unused_078[0x28];
    u64 set_tail_hits; ///< (manager, count): how many rays of the room test hit
    u8 unused_0a8[0x8];
    u64 set_tail_distance; ///< (manager, mean): float mean, of those hits
    u8 unused_0b8[0x40];
    u64 state_word; ///< (manager): the word a SoundState keeps as manager_word
};
static_assert(offsetof(SoundManagerFunctions, before_tick) == 0x20);
static_assert(offsetof(SoundManagerFunctions, tick) == 0x28);
static_assert(offsetof(SoundManagerFunctions, set_mode) == 0x58);
static_assert(offsetof(SoundManagerFunctions, mode) == 0x60);
static_assert(offsetof(SoundManagerFunctions, runs_backwards) == 0x70);
static_assert(offsetof(SoundManagerFunctions, set_tail_hits) == 0xa0);
static_assert(offsetof(SoundManagerFunctions, set_tail_distance) == 0xb0);
static_assert(offsetof(SoundManagerFunctions, state_word) == 0xf8);

/// of a HeardObject
struct HeardObjectFunctions {
    u8 unused_000[0x150];
    u64 loudness; ///< (object): float
};
static_assert(offsetof(HeardObjectFunctions, loudness) == 0x150);

/// of a SoundTicker
struct SoundTickerFunctions {
    u8 unused_000[0x48];
    u64 tick; ///< (ticker, step): float step
};
static_assert(offsetof(SoundTickerFunctions, tick) == 0x48);

/// of a PooledObject
struct PooledObjectFunctions {
    u8 unused_000[0x50];
    u64 tick; ///< (object, step): float step
    u64 debug_draw; ///< (object)
};
static_assert(offsetof(PooledObjectFunctions, tick) == 0x50);
static_assert(offsetof(PooledObjectFunctions, debug_draw) == 0x58);

/// of a PooledSound
struct PooledSoundFunctions {
    u8 unused_000[0x48];
    u64 tick; ///< (sound, step): float step
    u64 debug_draw; ///< (sound)
};
static_assert(offsetof(PooledSoundFunctions, tick) == 0x48);
static_assert(offsetof(PooledSoundFunctions, debug_draw) == 0x50);

/// of a PooledTicker
struct PooledTickerFunctions {
    u8 unused_000[0x28];
    u64 tick; ///< (ticker, step): float step
    u64 debug_draw; ///< (ticker)
};
static_assert(offsetof(PooledTickerFunctions, tick) == 0x28);
static_assert(offsetof(PooledTickerFunctions, debug_draw) == 0x30);

/// of a component in the SoundTask's debug list
struct DebugDrawnFunctions {
    u8 unused_000[0x50];
    u64 debug_draw; ///< (component)
};
static_assert(offsetof(DebugDrawnFunctions, debug_draw) == 0x50);

/// of a volume in the world
struct VolumeFunctions {
    u8 unused_000[0x50];
    u64 step; ///< (volume, step): float step
    u8 unused_058[0x10];
    u64 blend; ///< (volume, to, float weight's place): its look goes to an object
    u8 unused_070[0x8];
    u64 target_name; ///< (volume): the place of the name of the object it is for
    u8 unused_080[0x58];
    u64 set_mark_color; ///< (volume, colour's place)
    u8 unused_0e0[0x30];
    u64 state; ///< (volume): its state bits
    u64 set_state; ///< (volume, bits)
};
static_assert(offsetof(VolumeFunctions, step) == 0x50);
static_assert(offsetof(VolumeFunctions, blend) == 0x68);
static_assert(offsetof(VolumeFunctions, target_name) == 0x78);
static_assert(offsetof(VolumeFunctions, set_mark_color) == 0xd8);
static_assert(offsetof(VolumeFunctions, state) == 0x110);
static_assert(offsetof(VolumeFunctions, set_state) == 0x118);

/// of a GamePath
struct GamePathFunctions {
    u8 unused_000[0x58];
    u64 step; ///< (path, step): float step
};
static_assert(offsetof(GamePathFunctions, step) == 0x58);

/// of a condition of a ConditionEvaluator
struct ConditionFunctions {
    u8 unused_000[0x28];
    u64 check; ///< (condition, value, evaluator)
};
static_assert(offsetof(ConditionFunctions, check) == 0x28);

/// of a NodeObject
struct NodeObjectFunctions {
    u8 unused_000[0x48];
    u64 step; ///< (object, step): float step
    u64 live_point_step; ///< (object, step): float step, for the points the NaviPointManager keeps
    u8 unused_058[0x48];
    u64 area_changed; ///< (object, area): for the listeners of the NaviPointManager
};
static_assert(offsetof(NodeObjectFunctions, step) == 0x48);
static_assert(offsetof(NodeObjectFunctions, live_point_step) == 0x50);
static_assert(offsetof(NodeObjectFunctions, area_changed) == 0xa0);

/// of a SmallAnimal
struct SmallAnimalFunctions {
    u8 unused_000[0x98];
    u64 step; ///< (animal, step): float step
    u8 unused_0a0[0x8];
    u64 draw; ///< (animal, draw list)
};
static_assert(offsetof(SmallAnimalFunctions, step) == 0x98);
static_assert(offsetof(SmallAnimalFunctions, draw) == 0xa8);

/// of the MenuManager
struct MenuFunctions {
    u8 unused_000[0x80];
    u64 change_state; ///< (menu)
    u8 unused_088[0x10];
    u64 step_state[5]; ///< (menu): one per state 1 to 5, not 0 = go on; the last takes 1 to close a layer and 0 to step
};
static_assert(offsetof(MenuFunctions, change_state) == 0x80);
static_assert(offsetof(MenuFunctions, step_state) == 0x98);

/// of a mission's command
struct MissionCommandFunctions {
    u8 unused_000[0x48];
    u64 step; ///< (command)
};
static_assert(offsetof(MissionCommandFunctions, step) == 0x48);

/// of a VoiceEmitter and its VoiceParts
struct VoiceFunctions {
    u8 unused_000[0x28];
    u64 told; ///< (part, frame number, start) or (emitter, start)
};
static_assert(offsetof(VoiceFunctions, told) == 0x28);

/// of the object an AreaEmitter belongs to
struct EffectSourceFunctions {
    u8 unused_000[0x80];
    u64 name; ///< (source): the place of its name
    u8 unused_088[0x20];
    u64 level; ///< (source): the place of its level, a float
};
static_assert(offsetof(EffectSourceFunctions, name) == 0x80);
static_assert(offsetof(EffectSourceFunctions, level) == 0xa8);

/// of an EffectTarget and its EffectListeners
struct EffectTargetFunctions {
    u8 unused_000[0x28];
    u64 told; ///< (listener, frame number, message) or (target, message)
};
static_assert(offsetof(EffectTargetFunctions, told) == 0x28);

/// of a Modifier
struct ModifierFunctions {
    u8 unused_000[0x48];
    u64 entries_changed; ///< (modifier)
    u64 begin; ///< (modifier)
    u64 end; ///< (modifier)
};
static_assert(offsetof(ModifierFunctions, entries_changed) == 0x48);
static_assert(offsetof(ModifierFunctions, begin) == 0x50);
static_assert(offsetof(ModifierFunctions, end) == 0x58);

/// of a ModifierEntry
struct ModifierEntryFunctions {
    u8 unused_000[0x48];
    u64 applies; ///< (entry): 0 = no
    u64 enter; ///< (entry)
    u64 leave; ///< (entry)
    u64 step; ///< (entry, step): float step
};
static_assert(offsetof(ModifierEntryFunctions, applies) == 0x48);
static_assert(offsetof(ModifierEntryFunctions, enter) == 0x50);
static_assert(offsetof(ModifierEntryFunctions, leave) == 0x58);
static_assert(offsetof(ModifierEntryFunctions, step) == 0x60);

/// of an object the ModifierManager steps
struct SteppedObjectFunctions {
    u8 unused_000[0x60];
    u64 step; ///< (object, step): float step
    u8 unused_068[0x10];
    u64 taken_out; ///< (object): it left the manager
};
static_assert(offsetof(SteppedObjectFunctions, step) == 0x60);
static_assert(offsetof(SteppedObjectFunctions, taken_out) == 0x78);

/// of a part that moves with a CharacterAnimation
struct AnimChildFunctions {
    u8 unused_000[0x40];
    u64 region_left; ///< (part, 0): the region it came with is taken away
    u8 unused_048[0x10];
    u64 idle; ///< (part)
};
static_assert(offsetof(AnimChildFunctions, region_left) == 0x40);
static_assert(offsetof(AnimChildFunctions, idle) == 0x58);

/// of a CharacterAnimation
struct CharacterAnimationFunctions {
    u8 unused_000[0x68];
    u64 graph_set; ///< (animation): it has a new graph
    u8 unused_070[0x8];
    u64 pose_built; ///< (animation)
    u64 update_bones; ///< (animation, step)
};
static_assert(offsetof(CharacterAnimationFunctions, graph_set) == 0x68);
static_assert(offsetof(CharacterAnimationFunctions, pose_built) == 0x78);
static_assert(offsetof(CharacterAnimationFunctions, update_bones) == 0x80);

/// of the GameState
struct GameStateFunctions {
    u8 unused_000[0x30];
    u64 run; ///< (state)
};
static_assert(offsetof(GameStateFunctions, run) == 0x30);

} // namespace Core::Binding
