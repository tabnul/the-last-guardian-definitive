// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: camera. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/ray_probe.h"

namespace Core::Binding {

/// a camera object as the loader sees it
struct SceneCamera {
    u8 unused_000[0x8];
    u32 references;
    u32 name;
    u8 unused_010[0x14];
    u8 state_bits; ///< bit 0 = set up
    u8 unused_025[0x6b];
    float position[3];
    u8 unused_09c[0x14];
    float world_to_local[0x10];
    float shader_row[4];
    u8 unused_100[0x40];
    float rotation[4];
    u8 unused_150[0xf0];
    float projection[0x10];
    float view_projection[0x10];
    float inverse_view_projection[0x10];
    u8 unused_300[0x40];
    float world_to_view[0x10];
    float frustum_planes[0x18]; ///< six planes: normal and distance
    u8 unused_3e0[0x10];
    u32 depth_words[2];
    u8 unused_3f8[0x8];
    u32 field_of_view; ///< the bits of a float
    u32 lens_word;
    u8 unused_408[0xc];
    u32 second_lens_word;
    u32 near_distance; ///< float bits
    u32 far_distance; ///< float bits
    u8 unused_420[0x4];
    u32 view_distance_word;
    u8 unused_428[0x38];
    float extra_row[4];
    u8 unused_470[0x50];
    float extra_rows[0xc];
};
static_assert(offsetof(SceneCamera, references) == 0x8);
static_assert(offsetof(SceneCamera, name) == 0xc);
static_assert(offsetof(SceneCamera, state_bits) == 0x24);
static_assert(offsetof(SceneCamera, position) == 0x90);
static_assert(offsetof(SceneCamera, world_to_local) == 0xb0);
static_assert(offsetof(SceneCamera, shader_row) == 0xf0);
static_assert(offsetof(SceneCamera, rotation) == 0x140);
static_assert(offsetof(SceneCamera, projection) == 0x240);
static_assert(offsetof(SceneCamera, view_projection) == 0x280);
static_assert(offsetof(SceneCamera, inverse_view_projection) == 0x2c0);
static_assert(offsetof(SceneCamera, world_to_view) == 0x340);
static_assert(offsetof(SceneCamera, frustum_planes) == 0x380);
static_assert(offsetof(SceneCamera, depth_words) == 0x3f0);
static_assert(offsetof(SceneCamera, field_of_view) == 0x400);
static_assert(offsetof(SceneCamera, lens_word) == 0x404);
static_assert(offsetof(SceneCamera, second_lens_word) == 0x414);
static_assert(offsetof(SceneCamera, near_distance) == 0x418);
static_assert(offsetof(SceneCamera, far_distance) == 0x41c);
static_assert(offsetof(SceneCamera, view_distance_word) == 0x424);
static_assert(offsetof(SceneCamera, extra_row) == 0x460);
static_assert(offsetof(SceneCamera, extra_rows) == 0x4c0);

/// a point that follows a target
struct CameraSpring {
    float place[4];
    float target[4];
    float velocity[4];
    float stiffness;
    u8 unused_034[0xc];
};
static_assert(offsetof(CameraSpring, place) == 0x0);
static_assert(offsetof(CameraSpring, target) == 0x10);
static_assert(offsetof(CameraSpring, velocity) == 0x20);
static_assert(offsetof(CameraSpring, stiffness) == 0x30);
static_assert(sizeof(CameraSpring) == 0x40);

/// one of the demo camera's clips and its state
struct CameraClip {
    u64 clip; ///< node of the demo graph
    u64 transition; ///< to the next clip
    u64 end_transition; ///< to the end clip
    u8 unused_018[0x38];
    u64 play_record; ///< starts here; the controller plays from it
    u8 unused_058[0x38];
};
static_assert(offsetof(CameraClip, clip) == 0x0);
static_assert(offsetof(CameraClip, transition) == 0x8);
static_assert(offsetof(CameraClip, end_transition) == 0x10);
static_assert(offsetof(CameraClip, play_record) == 0x50);
static_assert(sizeof(CameraClip) == 0x90);

/// state of the engine's helper that moves a shape along a line
struct SweepProbe {
    u8 unused_000[0x20];
    float start[4];
    float end[4];
    u8 unused_040[0x10];
    u8 hit_vectors[0x20]; ///< what a cast without shape_hits writes beside hit_fraction when it hits
    float hit_fraction;
    u8 unused_074[0x14];
    u64 result; ///< the ProbeResult
    u8 unused_090[0x20];
    float shape_start[4];
    float shape_end[4];
    u8 unused_0d0[0x10];
    u64 shape_hits; ///< SweepHit records
    u32 shape_hit_count; ///< entries of shape_hits
    u8 unused_0ec[0xd8];
    u32 uses_shape; ///< not 0: shape_hits count, else hit_fraction and result
    u8 unused_1c8[0xc];
    u32 nearest_hit_companion; ///< the word in front of nearest_hit, compared together with it
    s32 nearest_hit; ///< -1 = none
    u8 unused_1dc[0x4];
    u64 shape; ///< the ProbeShape
};
static_assert(offsetof(SweepProbe, start) == 0x20);
static_assert(offsetof(SweepProbe, end) == 0x30);
static_assert(offsetof(SweepProbe, hit_vectors) == 0x50);
static_assert(offsetof(SweepProbe, hit_fraction) == 0x70);
static_assert(offsetof(SweepProbe, result) == 0x88);
static_assert(offsetof(SweepProbe, shape_start) == 0xb0);
static_assert(offsetof(SweepProbe, shape_end) == 0xc0);
static_assert(offsetof(SweepProbe, shape_hits) == 0xe0);
static_assert(offsetof(SweepProbe, shape_hit_count) == 0xe8);
static_assert(offsetof(SweepProbe, uses_shape) == 0x1c4);
static_assert(offsetof(SweepProbe, nearest_hit_companion) == 0x1d4);
static_assert(offsetof(SweepProbe, nearest_hit) == 0x1d8);
static_assert(offsetof(SweepProbe, shape) == 0x1e0);
static_assert(sizeof(SweepProbe) == 0x1e8);

struct SweepHit {
    u8 unused_000[0x20];
    float fraction;
    u8 unused_024[0x14];
    u64 object; ///< the object that was hit
};
static_assert(offsetof(SweepHit, fraction) == 0x20);
static_assert(offsetof(SweepHit, object) == 0x38);
static_assert(sizeof(SweepHit) == 0x40);

struct ProbeShape {
    u8 unused_000[0x20];
    u8 change_marks; ///< bit 0 = the radius
    u8 unused_021[0xa7];
    float radius;
};
static_assert(offsetof(ProbeShape, change_marks) == 0x20);
static_assert(offsetof(ProbeShape, radius) == 0xc8);

struct CameraManager {
    u8 unused_000[0x98];
    u64 game_camera; ///< the SceneCamera the game steers
    u64 demo_camera; ///< the SceneCamera used in mode 5
    u8 unused_0a8[0x8];
    float position[4];
    float rotation[4];
    CameraSpring position_spring;
    CameraSpring direction_spring;
    u32 springs_reset_wanted;
    u8 unused_154[0xc];
    float first_stick[4];
    float second_stick[4];
    float step_time;
    u32 last_step_time; ///< the bits of a float
    float total_time;
    u32 mode; ///< which controller steers; 0 = game, 4 = demo animation, 5 = demo camera
    u8 unused_190[0x4];
    u32 state_bits; ///< 1 = to be set up, 2 and 4 = state of the demo clip, 8 = a fade runs, 0x10 = has a blended offset
    u8 animation_bits; ///< bit 0 = start the animation again
    u8 unused_199[0x7];
    u64 controllers[5]; ///< CameraController entries, by mode
    u8 unused_1c8[0x8];
    GameArray player_entries; ///< PlayerEntry entries
    u64 players[3]; ///< the SceneNode of each kind
    u8 unused_200[0x10];
    u64 main_player; ///< the first player found, or the world
    u8 unused_218[0x8];
    float demo_rotation[4];
    u64 ground; ///< what the player stands on
    u8 unused_238[0x8];
    float ground_position[4];
    float ground_velocity[4];
    float ground_speed;
    u8 unused_264[0x34];
    u64 demo_owner;
    u64 single_demo_graph;
    u64 single_demo_clip;
    u64 demo_graph;
    u64 camera_animation; ///< the CharacterAnimation of the demo camera
    u64 locked_animation; ///< the same while its camera lock is held
    u64 last_clip;
    u32 field_of_view; ///< the bits of a float; from the game camera
    u32 lens_word;
    u8 unused_2d8[0x8];
    float camera_row[4];
    u8 unused_2f0[0x420];
    u32 animation_state; ///< a name
    u32 name_to_drop; ///< given back at the end of the tick
    u32 clip_switched;
    u8 unused_71c[0x4];
    CameraClip clips[4]; ///< play, play 2, play 3, end
    u64 clip_extra; ///< only ever cleared together with the clips
    u32 clip_index;
    u8 clip_bits; ///< bit 0 = go on to the end clip
    u8 unused_96d[0x3];
    u64 shake_graph;
    u8 unused_978[0x438];
    GameArray shake_nodes; ///< nodes with a ShakeCamera component
    u8 unused_dc8[0x8];
    float blended_offset[4];
    float blended_rotation[4];
    u8 unused_df0[0x10];
    SweepProbe sweep;
    u8 unused_fe8[0x8];
    u64 event_queue;
    u64 node_component; ///< hung on the game camera at the start
    u64 listener_component;
    float fade_amount;
    float fade_time;
    float fade_length;
    u8 unused_1014[0xc];
    float countdown; ///< from 1 to 0
    float countdown_length;
    GameArray stick_curves;
    GameArray probes; ///< CameraProbe entries
    u8 unused_1058[0x30];
    GameArray player_clip_names[3];
    GameArray condor_clip_names[3];
    u32 pad_mode_on;
    u8 unused_111c[0x4];
    u64 node_tasks; ///< the NodeTaskList
    u64 shown_objects[2]; ///< ShownObject entries
    u8 option_bits; ///< 1 = show the demo camera, 8 = use the real time step, 0x80 = no fade
    u8 debug_bits; ///< 1 = forced second stick, 2 = no controller outside mode 0, 4 = the camera node stays
    u8 unused_113a[0x2];
    u8 debug_view_bits; ///< bit 0 = the probes' boxes on the screen
    u8 unused_113d[0x3];
    float forced_stick[2];
    u64 listener_node; ///< the SceneNode sounds are heard from
    u8 unused_1150[0x10];
    float listener_position[4];
    RayProbe listener_probe;
    GameArray event_names;
};
static_assert(offsetof(CameraManager, game_camera) == 0x98);
static_assert(offsetof(CameraManager, demo_camera) == 0xa0);
static_assert(offsetof(CameraManager, position) == 0xb0);
static_assert(offsetof(CameraManager, rotation) == 0xc0);
static_assert(offsetof(CameraManager, position_spring) == 0xd0);
static_assert(offsetof(CameraManager, direction_spring) == 0x110);
static_assert(offsetof(CameraManager, springs_reset_wanted) == 0x150);
static_assert(offsetof(CameraManager, first_stick) == 0x160);
static_assert(offsetof(CameraManager, second_stick) == 0x170);
static_assert(offsetof(CameraManager, step_time) == 0x180);
static_assert(offsetof(CameraManager, last_step_time) == 0x184);
static_assert(offsetof(CameraManager, total_time) == 0x188);
static_assert(offsetof(CameraManager, mode) == 0x18c);
static_assert(offsetof(CameraManager, state_bits) == 0x194);
static_assert(offsetof(CameraManager, animation_bits) == 0x198);
static_assert(offsetof(CameraManager, controllers) == 0x1a0);
static_assert(offsetof(CameraManager, player_entries) == 0x1d0);
static_assert(offsetof(CameraManager, players) == 0x1e8);
static_assert(offsetof(CameraManager, main_player) == 0x210);
static_assert(offsetof(CameraManager, demo_rotation) == 0x220);
static_assert(offsetof(CameraManager, ground) == 0x230);
static_assert(offsetof(CameraManager, ground_position) == 0x240);
static_assert(offsetof(CameraManager, ground_velocity) == 0x250);
static_assert(offsetof(CameraManager, ground_speed) == 0x260);
static_assert(offsetof(CameraManager, demo_owner) == 0x298);
static_assert(offsetof(CameraManager, single_demo_graph) == 0x2a0);
static_assert(offsetof(CameraManager, single_demo_clip) == 0x2a8);
static_assert(offsetof(CameraManager, demo_graph) == 0x2b0);
static_assert(offsetof(CameraManager, camera_animation) == 0x2b8);
static_assert(offsetof(CameraManager, locked_animation) == 0x2c0);
static_assert(offsetof(CameraManager, last_clip) == 0x2c8);
static_assert(offsetof(CameraManager, field_of_view) == 0x2d0);
static_assert(offsetof(CameraManager, lens_word) == 0x2d4);
static_assert(offsetof(CameraManager, camera_row) == 0x2e0);
static_assert(offsetof(CameraManager, animation_state) == 0x710);
static_assert(offsetof(CameraManager, name_to_drop) == 0x714);
static_assert(offsetof(CameraManager, clip_switched) == 0x718);
static_assert(offsetof(CameraManager, clips) == 0x720);
static_assert(offsetof(CameraManager, clip_extra) == 0x960);
static_assert(offsetof(CameraManager, clip_index) == 0x968);
static_assert(offsetof(CameraManager, clip_bits) == 0x96c);
static_assert(offsetof(CameraManager, shake_graph) == 0x970);
static_assert(offsetof(CameraManager, shake_nodes) == 0xdb0);
static_assert(offsetof(CameraManager, blended_offset) == 0xdd0);
static_assert(offsetof(CameraManager, blended_rotation) == 0xde0);
static_assert(offsetof(CameraManager, sweep) == 0xe00);
static_assert(offsetof(CameraManager, event_queue) == 0xff0);
static_assert(offsetof(CameraManager, node_component) == 0xff8);
static_assert(offsetof(CameraManager, listener_component) == 0x1000);
static_assert(offsetof(CameraManager, fade_amount) == 0x1008);
static_assert(offsetof(CameraManager, fade_time) == 0x100c);
static_assert(offsetof(CameraManager, fade_length) == 0x1010);
static_assert(offsetof(CameraManager, countdown) == 0x1020);
static_assert(offsetof(CameraManager, countdown_length) == 0x1024);
static_assert(offsetof(CameraManager, stick_curves) == 0x1028);
static_assert(offsetof(CameraManager, probes) == 0x1040);
static_assert(offsetof(CameraManager, player_clip_names) == 0x1088);
static_assert(offsetof(CameraManager, condor_clip_names) == 0x10d0);
static_assert(offsetof(CameraManager, pad_mode_on) == 0x1118);
static_assert(offsetof(CameraManager, node_tasks) == 0x1120);
static_assert(offsetof(CameraManager, shown_objects) == 0x1128);
static_assert(offsetof(CameraManager, option_bits) == 0x1138);
static_assert(offsetof(CameraManager, debug_bits) == 0x1139);
static_assert(offsetof(CameraManager, debug_view_bits) == 0x113c);
static_assert(offsetof(CameraManager, forced_stick) == 0x1140);
static_assert(offsetof(CameraManager, listener_node) == 0x1148);
static_assert(offsetof(CameraManager, listener_position) == 0x1160);
static_assert(offsetof(CameraManager, listener_probe) == 0x1170);
static_assert(offsetof(CameraManager, event_names) == 0x1220);

struct PlayerEntry {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode
    u8 unused_030[0x4];
    u32 kind;
};
static_assert(offsetof(PlayerEntry, node) == 0x28);
static_assert(offsetof(PlayerEntry, kind) == 0x34);

struct CameraController {
    u8 unused_000[0x60];
    u64 settings; ///< the CameraSettings
    u8 unused_068[0x60];
    u8 pad_bits; ///< of the controller for mode 2
    u8 unused_0c9[0x3];
    s32 pad_choice; ///< of the controller for mode 2; above 0 = the second pad
    u8 unused_0d0[0x234];
    s32 hold_state; ///< of the controller for mode 3
    u8 unused_308[0x1dd0];
    u64 hold_flags; ///< of the controller for mode 0: address of its flags
};
static_assert(offsetof(CameraController, settings) == 0x60);
static_assert(offsetof(CameraController, pad_bits) == 0xc8);
static_assert(offsetof(CameraController, pad_choice) == 0xcc);
static_assert(offsetof(CameraController, hold_state) == 0x304);
static_assert(offsetof(CameraController, hold_flags) == 0x20d8);

struct CameraSettings {
    u8 unused_000[0x24];
    u8 option_bits; ///< 2 = the camera moves with springs
    u8 unused_025[0x23];
    float stick_threshold;
    u8 unused_04c[0x4c];
    float max_spring_distance; ///< the smaller of this and other_max_distance counts
    float position_stiffness;
    float direction_stiffness;
    float look_distance;
    u8 unused_0a8[0x18];
    float probe_radius;
    u8 unused_0c4[0x4c];
    float other_max_distance;
};
static_assert(offsetof(CameraSettings, option_bits) == 0x24);
static_assert(offsetof(CameraSettings, stick_threshold) == 0x48);
static_assert(offsetof(CameraSettings, max_spring_distance) == 0x98);
static_assert(offsetof(CameraSettings, position_stiffness) == 0x9c);
static_assert(offsetof(CameraSettings, direction_stiffness) == 0xa0);
static_assert(offsetof(CameraSettings, look_distance) == 0xa4);
static_assert(offsetof(CameraSettings, probe_radius) == 0xc0);
static_assert(offsetof(CameraSettings, other_max_distance) == 0x110);

/// asks whether a thing can be seen from the camera
struct CameraProbe {
    u8 unused_000[0x10];
    u64 target; ///< the SceneNode looked at
    u8 unused_018[0x8];
    RayProbe ray;
    float near_distance;
    float screen_limit; ///< how far from the middle still counts as seen
    float seen_time; ///< s
    u32 asked;
    u32 frames_left; ///< then the probe leaves the list
    float screen_place; ///< distance from the middle of the screen
    float distance;
    u8 unused_0ec[0x4];
};
static_assert(offsetof(CameraProbe, target) == 0x10);
static_assert(offsetof(CameraProbe, ray) == 0x20);
static_assert(offsetof(CameraProbe, near_distance) == 0xd0);
static_assert(offsetof(CameraProbe, screen_limit) == 0xd4);
static_assert(offsetof(CameraProbe, seen_time) == 0xd8);
static_assert(offsetof(CameraProbe, asked) == 0xdc);
static_assert(offsetof(CameraProbe, frames_left) == 0xe0);
static_assert(offsetof(CameraProbe, screen_place) == 0xe4);
static_assert(offsetof(CameraProbe, distance) == 0xe8);
static_assert(sizeof(CameraProbe) == 0xf0);

/// component that moves the camera near a place
struct ShakeCamera {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode it hangs on
    u8 unused_030[0x20];
    float position[3];
    u8 unused_05c[0x4];
    float strength;
    float full_distance; ///< up to here with full strength
    float end_distance;
    u8 unused_06c[0x18];
    float time;
};
static_assert(offsetof(ShakeCamera, node) == 0x28);
static_assert(offsetof(ShakeCamera, position) == 0x50);
static_assert(offsetof(ShakeCamera, strength) == 0x60);
static_assert(offsetof(ShakeCamera, full_distance) == 0x64);
static_assert(offsetof(ShakeCamera, end_distance) == 0x68);
static_assert(offsetof(ShakeCamera, time) == 0x84);

struct NamedComponent {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode it belongs to
    u8 unused_030[0x24];
    u32 name;
    u32 second_name;
};
static_assert(offsetof(NamedComponent, node) == 0x28);
static_assert(offsetof(NamedComponent, name) == 0x54);
static_assert(offsetof(NamedComponent, second_name) == 0x58);

/// component of the player
struct PlayerBody {
    u8 unused_000[0x2078];
    u64 ground; ///< the SceneNode the player stands on
};
static_assert(offsetof(PlayerBody, ground) == 0x2078);

/// component of the player
struct ContactHolder {
    u8 unused_000[0x570];
    u64 contact_node; ///< the ContactNode
};
static_assert(offsetof(ContactHolder, contact_node) == 0x570);

struct NodeTaskList {
    u8 unused_000[0x28];
    GameArray tasks; ///< NodeTask entries
};
static_assert(offsetof(NodeTaskList, tasks) == 0x28);

struct NodeTask {
    u8 unused_000[0x28];
    u64 shown_object; ///< the ShownObject
};
static_assert(offsetof(NodeTask, shown_object) == 0x28);

struct ShownObject {
    u8 unused_000[0x48];
    u32 pass_count; ///< 16, or 15 when bit 1 of option_bits is set
    u8 unused_04c[0xb4];
    u32 option_bits;
};
static_assert(offsetof(ShownObject, pass_count) == 0x48);
static_assert(offsetof(ShownObject, option_bits) == 0x100);

struct CameraEvent {
    u8 unused_000[0xc];
    u32 kind; ///< a name
    u8 unused_010[0x4];
    u32 name;
};
static_assert(offsetof(CameraEvent, kind) == 0xc);
static_assert(offsetof(CameraEvent, name) == 0x14);

/// follows a SceneNode in the physics step
struct BridgeObject {
    u8 unused_000[0x28];
    u64 node; ///< the SceneNode
    float position[4];
    float rotation[4];
};
static_assert(offsetof(BridgeObject, node) == 0x28);
static_assert(offsetof(BridgeObject, position) == 0x30);
static_assert(offsetof(BridgeObject, rotation) == 0x40);

/// two lists; a sensor is in one of them
struct SensorSet {
    u8 unused_000[0x10];
    GameArray active; ///< Sensor entries
    GameArray inactive; ///< Sensor entries
};
static_assert(offsetof(SensorSet, active) == 0x10);
static_assert(offsetof(SensorSet, inactive) == 0x28);

/// what the game's antialiasing lookup returns
struct AntialiasOwner {
    u8 unused_000[0x48];
    u64 settings;
};
static_assert(offsetof(AntialiasOwner, settings) == 0x48);
static_assert(sizeof(AntialiasOwner) == 0x50);

/// the sample pattern of the game's own antialiasing
struct AntialiasSettings {
    u8 unused_000[0xa0];
    u32 odd_frame;
    u8 unused_0a4[0x5c];
    u64 frame_size; ///< two u32
};
static_assert(offsetof(AntialiasSettings, odd_frame) == 0xa0);
static_assert(offsetof(AntialiasSettings, frame_size) == 0x100);
static_assert(sizeof(AntialiasSettings) == 0x108);

/// the render device seen by the antialiasing check
struct RenderOptions {
    u8 unused_000[0x128];
    u32 antialiasing_off;
    u8 unused_12c[0x4];
};
static_assert(offsetof(RenderOptions, antialiasing_off) == 0x128);
static_assert(sizeof(RenderOptions) == 0x130);

/// "matrix of the camera, the position in its last row"
struct CameraMatrix {
    u8 unused_000[0x30];
    float position[3];
};
static_assert(offsetof(CameraMatrix, position) == 0x30);

} // namespace Core::Binding
