// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: world. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// the world: every update that changes objects takes its lock
struct World {
    u8 unused_000[0x24];
    u32 state_bits; ///< bit 9: hidden
    u32 node_count; ///< nodes in the world, as the last update counted them
    u8 unused_02c[0x14];
    GameArray roots; ///< addresses of SceneNode
    u8 unused_058[0x1c4];
    u32 shown;
    u8 unused_220[0x1c];
    u32 readers; ///< read lock: threads that read now
    s32 write_depth;
    u8 unused_244[0x4];
    u64 writer_thread; ///< the thread that changes the world, 0 = none
    GameArray stepped_objects; ///< addresses, gathered each frame
    GameArray carried_objects; ///< addresses of CarriedObject, gathered each frame
    GameArray updated_objects; ///< addresses of UpdatedObject, gathered each frame
    GameArray gathered_objects_a; ///< addresses, gathered for later readers
    GameArray force_fields; ///< addresses of ForceFieldComponent
    u64 active_camera; ///< the SceneCamera the scene is seen from
    u8 unused_2d0[0x8];
    u64 sound_listener; ///< the SoundListener used when the sound manager has none
    u64 settings_resource; ///< the ViewEnvironment in use or coming
    u64 old_settings_resource; ///< the ViewEnvironment that is going
    u64 settings; ///< address of the active ViewEnvironment
    u64 previous_settings; ///< address of the last frame's ViewEnvironment
    u8 unused_300[0x20];
    s32 transforms_done;
    u8 unused_324[0x4];
    u64 pending[0x1000]; ///< ring of addresses of nodes and components to finish
    u32 pending_read;
    u32 pending_written;
    u32 pending_lock;
    u8 unused_8334[0x4];
    GameArray attachments; ///< array of Attachment
};
static_assert(offsetof(World, state_bits) == 0x24);
static_assert(offsetof(World, node_count) == 0x28);
static_assert(offsetof(World, roots) == 0x40);
static_assert(offsetof(World, shown) == 0x21c);
static_assert(offsetof(World, readers) == 0x23c);
static_assert(offsetof(World, write_depth) == 0x240);
static_assert(offsetof(World, writer_thread) == 0x248);
static_assert(offsetof(World, stepped_objects) == 0x250);
static_assert(offsetof(World, carried_objects) == 0x268);
static_assert(offsetof(World, updated_objects) == 0x280);
static_assert(offsetof(World, gathered_objects_a) == 0x298);
static_assert(offsetof(World, force_fields) == 0x2b0);
static_assert(offsetof(World, active_camera) == 0x2c8);
static_assert(offsetof(World, sound_listener) == 0x2d8);
static_assert(offsetof(World, settings_resource) == 0x2e0);
static_assert(offsetof(World, old_settings_resource) == 0x2e8);
static_assert(offsetof(World, settings) == 0x2f0);
static_assert(offsetof(World, previous_settings) == 0x2f8);
static_assert(offsetof(World, transforms_done) == 0x320);
static_assert(offsetof(World, pending) == 0x328);
static_assert(offsetof(World, pending_read) == 0x8328);
static_assert(offsetof(World, pending_written) == 0x832c);
static_assert(offsetof(World, pending_lock) == 0x8330);
static_assert(offsetof(World, attachments) == 0x8338);

/// a node or component to hang on a node
struct Attachment {
    u64 target; ///< address of the node it goes to
    u64 object; ///< address of what is attached
    u32 bone;
    u8 unused_014[0x4];
};
static_assert(offsetof(Attachment, target) == 0x0);
static_assert(offsetof(Attachment, object) == 0x8);
static_assert(offsetof(Attachment, bone) == 0x10);
static_assert(sizeof(Attachment) == 0x18);

/// an object with a job of its own each frame
struct UpdatedObject {
    u8 unused_000[0x2b1];
    u8 held; ///< set: no job
};
static_assert(offsetof(UpdatedObject, held) == 0x2b1);

struct CarriedObject {
    u8 unused_000[0x238];
    u32 carried_value; ///< value of the last step
    u8 unused_23c[0x4];
    u32 value;
};
static_assert(offsetof(CarriedObject, carried_value) == 0x238);
static_assert(offsetof(CarriedObject, value) == 0x240);

/// an object updated after the animation when it changed
struct ChangedObject {
    u8 unused_000[0x24];
    u8 changed_bits; ///< bit 0: changed
    u8 unused_025[0x24b];
    u32 pending;
};
static_assert(offsetof(ChangedObject, changed_bits) == 0x24);
static_assert(offsetof(ChangedObject, pending) == 0x270);

struct WorldLayer {
    u8 unused_000[0xc];
    u32 name; ///< id in the name table
};
static_assert(offsetof(WorldLayer, name) == 0xc);

} // namespace Core::Binding
