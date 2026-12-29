// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: particles. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// sums the pushes of the receivers near it
struct WindSource {
    u8 unused_000[0x28];
    u64 node; ///< address of its SceneNode
    u32 enabled;
    u32 wind_flags; ///< 0x7f and 0x780: the receivers it takes, 0x1000: adds its own motion, 0x2000: off, 0x10000: gusts
    u8 unused_038[0x8];
    float local_point[3];
    u8 unused_04c[0x4];
    float radius;
    u8 unused_054[0xc];
    float force[4];
    float direction[4];
    float strength;
    float highest_strength; ///< 0: no limit
    float gust_level;
    float gust_rise_rate;
    float gust_fall_rate;
    float gust_scale;
    float highest_gust;
    u32 receiver_flags_seen;
    float last_position[4];
    float motion_scale;
    u8 unused_0b4[0x4];
    GameArray excluded_names; ///< u32 name ids of receivers
};
static_assert(offsetof(WindSource, node) == 0x28);
static_assert(offsetof(WindSource, enabled) == 0x30);
static_assert(offsetof(WindSource, wind_flags) == 0x34);
static_assert(offsetof(WindSource, local_point) == 0x40);
static_assert(offsetof(WindSource, radius) == 0x50);
static_assert(offsetof(WindSource, force) == 0x60);
static_assert(offsetof(WindSource, direction) == 0x70);
static_assert(offsetof(WindSource, strength) == 0x80);
static_assert(offsetof(WindSource, highest_strength) == 0x84);
static_assert(offsetof(WindSource, gust_level) == 0x88);
static_assert(offsetof(WindSource, gust_rise_rate) == 0x8c);
static_assert(offsetof(WindSource, gust_fall_rate) == 0x90);
static_assert(offsetof(WindSource, gust_scale) == 0x94);
static_assert(offsetof(WindSource, highest_gust) == 0x98);
static_assert(offsetof(WindSource, receiver_flags_seen) == 0x9c);
static_assert(offsetof(WindSource, last_position) == 0xa0);
static_assert(offsetof(WindSource, motion_scale) == 0xb0);
static_assert(offsetof(WindSource, excluded_names) == 0xb8);

struct Particle {
    float position[4]; ///< [3] = rotation
    float previous_position[4];
    float velocity[4]; ///< [3] = spin
    u32 colour;
    u8 unused_034[0x4];
    float size; ///< half of the wanted size
    float age; ///< seconds
    float lifetime; ///< seconds
    s32 next; ///< the next one in its list (live or free), -1 = end
    u8 unused_048[0x8];
};
static_assert(offsetof(Particle, position) == 0x0);
static_assert(offsetof(Particle, previous_position) == 0x10);
static_assert(offsetof(Particle, velocity) == 0x20);
static_assert(offsetof(Particle, colour) == 0x30);
static_assert(offsetof(Particle, size) == 0x38);
static_assert(offsetof(Particle, age) == 0x3c);
static_assert(offsetof(Particle, lifetime) == 0x40);
static_assert(offsetof(Particle, next) == 0x44);
static_assert(sizeof(Particle) == 0x50);

/// one for each particle
struct TurbulenceState {
    float offset[4];
    float first_amount[4];
    float second_amount[4];
    float first_rate[4];
    float second_rate[4];
    float first_phase[4];
    float second_phase[4];
};
static_assert(offsetof(TurbulenceState, offset) == 0x0);
static_assert(offsetof(TurbulenceState, first_amount) == 0x10);
static_assert(offsetof(TurbulenceState, second_amount) == 0x20);
static_assert(offsetof(TurbulenceState, first_rate) == 0x30);
static_assert(offsetof(TurbulenceState, second_rate) == 0x40);
static_assert(offsetof(TurbulenceState, first_phase) == 0x50);
static_assert(offsetof(TurbulenceState, second_phase) == 0x60);
static_assert(sizeof(TurbulenceState) == 0x70);

/// which pictures of the texture sheet a particle got
struct FramePick {
    u16 first;
    u16 second;
};
static_assert(offsetof(FramePick, first) == 0x0);
static_assert(offsetof(FramePick, second) == 0x2);
static_assert(sizeof(FramePick) == 0x4);

/// the particles of one Emitter
struct ParticleSystem {
    u8 unused_000[0x28];
    u64 object; ///< 0 = not attached yet
    u8 unused_030[0x8];
    u64 particles; ///< address of the first Particle
    u64 motion_rows; ///< 0x30 bytes a particle
    u64 turbulence; ///< address of the first TurbulenceState, 0 = none
    u8 unused_050[0x8];
    u32 probe_command_kind; ///< from here the body of the RayProbeCommand it sends
    u32 probe_command_size;
    u64 collision_probes; ///< address of the first RayProbe
    u32 collision_probe_count;
    u32 probe_settings[4];
    u8 unused_07c[0x4];
    u32 collision_probe_capacity;
    u8 unused_084[0x4];
    u64 frame_picks; ///< address of the first FramePick, 0 = none
    u64 frame_pairs; ///< 8 bytes a particle
    u64 batch_holder; ///< the ParticleBatchHolder, 0 = none
    u32 cleared_count;
    u32 capacity;
    u32 alive_count;
    s32 first_live; ///< -1 = none
    s32 first_free; ///< -1 = none
    float spawn_rest; ///< part of a particle left over from the last frame
    float time; ///< since it started
    float duration;
};
static_assert(offsetof(ParticleSystem, object) == 0x28);
static_assert(offsetof(ParticleSystem, particles) == 0x38);
static_assert(offsetof(ParticleSystem, motion_rows) == 0x40);
static_assert(offsetof(ParticleSystem, turbulence) == 0x48);
static_assert(offsetof(ParticleSystem, probe_command_kind) == 0x58);
static_assert(offsetof(ParticleSystem, probe_command_size) == 0x5c);
static_assert(offsetof(ParticleSystem, collision_probes) == 0x60);
static_assert(offsetof(ParticleSystem, collision_probe_count) == 0x68);
static_assert(offsetof(ParticleSystem, probe_settings) == 0x6c);
static_assert(offsetof(ParticleSystem, collision_probe_capacity) == 0x80);
static_assert(offsetof(ParticleSystem, frame_picks) == 0x88);
static_assert(offsetof(ParticleSystem, frame_pairs) == 0x90);
static_assert(offsetof(ParticleSystem, batch_holder) == 0x98);
static_assert(offsetof(ParticleSystem, cleared_count) == 0xa0);
static_assert(offsetof(ParticleSystem, capacity) == 0xa4);
static_assert(offsetof(ParticleSystem, alive_count) == 0xa8);
static_assert(offsetof(ParticleSystem, first_live) == 0xac);
static_assert(offsetof(ParticleSystem, first_free) == 0xb0);
static_assert(offsetof(ParticleSystem, spawn_rest) == 0xb4);
static_assert(offsetof(ParticleSystem, time) == 0xb8);
static_assert(offsetof(ParticleSystem, duration) == 0xbc);

/// a SceneNode that makes particles
struct Emitter {
    u8 unused_000[0x238];
    u64 next; ///< the next one in its list
    u8 unused_240[0x8];
    /// bit 0 = no time window, bit 1 = all at once, bit 3 = starts itself, bit 4 = mirror every second particle, bit 6 = wants a
    /// batch holder, bit 7 = velocity turns with the emitter, bit 8 = full rate at once, bit 9 = takes the force fields
    u32 flags;
    float rate; ///< particles a second
    float spawn_chance;
    float duration;
    float max_speed;
    float damping;
    u8 unused_260[0x8];
    float life;
    float life_range; ///< random part added to life
    u8 unused_270[0x80];
    u64 shape; ///< the SpawnShape
    u64 frame_sheet; ///< the FrameSheet, 0 = none
    u64 turbulence_part; ///< 0 = none
    u64 collision_part; ///< the CollisionPart, 0 = none
    u64 transform; ///< the EmitterTransform
    u64 system; ///< the ParticleSystem
    u64 drawer; ///< the ParticleDrawer
    u32 command; ///< 0 = none; what the next step has to do
    u32 state; ///< bit 0 = started, bit 1 = running, bit 2 = stopped, bit 3 = keeps looping
};
static_assert(offsetof(Emitter, next) == 0x238);
static_assert(offsetof(Emitter, flags) == 0x248);
static_assert(offsetof(Emitter, rate) == 0x24c);
static_assert(offsetof(Emitter, spawn_chance) == 0x250);
static_assert(offsetof(Emitter, duration) == 0x254);
static_assert(offsetof(Emitter, max_speed) == 0x258);
static_assert(offsetof(Emitter, damping) == 0x25c);
static_assert(offsetof(Emitter, life) == 0x268);
static_assert(offsetof(Emitter, life_range) == 0x26c);
static_assert(offsetof(Emitter, shape) == 0x2f0);
static_assert(offsetof(Emitter, frame_sheet) == 0x2f8);
static_assert(offsetof(Emitter, turbulence_part) == 0x300);
static_assert(offsetof(Emitter, collision_part) == 0x308);
static_assert(offsetof(Emitter, transform) == 0x310);
static_assert(offsetof(Emitter, system) == 0x318);
static_assert(offsetof(Emitter, drawer) == 0x320);
static_assert(offsetof(Emitter, command) == 0x328);
static_assert(offsetof(Emitter, state) == 0x32c);

/// what the parts of an Emitter share
struct EmitterPart {
    u8 unused_000[0x20];
    u32 dirty_bits;
};
static_assert(offsetof(EmitterPart, dirty_bits) == 0x20);

/// where and how the particles start
struct SpawnShape {
    u8 unused_000[0x20];
    u32 dirty_bits;
    u32 kind; ///< 0 to 5
    float centre[3];
    float direction[3];
    float cone_angle;
    float cone_range;
    float speed;
    float speed_range; ///< random part added to speed; the other ranges are the same
    float rotation; ///< degrees
    float rotation_range;
    float spin;
    float spin_range;
    float size;
    float size_range;
    float gravity[3];
    u32 colour;
    u8 unused_078[0x4];
    float extents[4]; ///< a ball's radius, half a box, a line, or a patch's normal with half its side in [3]
};
static_assert(offsetof(SpawnShape, dirty_bits) == 0x20);
static_assert(offsetof(SpawnShape, kind) == 0x24);
static_assert(offsetof(SpawnShape, centre) == 0x28);
static_assert(offsetof(SpawnShape, direction) == 0x34);
static_assert(offsetof(SpawnShape, cone_angle) == 0x40);
static_assert(offsetof(SpawnShape, cone_range) == 0x44);
static_assert(offsetof(SpawnShape, speed) == 0x48);
static_assert(offsetof(SpawnShape, speed_range) == 0x4c);
static_assert(offsetof(SpawnShape, rotation) == 0x50);
static_assert(offsetof(SpawnShape, rotation_range) == 0x54);
static_assert(offsetof(SpawnShape, spin) == 0x58);
static_assert(offsetof(SpawnShape, spin_range) == 0x5c);
static_assert(offsetof(SpawnShape, size) == 0x60);
static_assert(offsetof(SpawnShape, size_range) == 0x64);
static_assert(offsetof(SpawnShape, gravity) == 0x68);
static_assert(offsetof(SpawnShape, colour) == 0x74);
static_assert(offsetof(SpawnShape, extents) == 0x7c);

/// the pictures of an animated particle
struct FrameSheet {
    u8 unused_000[0x20];
    u32 dirty_bits;
    u32 first_count;
    u32 second_count;
};
static_assert(offsetof(FrameSheet, dirty_bits) == 0x20);
static_assert(offsetof(FrameSheet, first_count) == 0x24);
static_assert(offsetof(FrameSheet, second_count) == 0x28);

/// asks for collision probes
struct CollisionPart {
    u8 unused_000[0x24];
    u32 active_bits; ///< bit 0 = active
    u8 unused_028[0x4];
    float chance; ///< of a particle to get a probe
};
static_assert(offsetof(CollisionPart, active_bits) == 0x24);
static_assert(offsetof(CollisionPart, chance) == 0x2c);

struct EmitterTransform {
    u8 unused_000[0x20];
    u32 dirty_bits; ///< bit 6 = not taken over by the batch holder yet
    u8 unused_024[0xc];
    float position[4];
    float rotation[4];
    float scale[4];
};
static_assert(offsetof(EmitterTransform, dirty_bits) == 0x20);
static_assert(offsetof(EmitterTransform, position) == 0x30);
static_assert(offsetof(EmitterTransform, rotation) == 0x40);
static_assert(offsetof(EmitterTransform, scale) == 0x50);

struct ParticleBatchHolder {
    float matrix[0x10];
    float inverse_matrix[0x10];
    u64 box_holder; ///< the BoxHolder, 0 = none
    u64 part; ///< counted reference
};
static_assert(offsetof(ParticleBatchHolder, matrix) == 0x0);
static_assert(offsetof(ParticleBatchHolder, inverse_matrix) == 0x40);
static_assert(offsetof(ParticleBatchHolder, box_holder) == 0x80);
static_assert(offsetof(ParticleBatchHolder, part) == 0x88);
static_assert(sizeof(ParticleBatchHolder) == 0x90);

struct BoxHolder {
    u8 unused_000[0x68];
    u64 box; ///< the BoxNode
};
static_assert(offsetof(BoxHolder, box) == 0x68);

struct BoxNode {
    u8 unused_000[0x20];
    u8 dirty_bits; ///< bit 0 = moved
    u8 unused_021[0x1f];
    float position[4];
    float rotation[4];
    u8 unused_060[0x70];
    float half_extents[4];
};
static_assert(offsetof(BoxNode, dirty_bits) == 0x20);
static_assert(offsetof(BoxNode, position) == 0x40);
static_assert(offsetof(BoxNode, rotation) == 0x50);
static_assert(offsetof(BoxNode, half_extents) == 0xd0);

/// the draw part of an Emitter
struct ParticleDrawer {
    u8 unused_000[0x28];
    u64 object; ///< 0 = not attached yet
    u8 unused_030[0x8];
    u8 changed_bits; ///< bit 0 = changed
    u8 unused_039[0x2f];
    u64 batches; ///< address of a list of MeshPart addresses
    u8 unused_070[0x10];
    u64 slot_80; ///< a counted object that is let go when the emitter starts; what it is is not known
};
static_assert(offsetof(ParticleDrawer, object) == 0x28);
static_assert(offsetof(ParticleDrawer, changed_bits) == 0x38);
static_assert(offsetof(ParticleDrawer, batches) == 0x68);
static_assert(offsetof(ParticleDrawer, slot_80) == 0x80);

struct ForceFieldComponent {
    u8 unused_000[0x28];
    u64 object; ///< the SceneNode it belongs to
    u8 unused_030[0x10];
    float strength[3];
    u8 unused_04c[0x4];
    float centre[3];
    u8 unused_05c[0x4];
    float inner_radius;
    float edge_width; ///< the strength falls to 0 over this
};
static_assert(offsetof(ForceFieldComponent, object) == 0x28);
static_assert(offsetof(ForceFieldComponent, strength) == 0x40);
static_assert(offsetof(ForceFieldComponent, centre) == 0x50);
static_assert(offsetof(ForceFieldComponent, inner_radius) == 0x60);
static_assert(offsetof(ForceFieldComponent, edge_width) == 0x64);

/// steps the live emitters
struct ParticleManager {
    u64 store; ///< the ParticleStore
    u64 mutex;
    u32 mutex_held;
    u8 unused_014[0x4];
    u64 incoming; ///< list of the new emitters
    u64 released; ///< list of the emitters that are to go
    u64 live; ///< list of the live emitters
    GameArray live_emitters;
    u32 live_count;
    u32 incoming_lock;
};
static_assert(offsetof(ParticleManager, store) == 0x0);
static_assert(offsetof(ParticleManager, mutex) == 0x8);
static_assert(offsetof(ParticleManager, mutex_held) == 0x10);
static_assert(offsetof(ParticleManager, incoming) == 0x18);
static_assert(offsetof(ParticleManager, released) == 0x20);
static_assert(offsetof(ParticleManager, live) == 0x28);
static_assert(offsetof(ParticleManager, live_emitters) == 0x30);
static_assert(offsetof(ParticleManager, live_count) == 0x48);
static_assert(offsetof(ParticleManager, incoming_lock) == 0x4c);

/// the buffers the particles are drawn from, two of each
struct ParticleStore {
    u64 buffers[2]; ///< addresses of ParticleBuffer
    u64 second_buffers[2];
    GameArray pending;
    GameArray second_pending;
    u32 lock;
    s32 front_index;
    u32 running; ///< 0 while the time stands still
};
static_assert(offsetof(ParticleStore, buffers) == 0x0);
static_assert(offsetof(ParticleStore, second_buffers) == 0x10);
static_assert(offsetof(ParticleStore, pending) == 0x20);
static_assert(offsetof(ParticleStore, second_pending) == 0x38);
static_assert(offsetof(ParticleStore, lock) == 0x50);
static_assert(offsetof(ParticleStore, front_index) == 0x54);
static_assert(offsetof(ParticleStore, running) == 0x58);

struct ParticleBuffer {
    u8 unused_000[0x48];
    u64 fixed_slots[3]; ///< addresses of RenderSlot
    GameArray slots; ///< addresses of RenderSlot
};
static_assert(offsetof(ParticleBuffer, fixed_slots) == 0x48);
static_assert(offsetof(ParticleBuffer, slots) == 0x60);

struct RenderSlot {
    u8 unused_000[0x40];
    u32 state; ///< 1 and 2 = in use
    u8 unused_044[0x4];
    u32 used_count;
    u8 unused_04c[0x34];
    u8 state_bits; ///< bit 1 = emptied
};
static_assert(offsetof(RenderSlot, state) == 0x40);
static_assert(offsetof(RenderSlot, used_count) == 0x48);
static_assert(offsetof(RenderSlot, state_bits) == 0x80);

/// what waits in ParticleStore::pending
struct PendingParticles {
    u8 unused_000[0x50];
};
static_assert(sizeof(PendingParticles) == 0x50);

/// an entry of the two lists at GlobalParticleLists
struct GlobalParticleEntry {
    u64 object; ///< counted, 0 = none
    u8 unused_008[0x10];
};
static_assert(offsetof(GlobalParticleEntry, object) == 0x0);
static_assert(sizeof(GlobalParticleEntry) == 0x18);

/// what ParticleSystem::motion_rows holds for each particle
struct ParticleMotion {
    u8 unused_000[0x30];
};
static_assert(sizeof(ParticleMotion) == 0x30);

/// the body of a job that steps a range of a list
struct ParticleRange {
    u64 functions;
    u8 unused_008[0x8];
    u64 list; ///< address of a list of addresses
    u32 first;
    u32 end;
    float step; ///< time step
    u32 mode;
};
static_assert(offsetof(ParticleRange, functions) == 0x0);
static_assert(offsetof(ParticleRange, list) == 0x10);
static_assert(offsetof(ParticleRange, first) == 0x18);
static_assert(offsetof(ParticleRange, end) == 0x1c);
static_assert(offsetof(ParticleRange, step) == 0x20);
static_assert(offsetof(ParticleRange, mode) == 0x24);
static_assert(sizeof(ParticleRange) == 0x28);

struct ParticleRangeJob {
    u8 unused_000[0x30];
    ParticleRange range;
};
static_assert(offsetof(ParticleRangeJob, range) == 0x30);

struct ParticleCommand {
    u64 object; ///< counted reference
    s32 kind; ///< 0 = let go
    u8 unused_00c[0x4];
};
static_assert(offsetof(ParticleCommand, object) == 0x0);
static_assert(offsetof(ParticleCommand, kind) == 0x8);
static_assert(sizeof(ParticleCommand) == 0x10);

struct TricoParticleManager {
    u8 unused_000[0x10];
    GameArray fresh; ///< new particles
    u64 slots; ///< address of a list of TricoParticle addresses
    u8 unused_030[0x10];
    GameArray components;
    GameArray step_list; ///< what the step jobs work on
    u8 unused_070[0x18];
    u64 event_queue;
    u64 groups[0x400]; ///< addresses of GroupNode, by the lowest bits of the name
    u64 group_blocks; ///< the last GroupBlock made
    u64 free_group_nodes;
    u32 nodes_per_block;
    u32 node_bytes;
    u32 group_count;
    u8 unused_20ac[0x4];
    float world_to_camera[0x10];
    float camera_matrix[0x10];
    float camera_axis[4];
    float camera_axis_step[4]; ///< its change since the last frame
    u32 near_distance;
    u32 step_runs; ///< 0 while the time stands still
    u32 step_state; ///< 0 = idle, 1 and 3 = being prepared, 2 = jobs are out
    u8 unused_215c[0x4];
    GameArray gathered_users[3];
    s32 counted_events;
    u32 taken_word;
    u32 gather_third;
    u32 gather_first_two;
    u32 restart_wanted;
    u8 unused_21bc[0x4];
    ParticleCommand commands[0x800];
    u32 command_read;
    u32 command_write;
    u32 command_lock;
    u8 unused_a1cc[0x4];
    u32 cleared_word;
    float quiet_time; ///< while above 0 the stop events are not taken
};
static_assert(offsetof(TricoParticleManager, fresh) == 0x10);
static_assert(offsetof(TricoParticleManager, slots) == 0x28);
static_assert(offsetof(TricoParticleManager, components) == 0x40);
static_assert(offsetof(TricoParticleManager, step_list) == 0x58);
static_assert(offsetof(TricoParticleManager, event_queue) == 0x88);
static_assert(offsetof(TricoParticleManager, groups) == 0x90);
static_assert(offsetof(TricoParticleManager, group_blocks) == 0x2090);
static_assert(offsetof(TricoParticleManager, free_group_nodes) == 0x2098);
static_assert(offsetof(TricoParticleManager, nodes_per_block) == 0x20a0);
static_assert(offsetof(TricoParticleManager, node_bytes) == 0x20a4);
static_assert(offsetof(TricoParticleManager, group_count) == 0x20a8);
static_assert(offsetof(TricoParticleManager, world_to_camera) == 0x20b0);
static_assert(offsetof(TricoParticleManager, camera_matrix) == 0x20f0);
static_assert(offsetof(TricoParticleManager, camera_axis) == 0x2130);
static_assert(offsetof(TricoParticleManager, camera_axis_step) == 0x2140);
static_assert(offsetof(TricoParticleManager, near_distance) == 0x2150);
static_assert(offsetof(TricoParticleManager, step_runs) == 0x2154);
static_assert(offsetof(TricoParticleManager, step_state) == 0x2158);
static_assert(offsetof(TricoParticleManager, gathered_users) == 0x2160);
static_assert(offsetof(TricoParticleManager, counted_events) == 0x21a8);
static_assert(offsetof(TricoParticleManager, taken_word) == 0x21ac);
static_assert(offsetof(TricoParticleManager, gather_third) == 0x21b0);
static_assert(offsetof(TricoParticleManager, gather_first_two) == 0x21b4);
static_assert(offsetof(TricoParticleManager, restart_wanted) == 0x21b8);
static_assert(offsetof(TricoParticleManager, commands) == 0x21c0);
static_assert(offsetof(TricoParticleManager, command_read) == 0xa1c0);
static_assert(offsetof(TricoParticleManager, command_write) == 0xa1c4);
static_assert(offsetof(TricoParticleManager, command_lock) == 0xa1c8);
static_assert(offsetof(TricoParticleManager, cleared_word) == 0xa1d0);
static_assert(offsetof(TricoParticleManager, quiet_time) == 0xa1d4);

/// the particles of one name
struct GroupNode {
    u32 name; ///< id in the name table
    u32 second_name; ///< the same id again
    u64 particles; ///< the GameArray of their addresses
    u64 next;
};
static_assert(offsetof(GroupNode, name) == 0x0);
static_assert(offsetof(GroupNode, second_name) == 0x4);
static_assert(offsetof(GroupNode, particles) == 0x8);
static_assert(offsetof(GroupNode, next) == 0x10);
static_assert(sizeof(GroupNode) == 0x18);

/// in front of a row of GroupNode
struct GroupBlock {
    u64 nodes;
    u64 next;
};
static_assert(offsetof(GroupBlock, nodes) == 0x0);
static_assert(offsetof(GroupBlock, next) == 0x8);
static_assert(sizeof(GroupBlock) == 0x10);

/// a SceneNode that plays one effect
struct TricoParticle {
    u8 unused_000[0x25];
    u8 node_marks; ///< bit 3 set by us when it belongs to the pool
    u8 unused_026[0x232];
    u64 effect;
    u64 attached_to;
    u64 wind_source; ///< the WindSource it switches on, 0 = none
    u32 group_name; ///< id in the name table
    u8 flag_bytes[4]; ///< [0] bit 1 = visible; [3] bit 5 = set up, bit 6 = not stopped by events, bit 7 = has to stop
    u8 start_bits;
    u8 unused_279[0x3];
    u8 behaviour_bits; ///< bit 3 = fades with the distance to the camera
    u8 unused_27d[0x3];
    u8 pool_bits; ///< bit 0 = belongs to a splash pool
    u8 unused_281[0xf];
    u64 owner; ///< the SceneNode it was placed by, 0 = none
    u8 unused_298[0x9c];
    u32 start_extra;
    u8 unused_338[0x68];
    u32 resources_made;
    u8 unused_3a4[0x9c];
    float velocity[4]; ///< the step since the last frame
    float last_position[4];
    u8 unused_460[0x18];
    u32 speed_mode; ///< 0 = the speed does not matter, 1 to 3 = starts or stops with it
    float speed_limit;
    float speed;
    float run_time; ///< too short = not timed
    float restart_time; ///< below 0 = never
    float run_clock;
    u32 run_ended;
    u32 is_timed;
    u8 unused_498[0x10];
    float least_run_time; ///< before the speed may stop it
    float speed_clock;
    float default_fade_distance;
    float camera_fade; ///< 1 = full
    float fade_distance; ///< 0 = the default
    u32 fade_state; ///< 0 = near, 1 = fading, 2 = gone, 3 = coming back
    u32 start_done;
    u32 can_restart;
};
static_assert(offsetof(TricoParticle, node_marks) == 0x25);
static_assert(offsetof(TricoParticle, effect) == 0x258);
static_assert(offsetof(TricoParticle, attached_to) == 0x260);
static_assert(offsetof(TricoParticle, wind_source) == 0x268);
static_assert(offsetof(TricoParticle, group_name) == 0x270);
static_assert(offsetof(TricoParticle, flag_bytes) == 0x274);
static_assert(offsetof(TricoParticle, start_bits) == 0x278);
static_assert(offsetof(TricoParticle, behaviour_bits) == 0x27c);
static_assert(offsetof(TricoParticle, pool_bits) == 0x280);
static_assert(offsetof(TricoParticle, owner) == 0x290);
static_assert(offsetof(TricoParticle, start_extra) == 0x334);
static_assert(offsetof(TricoParticle, resources_made) == 0x3a0);
static_assert(offsetof(TricoParticle, velocity) == 0x440);
static_assert(offsetof(TricoParticle, last_position) == 0x450);
static_assert(offsetof(TricoParticle, speed_mode) == 0x478);
static_assert(offsetof(TricoParticle, speed_limit) == 0x47c);
static_assert(offsetof(TricoParticle, speed) == 0x480);
static_assert(offsetof(TricoParticle, run_time) == 0x484);
static_assert(offsetof(TricoParticle, restart_time) == 0x488);
static_assert(offsetof(TricoParticle, run_clock) == 0x48c);
static_assert(offsetof(TricoParticle, run_ended) == 0x490);
static_assert(offsetof(TricoParticle, is_timed) == 0x494);
static_assert(offsetof(TricoParticle, least_run_time) == 0x4a8);
static_assert(offsetof(TricoParticle, speed_clock) == 0x4ac);
static_assert(offsetof(TricoParticle, default_fade_distance) == 0x4b0);
static_assert(offsetof(TricoParticle, camera_fade) == 0x4b4);
static_assert(offsetof(TricoParticle, fade_distance) == 0x4b8);
static_assert(offsetof(TricoParticle, fade_state) == 0x4bc);
static_assert(offsetof(TricoParticle, start_done) == 0x4c0);
static_assert(offsetof(TricoParticle, can_restart) == 0x4c4);

/// the part of a TricoParticle that is drawn
struct TricoParticleComponent {
    u8 unused_000[0x1f0];
    u32 uses_second_buffers;
};
static_assert(offsetof(TricoParticleComponent, uses_second_buffers) == 0x1f0);

/// the part of Trico that makes splashes
struct TricoBody {
    u8 unused_000[0x28];
    u64 object; ///< the SceneNode it belongs to
    u8 unused_030[0x4];
    u8 state_bits; ///< bit 0 = asleep, bit 4 = the parent's bones are used
    u8 unused_035[0x3];
    GameArray splash_emitters; ///< addresses of SplashEmitter
    GameArray spheres; ///< of BoneSphere
    u64 effect_pool; ///< the SceneNode the splashes are put under
    GameArray bone_names; ///< u32 ids in the name table
    u8 unused_088[0x8];
    u64 tail; ///< the TailRecord
    u32 tail_name; ///< id in the name table
    s32 tail_index; ///< -1 = no part of the tail
};
static_assert(offsetof(TricoBody, object) == 0x28);
static_assert(offsetof(TricoBody, state_bits) == 0x34);
static_assert(offsetof(TricoBody, splash_emitters) == 0x38);
static_assert(offsetof(TricoBody, spheres) == 0x50);
static_assert(offsetof(TricoBody, effect_pool) == 0x68);
static_assert(offsetof(TricoBody, bone_names) == 0x70);
static_assert(offsetof(TricoBody, tail) == 0x90);
static_assert(offsetof(TricoBody, tail_name) == 0x98);
static_assert(offsetof(TricoBody, tail_index) == 0x9c);

struct TailRecord {
    u8 unused_000[0x48];
    u32 end_name; ///< id in the name table
};
static_assert(offsetof(TailRecord, end_name) == 0x48);

/// a row of the game's table of splashes
struct SplashSetup {
    u32 flags;
    u8 unused_004[0x4];
    u64 effect_name; ///< address of the characters
    u32 pool_size;
    float reach;
    float least_rise_speed;
    float least_fall_speed;
};
static_assert(offsetof(SplashSetup, flags) == 0x0);
static_assert(offsetof(SplashSetup, effect_name) == 0x8);
static_assert(offsetof(SplashSetup, pool_size) == 0x10);
static_assert(offsetof(SplashSetup, reach) == 0x14);
static_assert(offsetof(SplashSetup, least_rise_speed) == 0x18);
static_assert(offsetof(SplashSetup, least_fall_speed) == 0x1c);
static_assert(sizeof(SplashSetup) == 0x20);

struct SplashEmitter {
    u8 unused_000[0x24];
    u32 flags; ///< bit 0 = off, bit 1 = moving along the surface normal, bit 2 = rising, bit 3 = falling
    u64 effect; ///< what the pool is made of
    u32 pool_size;
    float reach; ///< greatest distance to the water
    float least_normal_speed;
    float least_rise_speed;
    float least_fall_speed;
    float pause; ///< before the same vertex splashes again
    u32 water_name; ///< id in the name table
    u8 unused_04c[0x4];
    GameArray busy_splashes; ///< addresses of TricoParticle
    s32 busy_count;
    u8 unused_06c[0x4];
    GameArray free_splashes; ///< addresses of TricoParticle
    s32 free_count;
};
static_assert(offsetof(SplashEmitter, flags) == 0x24);
static_assert(offsetof(SplashEmitter, effect) == 0x28);
static_assert(offsetof(SplashEmitter, pool_size) == 0x30);
static_assert(offsetof(SplashEmitter, reach) == 0x34);
static_assert(offsetof(SplashEmitter, least_normal_speed) == 0x38);
static_assert(offsetof(SplashEmitter, least_rise_speed) == 0x3c);
static_assert(offsetof(SplashEmitter, least_fall_speed) == 0x40);
static_assert(offsetof(SplashEmitter, pause) == 0x44);
static_assert(offsetof(SplashEmitter, water_name) == 0x48);
static_assert(offsetof(SplashEmitter, busy_splashes) == 0x50);
static_assert(offsetof(SplashEmitter, busy_count) == 0x68);
static_assert(offsetof(SplashEmitter, free_splashes) == 0x70);
static_assert(offsetof(SplashEmitter, free_count) == 0x88);

/// a ball around the vertices of one bone's mesh
struct BoneSphere {
    s32 tail_index; ///< -1 = no part of the tail
    u8 unused_004[0xc];
    float sphere[4]; ///< centre and radius
    GameArray vertices; ///< of SplashVertex
    u64 mesh; ///< the BodyMesh
};
static_assert(offsetof(BoneSphere, tail_index) == 0x0);
static_assert(offsetof(BoneSphere, sphere) == 0x10);
static_assert(offsetof(BoneSphere, vertices) == 0x20);
static_assert(offsetof(BoneSphere, mesh) == 0x38);
static_assert(sizeof(BoneSphere) == 0x40);

/// the component with a bone's mesh
struct BodyMesh {
    u8 unused_000[0x28];
    u64 object; ///< the SceneNode it belongs to
    u8 unused_030[0x38];
    u64 mesh_data;
};
static_assert(offsetof(BodyMesh, object) == 0x28);
static_assert(offsetof(BodyMesh, mesh_data) == 0x68);

struct SplashVertex {
    float position[4];
    float normal[4];
    float world_position[4];
    float normal_facing[4]; ///< rotation that looks along the normal
    float move_facing[4]; ///< rotation that looks along the movement
    float normal_speed;
    float rise_speed;
    float pause; ///< seconds until it may splash again
    u8 unused_05c[0x4];
};
static_assert(offsetof(SplashVertex, position) == 0x0);
static_assert(offsetof(SplashVertex, normal) == 0x10);
static_assert(offsetof(SplashVertex, world_position) == 0x20);
static_assert(offsetof(SplashVertex, normal_facing) == 0x30);
static_assert(offsetof(SplashVertex, move_facing) == 0x40);
static_assert(offsetof(SplashVertex, normal_speed) == 0x50);
static_assert(offsetof(SplashVertex, rise_speed) == 0x54);
static_assert(offsetof(SplashVertex, pause) == 0x58);
static_assert(sizeof(SplashVertex) == 0x60);

struct WaterSurface {
    u8 unused_000[0x38];
    u64 area; ///< the ObjectComponent whose object holds the water's box
};
static_assert(offsetof(WaterSurface, area) == 0x38);

} // namespace Core::Binding
