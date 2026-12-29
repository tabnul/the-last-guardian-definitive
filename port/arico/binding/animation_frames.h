// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The working memory of two animation steps we took over, laid out as the game's own functions had it on their stack, because the
// functions of the game we still call from there are handed addresses into it. Known only from what our own code in port/arico does with it.
#pragma once

#include <cstddef>

#include "arico/binding/animation.h"
#include "base/types.h"

namespace Core::Binding {

/// function table of an object that is told before or after an animation step
struct AnimationListenerFunctions {
    u8 unused_000[0x18];
    u64 step; ///< (object)
};
static_assert(offsetof(AnimationListenerFunctions, step) == 0x18);

/// what pose stages are put in with
struct PoseStagePlace {
    u32 state; ///< 0 when new
    u8 unused_004[0x4];
    u64 stages; ///< the PoseStageList
};
static_assert(offsetof(PoseStagePlace, stages) == 0x8);
static_assert(sizeof(PoseStagePlace) == 0x10);

/// walks a graph while its state is built: first counts, then hands out places
struct GraphVisitor {
    u64 functions;
    union {
        u32 counts[2]; ///< nodes, then bytes of node data
        u64 both_counts;
    };
    u64 target; ///< second walk: the state that is filled
};
static_assert(offsetof(GraphVisitor, counts) == 0x8);
static_assert(offsetof(GraphVisitor, both_counts) == 0x8);
static_assert(offsetof(GraphVisitor, target) == 0x10);

/// of the step after the physics
struct PostPhysicsFrame {
    u8 unused_000[0x60];
    float bone_turn[4];
    float turn_back[4]; ///< the node's rotation the other way round
    float turned_move[4]; ///< the root move, turned back
    u8 unused_090[0x8];
    PoseStagePlace stage_place;
    u8 unused_0a8[0x8];
    union {
        PoseStageCall pose_call;
        float new_rotation[4]; ///< once the stages have run
    };
    GraphTickCall tick_call;
    u8 unused_908[0x38];
};
static_assert(offsetof(PostPhysicsFrame, bone_turn) == 0x60);
static_assert(offsetof(PostPhysicsFrame, turn_back) == 0x70);
static_assert(offsetof(PostPhysicsFrame, turned_move) == 0x80);
static_assert(offsetof(PostPhysicsFrame, stage_place) == 0x98);
static_assert(offsetof(PostPhysicsFrame, pose_call) == 0xb0);
static_assert(offsetof(PostPhysicsFrame, new_rotation) == 0xb0);
static_assert(offsetof(PostPhysicsFrame, tick_call) == 0x730);
static_assert(sizeof(PostPhysicsFrame) == 0x940);

/// of the tick; the rooms are used for one thing after the other
struct AnimationTickFrame {
    u8 unused_000[0x48];
    u32 guided;
    u8 unused_04c[0x4];
    u64 saved_allocator;
    u8 unused_058[0x20];
    union {
        float carried_step;
        u64 made_state; ///< the GraphState just built
    };
    union {
        u32 name_count;
        u64 current_graph;
    };
    union {
        u64 rig;
        u64 area_d; ///< address of CharacterAnimation.area_d
    };
    u8 unused_090[0x60];
    float turned_move[4];
    float move[4];
    u8 unused_110[0x8];
    u32 condition_true;
    u32 condition_known;
    char pair_unknown_text[0x1000]; ///< name of the message "a condition with two names is not there"
    u8 unused_1120[0x8];
    char unknown_text[0x1000]; ///< the same for a condition with one name
    u8 unused_2128[0x8];
    char pair_false_text[0x1000];
    u8 unused_3130[0x8];
    union {
        char false_text[0x1000];
        GraphVisitor visitor;
        PoseStagePlace stage_place;
    } low_room;
    u8 unused_4138[0x8];
    union {
        char pair_true_text[0x1000];
        GraphVisitor visitor;
        GraphStartCall start_call;
        GraphTickCall tick_call;
        u32 name;
    } middle_room;
    u8 unused_5140[0x10];
    union {
        char true_text[0x1000];
        GraphChangeCall change_call;
        GraphBuildCall build_call;
        PoseStageCall pose_call;
        u64 node_handlers[0x80]; ///< by kind of node
        u64 watched_list; ///< the WatchedList
        u32 name;
    } high_room;
    u8 unused_6150[0x30];
};
static_assert(offsetof(AnimationTickFrame, guided) == 0x48);
static_assert(offsetof(AnimationTickFrame, saved_allocator) == 0x50);
static_assert(offsetof(AnimationTickFrame, carried_step) == 0x78);
static_assert(offsetof(AnimationTickFrame, made_state) == 0x78);
static_assert(offsetof(AnimationTickFrame, name_count) == 0x80);
static_assert(offsetof(AnimationTickFrame, current_graph) == 0x80);
static_assert(offsetof(AnimationTickFrame, rig) == 0x88);
static_assert(offsetof(AnimationTickFrame, area_d) == 0x88);
static_assert(offsetof(AnimationTickFrame, turned_move) == 0xf0);
static_assert(offsetof(AnimationTickFrame, move) == 0x100);
static_assert(offsetof(AnimationTickFrame, condition_true) == 0x118);
static_assert(offsetof(AnimationTickFrame, condition_known) == 0x11c);
static_assert(offsetof(AnimationTickFrame, pair_unknown_text) == 0x120);
static_assert(offsetof(AnimationTickFrame, unknown_text) == 0x1128);
static_assert(offsetof(AnimationTickFrame, pair_false_text) == 0x2130);
static_assert(offsetof(AnimationTickFrame, low_room) == 0x3138);
static_assert(offsetof(AnimationTickFrame, middle_room) == 0x4140);
static_assert(offsetof(AnimationTickFrame, high_room) == 0x5150);
static_assert(sizeof(AnimationTickFrame) == 0x6180);

} // namespace Core::Binding
