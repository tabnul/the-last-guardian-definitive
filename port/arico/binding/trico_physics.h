// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: trico physics. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// what works on the creature and the spears, before and after the physics step
struct TricoPhysics {
    u8 unused_000[0x10];
    u64 link_set; ///< ObjectSet of LinkEntry
    u64 spear_set; ///< a SpearSet
    u64 swing_set; ///< ObjectSet of SwingEntry
    u64 push_set; ///< ObjectSet of PushEntry
    u64 field_set; ///< a FieldSet
    u64 step_set; ///< ObjectSet of StepEntry
    u64 contact_set; ///< a ContactSet
    u64 depth_set; ///< ObjectSet of DepthEntry
    u64 early_set; ///< ObjectSet; its objects step before the physics
    u64 messages; ///< queue
    u64 effects_parent; ///< new effects are made under it
};
static_assert(offsetof(TricoPhysics, link_set) == 0x10);
static_assert(offsetof(TricoPhysics, spear_set) == 0x18);
static_assert(offsetof(TricoPhysics, swing_set) == 0x20);
static_assert(offsetof(TricoPhysics, push_set) == 0x28);
static_assert(offsetof(TricoPhysics, field_set) == 0x30);
static_assert(offsetof(TricoPhysics, step_set) == 0x38);
static_assert(offsetof(TricoPhysics, contact_set) == 0x40);
static_assert(offsetof(TricoPhysics, depth_set) == 0x48);
static_assert(offsetof(TricoPhysics, early_set) == 0x50);
static_assert(offsetof(TricoPhysics, messages) == 0x58);
static_assert(offsetof(TricoPhysics, effects_parent) == 0x60);

/// a list of objects and the changes that wait for it
struct ObjectSet {
    u8 unused_000[0xc];
    u32 name; ///< interned
    GameArray entries;
    GameArray pending; ///< PendingChange; of the link set: addresses
};
static_assert(offsetof(ObjectSet, name) == 0xc);
static_assert(offsetof(ObjectSet, entries) == 0x10);
static_assert(offsetof(ObjectSet, pending) == 0x28);

struct PendingChange {
    u32 add; ///< 0: the object leaves the list
    u8 unused_004[0x4];
    u64 object;
};
static_assert(offsetof(PendingChange, add) == 0x0);
static_assert(offsetof(PendingChange, object) == 0x8);
static_assert(sizeof(PendingChange) == 0x10);

struct ContactSet {
    u8 unused_000[0x10];
    GameArray entries; ///< addresses of ContactEntry
    u64 messages; ///< queue of ContactMessage
    GameArray pending; ///< PendingChange
};
static_assert(offsetof(ContactSet, entries) == 0x10);
static_assert(offsetof(ContactSet, messages) == 0x28);
static_assert(offsetof(ContactSet, pending) == 0x30);

/// a body whose speed is limited after a hit
struct ContactEntry {
    u8 unused_000[0x28];
    u64 node; ///< a SceneNode
    u8 unused_030[0x4];
    u8 state_bits; ///< bit 0: no limit
    u8 unused_035[0x7];
    float speed_limit;
    float turn_limit;
    float peak_speed; ///< of the hits
    s32 contact_count;
    u8 unused_04c[0x4];
    u64 body; ///< a RigidBody
};
static_assert(offsetof(ContactEntry, node) == 0x28);
static_assert(offsetof(ContactEntry, state_bits) == 0x34);
static_assert(offsetof(ContactEntry, speed_limit) == 0x3c);
static_assert(offsetof(ContactEntry, turn_limit) == 0x40);
static_assert(offsetof(ContactEntry, peak_speed) == 0x44);
static_assert(offsetof(ContactEntry, contact_count) == 0x48);
static_assert(offsetof(ContactEntry, body) == 0x50);

struct ContactMessage {
    u8 unused_000[0xc];
    u32 kind;
    u32 body_name; ///< interned
    u8 unused_014[0x4];
    u64 other_body; ///< a RigidBody
    u8 unused_020[0x90];
    float velocity[4];
};
static_assert(offsetof(ContactMessage, kind) == 0xc);
static_assert(offsetof(ContactMessage, body_name) == 0x10);
static_assert(offsetof(ContactMessage, other_body) == 0x18);
static_assert(offsetof(ContactMessage, velocity) == 0xb0);

struct MessageHandler {
    u32 kind;
    u8 unused_004[0x4];
    u64 function;
};
static_assert(offsetof(MessageHandler, kind) == 0x0);
static_assert(offsetof(MessageHandler, function) == 0x8);
static_assert(sizeof(MessageHandler) == 0x10);

/// a link as its set keeps it
struct LinkEntry {
    u64 link; ///< a LinkObject
    u64 second_body;
    u64 first_body;
    u8 unused_018[0x8];
    float local_matrix[0x10]; ///< place of the second end in the first one
};
static_assert(offsetof(LinkEntry, link) == 0x0);
static_assert(offsetof(LinkEntry, second_body) == 0x8);
static_assert(offsetof(LinkEntry, first_body) == 0x10);
static_assert(offsetof(LinkEntry, local_matrix) == 0x20);
static_assert(sizeof(LinkEntry) == 0x60);
/// entries of the table of body parts a spear can stick in, each a LinkEntry
inline constexpr u64 BodyPartEntries = 12;

/// holds one body at a place of another
struct LinkObject {
    u8 unused_000[0x28];
    u64 node; ///< SceneNode of the second end
    u32 enabled;
    u32 state_bits; ///< bit 0: off
    u64 first_body; ///< a RigidBody
    u64 second_body;
};
static_assert(offsetof(LinkObject, node) == 0x28);
static_assert(offsetof(LinkObject, enabled) == 0x30);
static_assert(offsetof(LinkObject, state_bits) == 0x34);
static_assert(offsetof(LinkObject, first_body) == 0x38);
static_assert(offsetof(LinkObject, second_body) == 0x40);

/// a part that swings on a spring
struct SwingEntry {
    u8 unused_000[0x20];
    u32 marks; ///< bit 0: its turn is still to be computed
    u8 unused_024[0x4];
    u64 node; ///< a SceneNode
    u32 enabled;
    u8 unused_034[0x68];
    u32 state_bits; ///< bit 0: not active
    u8 unused_0a0[0x4];
    float length; ///< now
    u8 unused_0a8[0x4];
    float effect_height;
    float rest_length;
    u8 unused_0b4[0xc];
    u64 trail_component;
    u8 unused_0c8[0x18];
    u32 settle_block; ///< not 0: it may not settle
    u32 curve_on;
    u8 unused_0e8[0x38];
    u32 flags; ///< 1 held, 2 no curve, 4 no stretch effect, 8 second damping too, 0x20 trail, 0x40 burst
    float range;
    u8 unused_128[0xc];
    float range_middle;
    float damping_factor;
    u8 unused_13c[0x4];
    float curve_place;
    float curve_second_damping;
    float curve_first_damping;
    u8 unused_14c[0x4];
    float rotation[4];
    float turned_rotation[4];
    u32 turn_axis_kind;
    float turn_low;
    float turn_high;
    u8 unused_17c[0x14];
    float axis[4];
    float unit_axis[4];
    u8 unused_1b0[0x10];
    float effect_strength;
    float effect_argument;
    float burst_speed; ///< from here on the burst effect starts
    float full_burst_speed;
    u8 unused_1d0[0x4];
    u32 burst_name; ///< interned
    u32 full_burst_name; ///< from full_burst_speed on
    u8 unused_1dc[0x4];
    float stretch;
    u32 dampings_kept; ///< kept_first_damping and kept_second_damping are filled
    float kept_first_damping; ///< the body's own, put back after the step
    float kept_second_damping;
    u32 measured; ///< the fields from here to the body are of this frame
    float frame_range;
    float frame_stretch;
    float middle_offset;
    float half_span;
    float curve_ratio;
    float curve_start;
    float curve_end;
    u64 body; ///< a RigidBody
};
static_assert(offsetof(SwingEntry, marks) == 0x20);
static_assert(offsetof(SwingEntry, node) == 0x28);
static_assert(offsetof(SwingEntry, enabled) == 0x30);
static_assert(offsetof(SwingEntry, state_bits) == 0x9c);
static_assert(offsetof(SwingEntry, length) == 0xa4);
static_assert(offsetof(SwingEntry, effect_height) == 0xac);
static_assert(offsetof(SwingEntry, rest_length) == 0xb0);
static_assert(offsetof(SwingEntry, trail_component) == 0xc0);
static_assert(offsetof(SwingEntry, settle_block) == 0xe0);
static_assert(offsetof(SwingEntry, curve_on) == 0xe4);
static_assert(offsetof(SwingEntry, flags) == 0x120);
static_assert(offsetof(SwingEntry, range) == 0x124);
static_assert(offsetof(SwingEntry, range_middle) == 0x134);
static_assert(offsetof(SwingEntry, damping_factor) == 0x138);
static_assert(offsetof(SwingEntry, curve_place) == 0x140);
static_assert(offsetof(SwingEntry, curve_second_damping) == 0x144);
static_assert(offsetof(SwingEntry, curve_first_damping) == 0x148);
static_assert(offsetof(SwingEntry, rotation) == 0x150);
static_assert(offsetof(SwingEntry, turned_rotation) == 0x160);
static_assert(offsetof(SwingEntry, turn_axis_kind) == 0x170);
static_assert(offsetof(SwingEntry, turn_low) == 0x174);
static_assert(offsetof(SwingEntry, turn_high) == 0x178);
static_assert(offsetof(SwingEntry, axis) == 0x190);
static_assert(offsetof(SwingEntry, unit_axis) == 0x1a0);
static_assert(offsetof(SwingEntry, effect_strength) == 0x1c0);
static_assert(offsetof(SwingEntry, effect_argument) == 0x1c4);
static_assert(offsetof(SwingEntry, burst_speed) == 0x1c8);
static_assert(offsetof(SwingEntry, full_burst_speed) == 0x1cc);
static_assert(offsetof(SwingEntry, burst_name) == 0x1d4);
static_assert(offsetof(SwingEntry, full_burst_name) == 0x1d8);
static_assert(offsetof(SwingEntry, stretch) == 0x1e0);
static_assert(offsetof(SwingEntry, dampings_kept) == 0x1e4);
static_assert(offsetof(SwingEntry, kept_first_damping) == 0x1e8);
static_assert(offsetof(SwingEntry, kept_second_damping) == 0x1ec);
static_assert(offsetof(SwingEntry, measured) == 0x1f0);
static_assert(offsetof(SwingEntry, frame_range) == 0x1f4);
static_assert(offsetof(SwingEntry, frame_stretch) == 0x1f8);
static_assert(offsetof(SwingEntry, middle_offset) == 0x1fc);
static_assert(offsetof(SwingEntry, half_span) == 0x200);
static_assert(offsetof(SwingEntry, curve_ratio) == 0x204);
static_assert(offsetof(SwingEntry, curve_start) == 0x208);
static_assert(offsetof(SwingEntry, curve_end) == 0x20c);
static_assert(offsetof(SwingEntry, body) == 0x210);

/// shows an object's children one after another
struct ChildCycler {
    u8 unused_000[0x28];
    u64 node; ///< a SceneNode
    u8 unused_030[0x4];
    u32 at_end; ///< 1: the object goes, 2: from the start again
    float time; ///< negative: start again
    s32 step;
};
static_assert(offsetof(ChildCycler, node) == 0x28);
static_assert(offsetof(ChildCycler, at_end) == 0x34);
static_assert(offsetof(ChildCycler, time) == 0x38);
static_assert(offsetof(ChildCycler, step) == 0x3c);

/// pushes a body at a point
struct PushEntry {
    u8 unused_000[0x28];
    u64 node; ///< a SceneNode
    u32 enabled;
    u32 state_bits; ///< 0x40000: has pushed
    u8 unused_038[0x28];
    float direction[4];
    u8 unused_070[0x10];
    float strength_factor;
    u8 unused_084[0x6c];
    float strength;
    float highest_strength; ///< negative: no limit
    float last_strength;
    u8 unused_0fc[0x4];
    float local_point[4];
    u64 body; ///< a RigidBody
};
static_assert(offsetof(PushEntry, node) == 0x28);
static_assert(offsetof(PushEntry, enabled) == 0x30);
static_assert(offsetof(PushEntry, state_bits) == 0x34);
static_assert(offsetof(PushEntry, direction) == 0x60);
static_assert(offsetof(PushEntry, strength_factor) == 0x80);
static_assert(offsetof(PushEntry, strength) == 0xf0);
static_assert(offsetof(PushEntry, highest_strength) == 0xf4);
static_assert(offsetof(PushEntry, last_strength) == 0xf8);
static_assert(offsetof(PushEntry, local_point) == 0x100);
static_assert(offsetof(PushEntry, body) == 0x110);

/// a push on its way to the physics side
struct PushRecord {
    u64 body;
    u8 unused_008[0x8];
    float force[4];
    float point[4];
};
static_assert(offsetof(PushRecord, body) == 0x0);
static_assert(offsetof(PushRecord, force) == 0x10);
static_assert(offsetof(PushRecord, point) == 0x20);
static_assert(sizeof(PushRecord) == 0x30);

/// common start of what is queued for the physics side
struct PhysicsCommand {
    u64 functions;
    u32 kind;
    u32 byte_count;
    u32 name; ///< interned, of the body
    u8 unused_014[0x2c];
    u32 action;
};
static_assert(offsetof(PhysicsCommand, functions) == 0x0);
static_assert(offsetof(PhysicsCommand, kind) == 0x8);
static_assert(offsetof(PhysicsCommand, byte_count) == 0xc);
static_assert(offsetof(PhysicsCommand, name) == 0x10);
static_assert(offsetof(PhysicsCommand, action) == 0x40);

/// a PhysicsCommand
struct PushCommand {
    u64 functions;
    u32 kind;
    u32 byte_count;
    u32 name; ///< interned, of the body
    u8 unused_014[0xc];
    float force[4];
    float point[4];
};
static_assert(offsetof(PushCommand, functions) == 0x0);
static_assert(offsetof(PushCommand, kind) == 0x8);
static_assert(offsetof(PushCommand, byte_count) == 0xc);
static_assert(offsetof(PushCommand, name) == 0x10);
static_assert(offsetof(PushCommand, force) == 0x20);
static_assert(offsetof(PushCommand, point) == 0x30);
static_assert(sizeof(PushCommand) == 0x40);

/// a PhysicsCommand
struct LinkCommand {
    u64 functions;
    u32 kind;
    u32 byte_count;
    u32 name; ///< interned, of the body
    u32 second_name; ///< interned
    u8 unused_018[0x8];
    float matrix[0x10];
};
static_assert(offsetof(LinkCommand, functions) == 0x0);
static_assert(offsetof(LinkCommand, kind) == 0x8);
static_assert(offsetof(LinkCommand, byte_count) == 0xc);
static_assert(offsetof(LinkCommand, name) == 0x10);
static_assert(offsetof(LinkCommand, second_name) == 0x14);
static_assert(offsetof(LinkCommand, matrix) == 0x20);
static_assert(sizeof(LinkCommand) == 0x60);

/// bytes of a PhysicsCommand that ends after its names
inline constexpr u32 NameCommandBytes = offsetof(LinkCommand, matrix);
/// bytes of a PhysicsCommand with an action
inline constexpr u32 ActionCommandBytes = 0x50;

struct FieldSet {
    u8 unused_000[0x10];
    GameArray targets; ///< addresses of FieldTarget
    GameArray fields; ///< ForceField
    GameArray pending; ///< PendingChange
    GameArray new_fields; ///< ForceField
};
static_assert(offsetof(FieldSet, targets) == 0x10);
static_assert(offsetof(FieldSet, fields) == 0x28);
static_assert(offsetof(FieldSet, pending) == 0x40);
static_assert(offsetof(FieldSet, new_fields) == 0x58);

/// a body the force fields work on
struct FieldTarget {
    u8 unused_000[0x28];
    u64 node; ///< a SceneNode
    u8 unused_030[0x4];
    u8 state_bits; ///< bit 0: off
    u8 unused_035[0x3];
    float push_factor;
    u8 unused_03c[0x4];
    float local_point[3];
    u8 unused_04c[0x4];
    u64 body; ///< a RigidBody
};
static_assert(offsetof(FieldTarget, node) == 0x28);
static_assert(offsetof(FieldTarget, state_bits) == 0x34);
static_assert(offsetof(FieldTarget, push_factor) == 0x38);
static_assert(offsetof(FieldTarget, local_point) == 0x40);
static_assert(offsetof(FieldTarget, body) == 0x50);

struct ForceField {
    u32 shape; ///< 0 sphere, 1 box, 2 cylinder, 3 cone
    float size[3]; ///< [0] is the radius of a sphere or cylinder, [1] half the height of a cylinder; of a cone [0] and [2] are its axis
    float turn; ///< of a box, in radians; of a cone its radius
    float cone_height;
    float cone_angle; ///< degrees
    u32 direction_kind; ///< 0 fixed, 1 flat along the axis, 2 away from the centre, 3 the same but flat, 4 the same within the angles
    float direction[3];
    float low_angle;
    float high_angle;
    float strength;
    u8 unused_038[0x8];
    float centre[4];
    float axis[4];
    u8 unused_060[0x8];
    float edge_strength;
    float time_left;
    float start_delay;
    u8 unused_074[0xc];
};
static_assert(offsetof(ForceField, shape) == 0x0);
static_assert(offsetof(ForceField, size) == 0x4);
static_assert(offsetof(ForceField, turn) == 0x10);
static_assert(offsetof(ForceField, cone_height) == 0x14);
static_assert(offsetof(ForceField, cone_angle) == 0x18);
static_assert(offsetof(ForceField, direction_kind) == 0x1c);
static_assert(offsetof(ForceField, direction) == 0x20);
static_assert(offsetof(ForceField, low_angle) == 0x2c);
static_assert(offsetof(ForceField, high_angle) == 0x30);
static_assert(offsetof(ForceField, strength) == 0x34);
static_assert(offsetof(ForceField, centre) == 0x40);
static_assert(offsetof(ForceField, axis) == 0x50);
static_assert(offsetof(ForceField, edge_strength) == 0x68);
static_assert(offsetof(ForceField, time_left) == 0x6c);
static_assert(offsetof(ForceField, start_delay) == 0x70);
static_assert(sizeof(ForceField) == 0x80);

struct StepEntry {
    u8 unused_000[0x28];
    u64 node; ///< a SceneNode
    u8 unused_030[0x4];
    u32 parent_count; ///< how deep the node hangs; the set is kept in that order
};
static_assert(offsetof(StepEntry, node) == 0x28);
static_assert(offsetof(StepEntry, parent_count) == 0x34);

struct DepthEntry {
    u8 unused_000[0x38];
    u32 depth; ///< how many entries it hangs on; the set is kept in that order
    u8 unused_03c[0x14];
    u64 parent_node; ///< the SceneNode it hangs on
};
static_assert(offsetof(DepthEntry, depth) == 0x38);
static_assert(offsetof(DepthEntry, parent_node) == 0x50);

struct Constraint {
    u8 unused_000[0x38];
    u32 kind; ///< 4 and 5: one target, 6: three
    u8 unused_03c[0x44];
    u64 targets[3];
};
static_assert(offsetof(Constraint, kind) == 0x38);
static_assert(offsetof(Constraint, targets) == 0x80);

struct ConstraintComponent {
    u8 unused_000[0x60];
    u64 constraint;
};
static_assert(offsetof(ConstraintComponent, constraint) == 0x60);

/// component of a joint that can break
struct BreakableJoint {
    u8 unused_000[0x34];
    u8 state_bits; ///< bit 0: broken
    u8 unused_035[0x3];
    u64 hold; ///< 0: it no longer holds
};
static_assert(offsetof(BreakableJoint, state_bits) == 0x34);
static_assert(offsetof(BreakableJoint, hold) == 0x38);

/// "component that carries the trail effect of a swing"
struct TrailComponent {
    u8 unused_000[0x40];
    u64 trail;
};
static_assert(offsetof(TrailComponent, trail) == 0x40);

/// "component that starts an effect"
struct EffectPart {
    u8 unused_000[0x34];
    u32 start_wanted;
};
static_assert(offsetof(EffectPart, start_wanted) == 0x34);

/// "the burst effect object"
struct BurstEffect {
    u8 unused_000[0x280];
    u8 start_bits; ///< bit 0 set by us before it starts
};
static_assert(offsetof(BurstEffect, start_bits) == 0x280);

} // namespace Core::Binding
