// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: animation. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/physics_world.h"

namespace Core::Binding {

/// the bones of an animated object
struct Skeleton {
    u8 unused_000[0x238];
    GameArray bones; ///< addresses of SceneNode
    u64 pose; ///< the Pose
    float scale;
    u8 unused_25c[0x4];
    u64 name_buckets[0x40]; ///< addresses of BoneName
    u8 unused_460[0x18];
    u32 has_buckets;
};
static_assert(offsetof(Skeleton, bones) == 0x238);
static_assert(offsetof(Skeleton, pose) == 0x250);
static_assert(offsetof(Skeleton, scale) == 0x258);
static_assert(offsetof(Skeleton, name_buckets) == 0x260);
static_assert(offsetof(Skeleton, has_buckets) == 0x478);

struct AnimationGraph {
    u8 unused_000[0x24];
    s32 kind;
    u64 node; ///< the GraphNode whose handler is told when the graph starts or stops
    u8 unused_030[0x18];
    GameArray nodes; ///< GraphNode entries
    u8 unused_060[0x30];
    u32 version; ///< a new number when the graph changed: its state is built anew
};
static_assert(offsetof(AnimationGraph, kind) == 0x24);
static_assert(offsetof(AnimationGraph, node) == 0x28);
static_assert(offsetof(AnimationGraph, nodes) == 0x48);
static_assert(offsetof(AnimationGraph, version) == 0x90);

struct GraphNode {
    u8 unused_000[0xc];
    u32 name;
    u8 unused_010[0x8];
    u64 class_record;
    u8 unused_020[0x4];
    s32 kind; ///< which handler of a table is for it, 0 = none
    GameArray transitions; ///< GraphTransition entries
};
static_assert(offsetof(GraphNode, name) == 0xc);
static_assert(offsetof(GraphNode, class_record) == 0x18);
static_assert(offsetof(GraphNode, kind) == 0x24);
static_assert(offsetof(GraphNode, transitions) == 0x28);

struct GraphTransition {
    u8 unused_000[0x40];
    u64 target; ///< the GraphNode it goes to
};
static_assert(offsetof(GraphTransition, target) == 0x40);

struct AnimationClip {
    u8 unused_000[0x28];
    u32 name;
    u8 unused_02c[0x7c];
    GameArray look_targets; ///< LookTarget entries
};
static_assert(offsetof(AnimationClip, name) == 0x28);
static_assert(offsetof(AnimationClip, look_targets) == 0xa8);

/// the animation component of a character or of the demo camera
struct CharacterAnimation {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode it moves
    u32 enabled;
    u8 unused_034[0x18];
    /// 1 = stopped, 8 = runs on real time, 0x10 = holds its pose, 0x80 = the object is detached at the end, 0x400 = asks for a
    /// guide, 0x1000 = too far away
    u32 flags;
    u8 unused_050[0x4];
    u32 stage; ///< lower stages run first
    u32 priority; ///< within a stage, higher ones run first
    u8 unused_05c[0x4];
    u64 new_graph; ///< the AnimationGraph wanted
    u64 graph; ///< the AnimationGraph that runs
    GameArray watchers; ///< objects that can ask for a new graph state
    u32 state_name;
    u32 stopped_lock; ///< what the job waits for instead of camera_lock when flag 2 is set
    u32 camera_lock; ///< held by the camera from its late step to its next tick
    u32 lock;
    u64 pose; ///< the finished Pose
    u32 bone_output; ///< start of the record the renderer's bones are in; the fields up to bones_changed are part of it
    u8 unused_0a4[0x2c];
    u32 bone_count;
    u8 unused_0d4[0x4];
    u64 bone_matrices;
    u8 unused_0e0[0x8];
    u64 bone_marks; ///< one byte a bone, 2 = new
    u32 bones_changed;
    u32 output_word; ///< cleared with bones_changed
    u8 unused_0f8[0x48];
    float tick_move[4]; ///< the root's move in this tick
    float tick_turn[4]; ///< the root's turn in this tick
    float root_move[4]; ///< the same move in the node's frame
    float root_turn[4];
    u64 allocator; ///< the thread's allocator while the animation runs
    u64 graph_state; ///< the GraphState
    u64 second_state; ///< built with graph_state, by the second visitor
    u64 pose_stages; ///< the PoseStageList
    u8 unused_1a0[0x400];
    u64 build_handlers[0x80]; ///< functions by kind of node: build the state
    u64 tick_handlers[0x80]; ///< evaluate in the tick
    u64 change_handlers[0x80]; ///< told when a graph starts or stops
    u64 handlers_b[0x80]; ///< handed on in the call records; use not known
    u64 build_helpers[0x80]; ///< second table handed on with build_handlers
    u64 change_helpers[0x80]; ///< second table handed on with change_handlers
    u8 unused_1da0[0x824];
    u8 area_a[0x10]; ///< the areas are handed on in the call records; content not known
    u8 area_a_cleared[0x10];
    u8 unused_25e4[0x400];
    u32 area_b_word; ///< cleared before the tick
    u8 area_b[0x18];
    u32 graph_result; ///< what the tick's evaluation answered; 2 = at the end
    u8 unused_2a04[0x4];
    u8 area_c[0x1020];
    GameArray old_poses; ///< poses to free after the physics
    GameArray before_tick; ///< objects told before the tick
    GameArray after_tick;
    GameArray before_post_physics;
    GameArray after_post_physics;
    u64 handlers_c[0x80];
    u64 post_physics_handlers[0x80]; ///< evaluate after the physics
    u64 handlers_d[0x80];
    u8 area_d[0x138];
    GameArray clip_items[3]; ///< ClipItem entries
    u8 unused_4820[0x1e8];
    GameArray state_variables; ///< StateVariable entries
    u64 pose_clip;
    u64 clip_pose; ///< the pose that belongs to pose_clip
    GameArray posed_clips; ///< PosedClip records; the last one counts
    GameArray ragdoll_joints; ///< u32 each: the joints the ragdoll's answer is mixed into
    GameArray ragdoll_joint_weights; ///< float each, beside ragdoll_joints
    u8 unused_4a78[0x30];
    u64 rig; ///< the AnimationRig
    GameArray rig_names[3]; ///< names the rig's channels are bound with, three for each channel
    u32 moves_attachment; ///< not 0: the rig's bones turn the attachment
    u32 four_bones_only; ///< 1 = only the rig's first four bones do
    u8 unused_4b00[0x2b0];
    u64 pose_buffer; ///< the pose the stages work in
    u32 owns_pose_buffer; ///< 0 = pose_buffer is not freed with it
    u8 unused_4dbc[0x1c];
    u64 watched_clip;
    u32 watched_count; ///< with conditions.count: not 0 = the condition function is on
    u8 unused_4de4[0x4];
    GameArray conditions; ///< ConditionResult records
    u8 unused_4e00[0x4];
    float carried_step; ///< time left over for the next tick, s
    float last_carried_step;
    float stage_fill; ///< used part of pose_stages, 0 to 1
    float cull_distance; ///< farther from the camera than this it stops; 0 or less = never
    u8 unused_4e14[0x8];
    u32 tick_evaluations;
    u32 post_physics_evaluations;
};
static_assert(offsetof(CharacterAnimation, node) == 0x28);
static_assert(offsetof(CharacterAnimation, enabled) == 0x30);
static_assert(offsetof(CharacterAnimation, flags) == 0x4c);
static_assert(offsetof(CharacterAnimation, stage) == 0x54);
static_assert(offsetof(CharacterAnimation, priority) == 0x58);
static_assert(offsetof(CharacterAnimation, new_graph) == 0x60);
static_assert(offsetof(CharacterAnimation, graph) == 0x68);
static_assert(offsetof(CharacterAnimation, watchers) == 0x70);
static_assert(offsetof(CharacterAnimation, state_name) == 0x88);
static_assert(offsetof(CharacterAnimation, stopped_lock) == 0x8c);
static_assert(offsetof(CharacterAnimation, camera_lock) == 0x90);
static_assert(offsetof(CharacterAnimation, lock) == 0x94);
static_assert(offsetof(CharacterAnimation, pose) == 0x98);
static_assert(offsetof(CharacterAnimation, bone_output) == 0xa0);
static_assert(offsetof(CharacterAnimation, bone_count) == 0xd0);
static_assert(offsetof(CharacterAnimation, bone_matrices) == 0xd8);
static_assert(offsetof(CharacterAnimation, bone_marks) == 0xe8);
static_assert(offsetof(CharacterAnimation, bones_changed) == 0xf0);
static_assert(offsetof(CharacterAnimation, output_word) == 0xf4);
static_assert(offsetof(CharacterAnimation, tick_move) == 0x140);
static_assert(offsetof(CharacterAnimation, tick_turn) == 0x150);
static_assert(offsetof(CharacterAnimation, root_move) == 0x160);
static_assert(offsetof(CharacterAnimation, root_turn) == 0x170);
static_assert(offsetof(CharacterAnimation, allocator) == 0x180);
static_assert(offsetof(CharacterAnimation, graph_state) == 0x188);
static_assert(offsetof(CharacterAnimation, second_state) == 0x190);
static_assert(offsetof(CharacterAnimation, pose_stages) == 0x198);
static_assert(offsetof(CharacterAnimation, build_handlers) == 0x5a0);
static_assert(offsetof(CharacterAnimation, tick_handlers) == 0x9a0);
static_assert(offsetof(CharacterAnimation, change_handlers) == 0xda0);
static_assert(offsetof(CharacterAnimation, handlers_b) == 0x11a0);
static_assert(offsetof(CharacterAnimation, build_helpers) == 0x15a0);
static_assert(offsetof(CharacterAnimation, change_helpers) == 0x19a0);
static_assert(offsetof(CharacterAnimation, area_a) == 0x25c4);
static_assert(offsetof(CharacterAnimation, area_a_cleared) == 0x25d4);
static_assert(offsetof(CharacterAnimation, area_b_word) == 0x29e4);
static_assert(offsetof(CharacterAnimation, area_b) == 0x29e8);
static_assert(offsetof(CharacterAnimation, graph_result) == 0x2a00);
static_assert(offsetof(CharacterAnimation, area_c) == 0x2a08);
static_assert(offsetof(CharacterAnimation, old_poses) == 0x3a28);
static_assert(offsetof(CharacterAnimation, before_tick) == 0x3a40);
static_assert(offsetof(CharacterAnimation, after_tick) == 0x3a58);
static_assert(offsetof(CharacterAnimation, before_post_physics) == 0x3a70);
static_assert(offsetof(CharacterAnimation, after_post_physics) == 0x3a88);
static_assert(offsetof(CharacterAnimation, handlers_c) == 0x3aa0);
static_assert(offsetof(CharacterAnimation, post_physics_handlers) == 0x3ea0);
static_assert(offsetof(CharacterAnimation, handlers_d) == 0x42a0);
static_assert(offsetof(CharacterAnimation, area_d) == 0x46a0);
static_assert(offsetof(CharacterAnimation, clip_items) == 0x47d8);
static_assert(offsetof(CharacterAnimation, state_variables) == 0x4a08);
static_assert(offsetof(CharacterAnimation, pose_clip) == 0x4a20);
static_assert(offsetof(CharacterAnimation, clip_pose) == 0x4a28);
static_assert(offsetof(CharacterAnimation, posed_clips) == 0x4a30);
static_assert(offsetof(CharacterAnimation, ragdoll_joints) == 0x4a48);
static_assert(offsetof(CharacterAnimation, ragdoll_joint_weights) == 0x4a60);
static_assert(offsetof(CharacterAnimation, rig) == 0x4aa8);
static_assert(offsetof(CharacterAnimation, rig_names) == 0x4ab0);
static_assert(offsetof(CharacterAnimation, moves_attachment) == 0x4af8);
static_assert(offsetof(CharacterAnimation, four_bones_only) == 0x4afc);
static_assert(offsetof(CharacterAnimation, pose_buffer) == 0x4db0);
static_assert(offsetof(CharacterAnimation, owns_pose_buffer) == 0x4db8);
static_assert(offsetof(CharacterAnimation, watched_clip) == 0x4dd8);
static_assert(offsetof(CharacterAnimation, watched_count) == 0x4de0);
static_assert(offsetof(CharacterAnimation, conditions) == 0x4de8);
static_assert(offsetof(CharacterAnimation, carried_step) == 0x4e04);
static_assert(offsetof(CharacterAnimation, last_carried_step) == 0x4e08);
static_assert(offsetof(CharacterAnimation, stage_fill) == 0x4e0c);
static_assert(offsetof(CharacterAnimation, cull_distance) == 0x4e10);
static_assert(offsetof(CharacterAnimation, tick_evaluations) == 0x4e1c);
static_assert(offsetof(CharacterAnimation, post_physics_evaluations) == 0x4e20);

struct ClipItem {
    u8 unused_000[0xc];
    u32 name;
};
static_assert(offsetof(ClipItem, name) == 0xc);

/// common start of CharacterAnimation and PropertyAnimation
struct UpdateModuleRecord {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x24];
    u32 enabled;
    u8 unused_034[0x4];
    ListLink link;
};
static_assert(offsetof(UpdateModuleRecord, references) == 0x8);
static_assert(offsetof(UpdateModuleRecord, enabled) == 0x30);
static_assert(offsetof(UpdateModuleRecord, link) == 0x38);

struct AnimationManager {
    u8 unused_000[0x8];
    u64 mutex;
    u32 refreshing; ///< 1 while its lists are brought up to date
    u8 unused_014[0x34];
    PhysicsRoster characters; ///< CharacterAnimation entries, in the same kind of lists as the physics objects
    PhysicsRoster properties; ///< PropertyAnimation entries
    GameArray sorted_characters; ///< by stage and priority
};
static_assert(offsetof(AnimationManager, mutex) == 0x8);
static_assert(offsetof(AnimationManager, refreshing) == 0x10);
static_assert(offsetof(AnimationManager, characters) == 0x48);
static_assert(offsetof(AnimationManager, properties) == 0x80);
static_assert(offsetof(AnimationManager, sorted_characters) == 0xb8);

/// a condition whose changes are posted as events
struct ConditionResult {
    u32 name;
    u32 second_name; ///< 0 = none
    u32 was_true;
    u32 was_known;
};
static_assert(offsetof(ConditionResult, name) == 0x0);
static_assert(offsetof(ConditionResult, second_name) == 0x4);
static_assert(offsetof(ConditionResult, was_true) == 0x8);
static_assert(offsetof(ConditionResult, was_known) == 0xc);
static_assert(sizeof(ConditionResult) == 0x10);

struct ConditionEvent {
    u64 functions;
    u32 references;
    u32 name;
    u32 sender_name;
    u32 condition_name;
};
static_assert(offsetof(ConditionEvent, functions) == 0x0);
static_assert(offsetof(ConditionEvent, references) == 0x8);
static_assert(offsetof(ConditionEvent, name) == 0xc);
static_assert(offsetof(ConditionEvent, sender_name) == 0x10);
static_assert(offsetof(ConditionEvent, condition_name) == 0x14);

struct PosedClip {
    u64 pose;
    u64 clip; ///< the AnimationClip
};
static_assert(offsetof(PosedClip, pose) == 0x0);
static_assert(offsetof(PosedClip, clip) == 0x8);
static_assert(sizeof(PosedClip) == 0x10);

struct StateVariable {
    u8 unused_000[0x34];
    u32 name;
    u32 value; ///< a name
};
static_assert(offsetof(StateVariable, name) == 0x34);
static_assert(offsetof(StateVariable, value) == 0x38);

struct LookTarget {
    u8 unused_000[0x24];
    u32 name;
};
static_assert(offsetof(LookTarget, name) == 0x24);

/// component that says where a character looks
struct LookAttachment {
    u8 unused_000[0x4c];
    u32 target_name;
};
static_assert(offsetof(LookAttachment, target_name) == 0x4c);

/// component told that the AI world guides the character
struct GuideAttachment {
    u8 unused_000[0x12c];
    u32 guided;
};
static_assert(offsetof(GuideAttachment, guided) == 0x12c);

/// component marked while a guide or the guide state is on
struct GuideMark {
    u8 unused_000[0x4c];
    u8 marks; ///< bit 0 = guided
};
static_assert(offsetof(GuideMark, marks) == 0x4c);

struct PoseBone {
    float position[4];
    float rotation[4];
    float scale[4];
    u32 state; ///< 0 in a new pose
    u32 name;
    u8 unused_038[0x8];
};
static_assert(offsetof(PoseBone, position) == 0x0);
static_assert(offsetof(PoseBone, rotation) == 0x10);
static_assert(offsetof(PoseBone, scale) == 0x20);
static_assert(offsetof(PoseBone, state) == 0x30);
static_assert(offsetof(PoseBone, name) == 0x34);
static_assert(sizeof(PoseBone) == 0x40);

struct Pose {
    s32 bone_count;
    u8 unused_004[0xc];
    PoseBone bones[1]; ///< more follow
};
static_assert(offsetof(Pose, bone_count) == 0x0);
static_assert(offsetof(Pose, bones) == 0x10);

struct RigBone {
    u8 unused_000[0xc];
    u32 name;
    u8 unused_010[0x40];
    float rotation[4];
    u8 unused_060[0x30];
};
static_assert(offsetof(RigBone, name) == 0xc);
static_assert(offsetof(RigBone, rotation) == 0x50);
static_assert(sizeof(RigBone) == 0x90);

struct AnimationRig {
    u8 unused_000[0x30];
    u32 channel_count;
    u8 unused_034[0xc];
    GameArray bones; ///< RigBone records
};
static_assert(offsetof(AnimationRig, channel_count) == 0x30);
static_assert(offsetof(AnimationRig, bones) == 0x40);

/// what a running graph remembers; the four parts follow in the same block
struct GraphState {
    u32 version; ///< of the graph it was built for
    u32 bytes;
    u32 node_count;
    u8 unused_00c[0x4];
    u64 nodes; ///< table of node addresses
    u64 node_words; ///< 4 bytes a node
    u64 node_bytes; ///< 1 byte a node
    u64 node_data;
};
static_assert(offsetof(GraphState, version) == 0x0);
static_assert(offsetof(GraphState, bytes) == 0x4);
static_assert(offsetof(GraphState, node_count) == 0x8);
static_assert(offsetof(GraphState, nodes) == 0x10);
static_assert(offsetof(GraphState, node_words) == 0x18);
static_assert(offsetof(GraphState, node_bytes) == 0x20);
static_assert(offsetof(GraphState, node_data) == 0x28);
static_assert(sizeof(GraphState) == 0x30);

/// one step of making the pose
struct PoseStage {
    u64 function;
    u8 unused_008[0x8];
    u64 values[0xa]; ///< given to the function
};
static_assert(offsetof(PoseStage, function) == 0x0);
static_assert(offsetof(PoseStage, values) == 0x10);
static_assert(sizeof(PoseStage) == 0x60);

struct PoseStageList {
    u32 capacity;
    u32 count;
    PoseStage stages[1]; ///< more follow
};
static_assert(offsetof(PoseStageList, capacity) == 0x0);
static_assert(offsetof(PoseStageList, count) == 0x4);
static_assert(offsetof(PoseStageList, stages) == 0x8);

/// common start of the records given to the graph's handlers
struct GraphCall {
    u32 tag; ///< four letters: the kind of record
    u32 phase; ///< 2 = in the tick, 3 = after the physics
    u32 word_a; ///< all bits set in a new record
    float step;
    u64 word_b; ///< 0 in a new record
    u64 allocator;
    u8 unused_020[0x8];
    u64 node; ///< the SceneNode
    u64 word_c; ///< 0 in a new record
    u32 node_index; ///< place in the state's nodes
    u8 unused_03c[0x4];
    u64 graph_state; ///< the GraphState
    u64 handlers; ///< the table in use
    u8 unused_050[0x88];
    u32 result;
    u8 unused_0dc[0x14];
};
static_assert(offsetof(GraphCall, tag) == 0x0);
static_assert(offsetof(GraphCall, phase) == 0x4);
static_assert(offsetof(GraphCall, word_a) == 0x8);
static_assert(offsetof(GraphCall, step) == 0xc);
static_assert(offsetof(GraphCall, word_b) == 0x10);
static_assert(offsetof(GraphCall, allocator) == 0x18);
static_assert(offsetof(GraphCall, node) == 0x28);
static_assert(offsetof(GraphCall, word_c) == 0x30);
static_assert(offsetof(GraphCall, node_index) == 0x38);
static_assert(offsetof(GraphCall, graph_state) == 0x40);
static_assert(offsetof(GraphCall, handlers) == 0x48);
static_assert(offsetof(GraphCall, result) == 0xd8);
static_assert(sizeof(GraphCall) == 0xf0);

/// 'XAER': a graph starts or stops
struct GraphChangeCall {
    GraphCall call;
    u64 helpers; ///< change_helpers
};
static_assert(offsetof(GraphChangeCall, call) == 0x0);
static_assert(offsetof(GraphChangeCall, helpers) == 0xf0);

/// 'XAOC': the state is counted, then filled
struct GraphBuildCall {
    GraphCall call;
    u64 state_visitor;
    u64 second_visitor;
    u64 helpers; ///< build_helpers
    u64 watchers; ///< list to fill, 0 = none
};
static_assert(offsetof(GraphBuildCall, call) == 0x0);
static_assert(offsetof(GraphBuildCall, state_visitor) == 0xf0);
static_assert(offsetof(GraphBuildCall, second_visitor) == 0xf8);
static_assert(offsetof(GraphBuildCall, helpers) == 0x100);
static_assert(offsetof(GraphBuildCall, watchers) == 0x108);

/// 'XAIT' for a graph with a new state
struct GraphStartCall {
    GraphCall call;
    float unset_pair[2]; ///< both -1 in a new record
    u32 unset_word; ///< all bits set in a new record
    u8 unused_0fc[0x4];
    u64 second_state;
    u64 cleared_a;
    u8 unused_110[0x8];
    u64 cleared_pair_a[2];
    u64 cleared_b;
    u64 build_handlers;
    u64 change_handlers;
    u64 handlers_b; ///< CharacterAnimation.handlers_b
    u64 build_helpers;
    u64 change_helpers;
    u64 handlers_d; ///< CharacterAnimation.handlers_d
    u64 cleared_pair_b[2];
    u32 flags;
    u8 unused_174[0x4];
    u64 cleared_c;
    u64 condition_function; ///< 0 when nothing watches a condition
    u64 new_state; ///< the GraphState being started
    u32 cleared_d;
    u8 unused_194[0x4];
    u64 new_state_again; ///< the same address as new_state
};
static_assert(offsetof(GraphStartCall, call) == 0x0);
static_assert(offsetof(GraphStartCall, unset_pair) == 0xf0);
static_assert(offsetof(GraphStartCall, unset_word) == 0xf8);
static_assert(offsetof(GraphStartCall, second_state) == 0x100);
static_assert(offsetof(GraphStartCall, cleared_a) == 0x108);
static_assert(offsetof(GraphStartCall, cleared_pair_a) == 0x118);
static_assert(offsetof(GraphStartCall, cleared_b) == 0x128);
static_assert(offsetof(GraphStartCall, build_handlers) == 0x130);
static_assert(offsetof(GraphStartCall, change_handlers) == 0x138);
static_assert(offsetof(GraphStartCall, handlers_b) == 0x140);
static_assert(offsetof(GraphStartCall, build_helpers) == 0x148);
static_assert(offsetof(GraphStartCall, change_helpers) == 0x150);
static_assert(offsetof(GraphStartCall, handlers_d) == 0x158);
static_assert(offsetof(GraphStartCall, cleared_pair_b) == 0x160);
static_assert(offsetof(GraphStartCall, flags) == 0x170);
static_assert(offsetof(GraphStartCall, cleared_c) == 0x178);
static_assert(offsetof(GraphStartCall, condition_function) == 0x180);
static_assert(offsetof(GraphStartCall, new_state) == 0x188);
static_assert(offsetof(GraphStartCall, cleared_d) == 0x190);
static_assert(offsetof(GraphStartCall, new_state_again) == 0x198);

/// 'XAIT': evaluates the graph
struct GraphTickCall {
    GraphCall call;
    float unset_pair[2]; ///< both -1 in a new record
    u32 unset_word; ///< all bits set in a new record
    u8 unused_0fc[0x4];
    u64 second_state;
    u64 cleared_a;
    u64 stages; ///< address of the pair the pose stages are put in with
    u64 area_a; ///< the areas of the CharacterAnimation
    u64 area_b;
    u64 handlers_c; ///< CharacterAnimation.handlers_c
    u64 build_handlers;
    u64 change_handlers;
    u64 handlers_b; ///< CharacterAnimation.handlers_b
    u64 build_helpers;
    u64 change_helpers;
    u64 handlers_d; ///< CharacterAnimation.handlers_d
    u64 cleared_b;
    u64 area_c;
    u32 flags;
    u32 cleared_c;
    u64 old_poses;
    u64 condition_function; ///< 0 when nothing watches a condition
    u8 unused_188[0x8];
    float position[4]; ///< of the node
    float rotation[4];
    u64 area_d;
    u64 cleared_pair[2];
    u32 cleared_d;
    u8 unused_1cc[0x4];
    u64 cleared_e;
};
static_assert(offsetof(GraphTickCall, call) == 0x0);
static_assert(offsetof(GraphTickCall, unset_pair) == 0xf0);
static_assert(offsetof(GraphTickCall, unset_word) == 0xf8);
static_assert(offsetof(GraphTickCall, second_state) == 0x100);
static_assert(offsetof(GraphTickCall, cleared_a) == 0x108);
static_assert(offsetof(GraphTickCall, stages) == 0x110);
static_assert(offsetof(GraphTickCall, area_a) == 0x118);
static_assert(offsetof(GraphTickCall, area_b) == 0x120);
static_assert(offsetof(GraphTickCall, handlers_c) == 0x128);
static_assert(offsetof(GraphTickCall, build_handlers) == 0x130);
static_assert(offsetof(GraphTickCall, change_handlers) == 0x138);
static_assert(offsetof(GraphTickCall, handlers_b) == 0x140);
static_assert(offsetof(GraphTickCall, build_helpers) == 0x148);
static_assert(offsetof(GraphTickCall, change_helpers) == 0x150);
static_assert(offsetof(GraphTickCall, handlers_d) == 0x158);
static_assert(offsetof(GraphTickCall, cleared_b) == 0x160);
static_assert(offsetof(GraphTickCall, area_c) == 0x168);
static_assert(offsetof(GraphTickCall, flags) == 0x170);
static_assert(offsetof(GraphTickCall, cleared_c) == 0x174);
static_assert(offsetof(GraphTickCall, old_poses) == 0x178);
static_assert(offsetof(GraphTickCall, condition_function) == 0x180);
static_assert(offsetof(GraphTickCall, position) == 0x190);
static_assert(offsetof(GraphTickCall, rotation) == 0x1a0);
static_assert(offsetof(GraphTickCall, area_d) == 0x1b0);
static_assert(offsetof(GraphTickCall, cleared_pair) == 0x1b8);
static_assert(offsetof(GraphTickCall, cleared_d) == 0x1c8);
static_assert(offsetof(GraphTickCall, cleared_e) == 0x1d0);

/// 'XAAS': runs the pose stages; holds four stacks with the index of each top, -1 = empty
struct PoseStageCall {
    GraphCall call;
    u64 pose_buffer;
    u64 stages; ///< the PoseStageList
    u64 area_c; ///< the areas of the CharacterAnimation
    u64 poses[0x10];
    u64 spares[0x10]; ///< buffers to free
    u8 unused_208[0x8];
    float moves[0x10][4];
    float turns[0x10][4];
    u8 unused_410[0x200];
    s32 top_pose;
    s32 top_spare;
    s32 top_move;
    s32 top_turn;
    u64 unset_word; ///< all bits set in a new record
    u32 cleared_a;
    u8 unused_62c[0x4];
    u64 cleared_b;
    u8 unused_638[0x8];
    float position[4]; ///< of the node
    float rotation[4];
    u64 area_d;
    u64 cleared_pair[2];
    u32 unset_word_b; ///< all bits set in a new record
};
static_assert(offsetof(PoseStageCall, call) == 0x0);
static_assert(offsetof(PoseStageCall, pose_buffer) == 0xf0);
static_assert(offsetof(PoseStageCall, stages) == 0xf8);
static_assert(offsetof(PoseStageCall, area_c) == 0x100);
static_assert(offsetof(PoseStageCall, poses) == 0x108);
static_assert(offsetof(PoseStageCall, spares) == 0x188);
static_assert(offsetof(PoseStageCall, moves) == 0x210);
static_assert(offsetof(PoseStageCall, turns) == 0x310);
static_assert(offsetof(PoseStageCall, top_pose) == 0x610);
static_assert(offsetof(PoseStageCall, top_spare) == 0x614);
static_assert(offsetof(PoseStageCall, top_move) == 0x618);
static_assert(offsetof(PoseStageCall, top_turn) == 0x61c);
static_assert(offsetof(PoseStageCall, unset_word) == 0x620);
static_assert(offsetof(PoseStageCall, cleared_a) == 0x628);
static_assert(offsetof(PoseStageCall, cleared_b) == 0x630);
static_assert(offsetof(PoseStageCall, position) == 0x640);
static_assert(offsetof(PoseStageCall, rotation) == 0x650);
static_assert(offsetof(PoseStageCall, area_d) == 0x660);
static_assert(offsetof(PoseStageCall, cleared_pair) == 0x668);
static_assert(offsetof(PoseStageCall, unset_word_b) == 0x678);

/// moves one member of an object along a PropertyClip
struct PropertyAnimation {
    u8 unused_000[0x28];
    u64 owner; ///< the target when target is 0 and the name has no dot
    u8 unused_030[0x18];
    u64 clip; ///< the PropertyClip
    u64 target;
    u32 member_name; ///< "member" or "object.member"
    float weight;
    u32 flags; ///< 2 = loops from the start, 4 = its time runs, 8 = plays, 0x10 = loops, 0x20 = finished
    u32 command; ///< 1 = play, 2 = pause, 3 = resume, 4 = stop looping, 5 = stop
    float time;
};
static_assert(offsetof(PropertyAnimation, owner) == 0x28);
static_assert(offsetof(PropertyAnimation, clip) == 0x48);
static_assert(offsetof(PropertyAnimation, target) == 0x50);
static_assert(offsetof(PropertyAnimation, member_name) == 0x58);
static_assert(offsetof(PropertyAnimation, weight) == 0x5c);
static_assert(offsetof(PropertyAnimation, flags) == 0x60);
static_assert(offsetof(PropertyAnimation, command) == 0x64);
static_assert(offsetof(PropertyAnimation, time) == 0x68);

struct PropertyClip {
    u8 unused_000[0x24];
    u32 value_kind; ///< 0 to 5: float, 2, 3 and 4 floats, rotation, colour
    GameArray keys; ///< PropertyKey records; none = the values are samples at a fixed rate
    float rate;
    float length; ///< s
    u32 last_key; ///< where the next search starts
    u32 readers;
    GameArray values;
    u64 tangents;
};
static_assert(offsetof(PropertyClip, value_kind) == 0x24);
static_assert(offsetof(PropertyClip, keys) == 0x28);
static_assert(offsetof(PropertyClip, rate) == 0x40);
static_assert(offsetof(PropertyClip, length) == 0x44);
static_assert(offsetof(PropertyClip, last_key) == 0x48);
static_assert(offsetof(PropertyClip, readers) == 0x4c);
static_assert(offsetof(PropertyClip, values) == 0x50);
static_assert(offsetof(PropertyClip, tangents) == 0x68);

struct PropertyKey {
    u16 kind; ///< 0 = step, 1 = straight, 2 = curve
    u16 value; ///< index into the values
    u16 in_tangent;
    u16 out_tangent;
    float time;
};
static_assert(offsetof(PropertyKey, kind) == 0x0);
static_assert(offsetof(PropertyKey, value) == 0x2);
static_assert(offsetof(PropertyKey, in_tangent) == 0x4);
static_assert(offsetof(PropertyKey, out_tangent) == 0x6);
static_assert(offsetof(PropertyKey, time) == 0x8);
static_assert(sizeof(PropertyKey) == 0xc);

/// what the game's class tables say of one member
struct MemberInfo {
    u32 type;
    u32 flags;
    u32 dirty_bits; ///< to set in the object when the member changes
    u8 unused_00c[0x4];
    u32 offset;
    u32 name;
    u32 class_name; ///< of an object member
    u8 unused_01c[0x4];
    u64 extra; ///< the MemberExtra, or 0
};
static_assert(offsetof(MemberInfo, type) == 0x0);
static_assert(offsetof(MemberInfo, flags) == 0x4);
static_assert(offsetof(MemberInfo, dirty_bits) == 0x8);
static_assert(offsetof(MemberInfo, offset) == 0x10);
static_assert(offsetof(MemberInfo, name) == 0x14);
static_assert(offsetof(MemberInfo, class_name) == 0x18);
static_assert(offsetof(MemberInfo, extra) == 0x20);
static_assert(sizeof(MemberInfo) == 0x28);

/// one member of a class, in the class's chains by name
struct NamedMember {
    u32 name; ///< interned name
    u8 unused_004[0x4];
    MemberInfo member;
    u64 next; ///< address of the next NamedMember
};
static_assert(offsetof(NamedMember, name) == 0x0);
static_assert(offsetof(NamedMember, member) == 0x8);
static_assert(offsetof(NamedMember, next) == 0x30);

struct MemberExtra {
    u8 unused_000[0x8];
    u32 kind;
};
static_assert(offsetof(MemberExtra, kind) == 0x8);

struct ColorValue {
    u32 color; ///< blue in the lowest byte, alpha in the highest
    float intensity;
};
static_assert(offsetof(ColorValue, color) == 0x0);
static_assert(offsetof(ColorValue, intensity) == 0x4);
static_assert(sizeof(ColorValue) == 0x8);

/// "functions of a CharacterAnimation the jobs call"
struct AnimationFunctions {
    u8 unused_000[0x48];
    u64 tick;
    u64 after_physics;
    u64 tick_disabled; ///< in place of tick while enabled is 0
};
static_assert(offsetof(AnimationFunctions, tick) == 0x48);
static_assert(offsetof(AnimationFunctions, after_physics) == 0x50);
static_assert(offsetof(AnimationFunctions, tick_disabled) == 0x58);

/// "the list a component's lookup hands back"
struct WatchedList {
    u8 unused_000[0x38];
    u64 items;
    u32 count;
};
static_assert(offsetof(WatchedList, items) == 0x38);
static_assert(offsetof(WatchedList, count) == 0x40);

/// "entry of a WatchedList"
struct WatchedItem {
    u8 unused_000[0xa0];
    u64 target;
};
static_assert(offsetof(WatchedItem, target) == 0xa0);

/// "what a WatchedItem points at"
struct WatchTarget {
    u8 unused_000[0x460];
    u32 values[2];
    s32 slot; ///< the one of values in use
};
static_assert(offsetof(WatchTarget, values) == 0x460);
static_assert(offsetof(WatchTarget, slot) == 0x468);

/// an animation's table of names: lists of them, and how many were put in
struct AnimationNameTable {
    u64 lists[0x200]; ///< each the first entry of a list, 0 = empty
    u8 unused_1000[0x18];
    u32 count; ///< raised by the insert; 0: every list is empty
};
static_assert(offsetof(AnimationNameTable, lists) == 0x0);
static_assert(offsetof(AnimationNameTable, count) == 0x1018);

} // namespace Core::Binding
