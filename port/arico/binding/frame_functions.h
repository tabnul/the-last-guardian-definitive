// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the tables of virtual functions of the objects a frame works with. Known only from which function our own code in port/arico/frame calls for what.
// The offset of a field is the slot: Vcall(object, offsetof(RenderJobFunctions, run)).

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// of a job the frame runs on one of its contexts (RenderJob, FrameJob)
struct RenderJobFunctions {
    u8 unused_000[0x30];
    u64 run; ///< (job, context, frame data)
};
static_assert(offsetof(RenderJobFunctions, run) == 0x30);

/// of a query the graphics processor answers later
struct QueryFunctions {
    u8 unused_000[0x28];
    u64 get_result; ///< (query, context, where to, 1, 0): 0 = the answer is there
};
static_assert(offsetof(QueryFunctions, get_result) == 0x28);

/// of the object GameApp.graphics
struct GraphicsOwnerFunctions {
    u8 unused_000[0x48];
    u64 step; ///< (object): once a frame on the worker of kind 1
    u8 unused_050[0x18];
    u64 write_view_row; ///< (where to, object): four floats that shift a view
};
static_assert(offsetof(GraphicsOwnerFunctions, step) == 0x48);
static_assert(offsetof(GraphicsOwnerFunctions, write_view_row) == 0x68);

/// of an InstanceSource
struct InstanceSourceFunctions {
    u8 unused_000[0x30];
    u64 model; ///< (source): the model all its objects draw
    u64 first_vertex; ///< (source)
    u64 parts; ///< (source): the list of parts
};
static_assert(offsetof(InstanceSourceFunctions, model) == 0x30);
static_assert(offsetof(InstanceSourceFunctions, first_vertex) == 0x38);
static_assert(offsetof(InstanceSourceFunctions, parts) == 0x40);

/// of a SpawnedObject
struct SpawnedObjectFunctions {
    u8 unused_000[0x38];
    u64 moved; ///< (object): right after it got a new place and direction
};
static_assert(offsetof(SpawnedObjectFunctions, moved) == 0x38);

/// of the objects the end of the scene steps
struct TickedObjectFunctions {
    u8 unused_000[0x48];
    u64 step; ///< (object, spawners, time step)
};
static_assert(offsetof(TickedObjectFunctions, step) == 0x48);

/// of a SkinPalette
struct SkinPaletteFunctions {
    u8 unused_000[0x28];
    u64 index_source; ///< (palette): the bone index array it copies
};
static_assert(offsetof(SkinPaletteFunctions, index_source) == 0x28);

/// of a DecalGroup
struct DecalGroupFunctions {
    u8 unused_000[0x50];
    u64 step; ///< (group, frame time)
};
static_assert(offsetof(DecalGroupFunctions, step) == 0x50);

/// of a CustomItem: something that draws itself
struct CustomItemFunctions {
    u8 unused_000[0x50];
    u64 prepare; ///< (item, view)
    u64 draw; ///< (item, stage, targets, view)
};
static_assert(offsetof(CustomItemFunctions, prepare) == 0x50);
static_assert(offsetof(CustomItemFunctions, draw) == 0x58);

/// of the object that gives a light volume its picture
struct ProjectorFunctions {
    u8 unused_000[0x58];
    u64 get_outputs; ///< (object, addresses of the outputs, 0, 1): below 0 = leave the light out
};
static_assert(offsetof(ProjectorFunctions, get_outputs) == 0x58);

/// of a material whose shader is chosen at the draw
struct SpecialMaterialFunctions {
    u8 unused_000[0x48];
    u64 choose_shader; ///< (where to, object, material): writes the shader's handle
};
static_assert(offsetof(SpecialMaterialFunctions, choose_shader) == 0x48);

/// of an Emitter and a TricoParticle; first those both have
struct ParticleObjectFunctions {
    u8 unused_000[0x28];
    u64 attach; ///< (object, part), with the world locked for writing
    u8 unused_030[0x20];
    u64 start; ///< (object)
    u64 stop; ///< (object): it moves too slowly or too fast
    u8 unused_060[0x10];
    u64 stop_with; ///< (object, 0): asked by a message, or after its least run time
    u8 unused_078[0x18];
    u64 slot_90; ///< (object): sent to a group by a message, and after end when it is too far away; what it does is not known
    u64 slot_98; ///< (object): for a finished command; what it does is not known
    u8 unused_0a0[0x20];
    u64 end; ///< (object, 1 = its owner lets it go, 0 = too far away)
    u8 unused_0c8[0x10];
    u64 can_set_up; ///< (object): not 0 = it may be set up now
    u64 step; ///< (object): start of its frame
};
static_assert(offsetof(ParticleObjectFunctions, attach) == 0x28);
static_assert(offsetof(ParticleObjectFunctions, start) == 0x50);
static_assert(offsetof(ParticleObjectFunctions, stop) == 0x58);
static_assert(offsetof(ParticleObjectFunctions, stop_with) == 0x70);
static_assert(offsetof(ParticleObjectFunctions, slot_90) == 0x90);
static_assert(offsetof(ParticleObjectFunctions, slot_98) == 0x98);
static_assert(offsetof(ParticleObjectFunctions, end) == 0xc0);
static_assert(offsetof(ParticleObjectFunctions, can_set_up) == 0xd8);
static_assert(offsetof(ParticleObjectFunctions, step) == 0xe0);

/// of TricoParticle.effect
struct TricoEffectFunctions {
    u8 unused_000[0x68];
    u64 set_up; ///< (effect)
    u8 unused_070[0x48];
    u64 wants_first_step; ///< (effect): not 0 = yes
    u8 unused_0c0[0x18];
    u64 slot_d8; ///< (effect): when the particle's topmost flag bit was set; what it does is not known
};
static_assert(offsetof(TricoEffectFunctions, set_up) == 0x68);
static_assert(offsetof(TricoEffectFunctions, wants_first_step) == 0xb8);
static_assert(offsetof(TricoEffectFunctions, slot_d8) == 0xd8);

/// of the objects a Trico particle message names
struct MessageTargetFunctions {
    u8 unused_000[0x68];
    u64 accepts; ///< (object, other object, 0): 0 = leave the message out
};
static_assert(offsetof(MessageTargetFunctions, accepts) == 0x68);

/// of the objects in the list of a ParticleRange
struct RangeItemFunctions {
    u8 unused_000[0x98];
    u64 step; ///< (object, time step): how many entries of the list it took
};
static_assert(offsetof(RangeItemFunctions, step) == 0x98);

} // namespace Core::Binding
