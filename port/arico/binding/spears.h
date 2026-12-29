// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: spears. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/ray_probe.h"

namespace Core::Binding {

struct SpearSet {
    u8 unused_000[0x10];
    GameArray entries; ///< SpearEntry
    GameArray mesh_hits; ///< SpearMeshHit
    GameArray direct_hits; ///< SpearDirectHit
    GameArray pull_thresholds; ///< PullThreshold
    GameArray watched; ///< addresses of RestingObject
    GameArray pending_spears; ///< PendingChange
    GameArray pending_watched; ///< PendingChange
};
static_assert(offsetof(SpearSet, entries) == 0x10);
static_assert(offsetof(SpearSet, mesh_hits) == 0x28);
static_assert(offsetof(SpearSet, direct_hits) == 0x40);
static_assert(offsetof(SpearSet, pull_thresholds) == 0x58);
static_assert(offsetof(SpearSet, watched) == 0x70);
static_assert(offsetof(SpearSet, pending_spears) == 0x88);
static_assert(offsetof(SpearSet, pending_watched) == 0xa0);

struct SpearEntry {
    u32 ray_state; ///< 0x400000: asked, no answer yet
    u32 ray_wait;
    u8 unused_008[0x8];
    RayProbe ray;
    u64 ray_tests; ///< the RayTestGroup of its flight
    u64 hang_test; ///< the ItemTestGroup of the place it sticks in
    u64 spear; ///< address of the SpearObject
    u64 stick; ///< SceneNode that holds it while it sticks
    s32 snap_frames; ///< so many more frames it jumps to its place
    u32 material_kind; ///< of the triangle it sticks in
    u8 unused_0e8[0x8];
};
static_assert(offsetof(SpearEntry, ray_state) == 0x0);
static_assert(offsetof(SpearEntry, ray_wait) == 0x4);
static_assert(offsetof(SpearEntry, ray) == 0x10);
static_assert(offsetof(SpearEntry, ray_tests) == 0xc0);
static_assert(offsetof(SpearEntry, hang_test) == 0xc8);
static_assert(offsetof(SpearEntry, spear) == 0xd0);
static_assert(offsetof(SpearEntry, stick) == 0xd8);
static_assert(offsetof(SpearEntry, snap_frames) == 0xe0);
static_assert(offsetof(SpearEntry, material_kind) == 0xe4);
static_assert(sizeof(SpearEntry) == 0xf0);

struct SpearObject {
    u8 unused_000[0x8];
    u32 references;
    u32 name; ///< interned
    u8 unused_010[0x18];
    u64 node; ///< a SceneNode
    u8 unused_030[0x4];
    u32 state_bits;
    float cast_speed; ///< forward speed from which it tests for hits
    float tip_offset;
    float ray_length_scale;
    float gpu_ray_scale;
    u64 grab_node;
    float grab_offset[3];
    u8 unused_05c[0x20];
    u8 stuck; ///< the game counts these for the play time
    u8 unused_07d[0x3];
    u64 body; ///< a RigidBody
};
static_assert(offsetof(SpearObject, references) == 0x8);
static_assert(offsetof(SpearObject, name) == 0xc);
static_assert(offsetof(SpearObject, node) == 0x28);
static_assert(offsetof(SpearObject, state_bits) == 0x34);
static_assert(offsetof(SpearObject, cast_speed) == 0x38);
static_assert(offsetof(SpearObject, tip_offset) == 0x3c);
static_assert(offsetof(SpearObject, ray_length_scale) == 0x40);
static_assert(offsetof(SpearObject, gpu_ray_scale) == 0x44);
static_assert(offsetof(SpearObject, grab_node) == 0x48);
static_assert(offsetof(SpearObject, grab_offset) == 0x50);
static_assert(offsetof(SpearObject, stuck) == 0x7c);
static_assert(offsetof(SpearObject, body) == 0x80);

/// where a spear is held
struct GrabNode {
    u8 unused_000[0x50];
    float offset[3];
};
static_assert(offsetof(GrabNode, offset) == 0x50);

struct SpearMeshHit {
    u64 spear;
    u64 node; ///< the spear's SceneNode when it hit
    u8 unused_010[0x8];
    u64 mesh; ///< the DrawItem
    u64 target_mesh; ///< the DrawItem that places the hit
};
static_assert(offsetof(SpearMeshHit, spear) == 0x0);
static_assert(offsetof(SpearMeshHit, node) == 0x8);
static_assert(offsetof(SpearMeshHit, mesh) == 0x18);
static_assert(offsetof(SpearMeshHit, target_mesh) == 0x20);
static_assert(sizeof(SpearMeshHit) == 0x28);

struct SpearDirectHit {
    u64 spear;
    u64 mesh;
    u32 triangle;
    float u;
    float v;
    u8 marks_spear;
    u8 unused_01d[0x3];
};
static_assert(offsetof(SpearDirectHit, spear) == 0x0);
static_assert(offsetof(SpearDirectHit, mesh) == 0x8);
static_assert(offsetof(SpearDirectHit, triangle) == 0x10);
static_assert(offsetof(SpearDirectHit, u) == 0x14);
static_assert(offsetof(SpearDirectHit, v) == 0x18);
static_assert(offsetof(SpearDirectHit, marks_spear) == 0x1c);
static_assert(sizeof(SpearDirectHit) == 0x20);

/// how fast a stuck spear has to move to come loose
struct PullThreshold {
    u8 unused_000[0x4];
    float speed;
    float turn_speed;
    u8 used;
    u8 unused_00d[0x3];
};
static_assert(offsetof(PullThreshold, speed) == 0x4);
static_assert(offsetof(PullThreshold, turn_speed) == 0x8);
static_assert(offsetof(PullThreshold, used) == 0xc);
static_assert(sizeof(PullThreshold) == 0x10);

/// an object that goes once it lies still
struct RestingObject {
    u8 unused_000[0xc];
    u32 name; ///< interned
    u8 unused_010[0x18];
    u64 node; ///< a SceneNode
    u8 unused_030[0x4];
    u32 rest_action; ///< 0 none, 1 goes when out of sight, 2 leaves the world
    u32 rest_test; ///< 0 by speed, 1 by the body's at_rest
    u8 unused_03c[0x4];
    u64 body; ///< a RigidBody
};
static_assert(offsetof(RestingObject, name) == 0xc);
static_assert(offsetof(RestingObject, node) == 0x28);
static_assert(offsetof(RestingObject, rest_action) == 0x34);
static_assert(offsetof(RestingObject, rest_test) == 0x38);
static_assert(offsetof(RestingObject, body) == 0x40);

/// start of an item of a ItemTestGroup
struct HangPlace {
    float position[4];
    float rotation[4];
};
static_assert(offsetof(HangPlace, position) == 0x0);
static_assert(offsetof(HangPlace, rotation) == 0x10);

struct RegionList {
    u8 unused_000[0x30];
    GameArray nodes; ///< addresses of SceneNode
};
static_assert(offsetof(RegionList, nodes) == 0x30);

/// component of an object that belongs to a region
struct RegionEntry {
    u8 unused_000[0x28];
    u64 node; ///< a SceneNode
};
static_assert(offsetof(RegionEntry, node) == 0x28);

struct InstanceBuffer {
    u8 unused_000[0x38];
    u64 group; ///< an InstanceGroup
    u32 marks; ///< bit 30: a refresh is wanted
    u8 unused_044[0x44];
    u64 sources; ///< array of MeshInstance
    u32 source_count;
};
static_assert(offsetof(InstanceBuffer, group) == 0x38);
static_assert(offsetof(InstanceBuffer, marks) == 0x40);
static_assert(offsetof(InstanceBuffer, sources) == 0x88);
static_assert(offsetof(InstanceBuffer, source_count) == 0x90);

struct MeshInstance {
    u64 mesh; ///< a DrawItem
    u32 flags;
    u8 unused_00c[0x4];
};
static_assert(offsetof(MeshInstance, mesh) == 0x0);
static_assert(offsetof(MeshInstance, flags) == 0x8);
static_assert(sizeof(MeshInstance) == 0x10);

struct ViewHolder {
    u8 unused_000[0x20];
    u64 gpu_buffer;
    u64 view; ///< a GpuView
};
static_assert(offsetof(ViewHolder, gpu_buffer) == 0x20);
static_assert(offsetof(ViewHolder, view) == 0x28);

struct GpuView {
    u8 unused_000[0x8];
    u32 references;
};
static_assert(offsetof(GpuView, references) == 0x8);

/// "answer of the game's too far or unseen test"
struct SightAnswer {
    u8 unused_000[0x50];
    float distance;
    u8 unused_054[0x84];
    float seen_part;
};
static_assert(offsetof(SightAnswer, distance) == 0x50);
static_assert(offsetof(SightAnswer, seen_part) == 0xd8);

/// "component that says whether a spear sticks in an object"
struct StickComponent {
    u8 unused_000[0x39];
    u8 stick_bits; ///< bit 3 = it does
};
static_assert(offsetof(StickComponent, stick_bits) == 0x39);

/// "holds the kinds of material spears and physics know"
struct MaterialManager {
    u8 unused_000[0x28];
    u64 library; ///< a MaterialLibrary
};
static_assert(offsetof(MaterialManager, library) == 0x28);

/// "the kinds of material by number"
struct MaterialLibrary {
    u8 unused_000[0x68];
    u64 kind_names; ///< object with functions: number to text
};
static_assert(offsetof(MaterialLibrary, kind_names) == 0x68);

} // namespace Core::Binding
