// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: sound objects. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct SoundListener {
    u8 unused_000[0x28];
    u64 camera; ///< the SceneNode the sounds are heard from
    u8 unused_030[0x2c];
    float time_scales[2]; ///< of the GameState; [0] below 1 = slow motion
    u32 modes[4]; ///< of the Hud; [0] = the sound mode
    u8 unused_074[0x8];
    u32 scene_name; ///< id in the name table
    float first_parameter;
    float lift;
    float wind;
    float wind_against;
};
static_assert(offsetof(SoundListener, camera) == 0x28);
static_assert(offsetof(SoundListener, time_scales) == 0x5c);
static_assert(offsetof(SoundListener, modes) == 0x64);
static_assert(offsetof(SoundListener, scene_name) == 0x7c);
static_assert(offsetof(SoundListener, first_parameter) == 0x80);
static_assert(offsetof(SoundListener, lift) == 0x84);
static_assert(offsetof(SoundListener, wind) == 0x88);
static_assert(offsetof(SoundListener, wind_against) == 0x8c);

/// link of an object in the list of its pool
struct PoolLink {
    u64 next;
    u64 back; ///< address of the link or list head before this one
};
static_assert(offsetof(PoolLink, next) == 0x0);
static_assert(offsetof(PoolLink, back) == 0x8);
static_assert(sizeof(PoolLink) == 0x10);

/// the objects of one kind
struct SoundPool {
    u64 incoming; ///< list of the new objects
    u64 released; ///< list of the objects that are to go
    u64 live; ///< list of the live objects
    GameArray live_objects;
    u32 live_count;
    u32 incoming_lock;
};
static_assert(offsetof(SoundPool, incoming) == 0x0);
static_assert(offsetof(SoundPool, released) == 0x8);
static_assert(offsetof(SoundPool, live) == 0x10);
static_assert(offsetof(SoundPool, live_objects) == 0x18);
static_assert(offsetof(SoundPool, live_count) == 0x30);
static_assert(offsetof(SoundPool, incoming_lock) == 0x34);
static_assert(sizeof(SoundPool) == 0x38);

struct NearbySound {
    u64 object; ///< the HeardObject
    float gain;
    float loudness;
};
static_assert(offsetof(NearbySound, object) == 0x0);
static_assert(offsetof(NearbySound, gain) == 0x8);
static_assert(offsetof(NearbySound, loudness) == 0xc);
static_assert(sizeof(NearbySound) == 0x10);

/// an object the listener can hear
struct HeardObject {
    u8 unused_000[0x130];
    float volume_factors[3];
    u8 unused_13c[0x444];
    u8 state_bits; ///< bit 1 = counts for the listener
};
static_assert(offsetof(HeardObject, volume_factors) == 0x130);
static_assert(offsetof(HeardObject, state_bits) == 0x580);

struct TimedSounds {
    u8 unused_000[0x28];
    GameArray entries; ///< addresses of TimedSound
};
static_assert(offsetof(TimedSounds, entries) == 0x28);

struct TimedSound {
    u8 unused_000[0x24];
    s32 frames_left;
};
static_assert(offsetof(TimedSound, frames_left) == 0x24);

struct PooledObject {
    u8 unused_000[0x24];
    u32 active_bits; ///< bit 0 = active
    u8 unused_028[0x210];
    PoolLink link;
    u8 unused_248[0x24];
    u32 stage; ///< 6 and above = to be removed
};
static_assert(offsetof(PooledObject, active_bits) == 0x24);
static_assert(offsetof(PooledObject, link) == 0x238);
static_assert(offsetof(PooledObject, stage) == 0x26c);

struct PooledTicker {
    u8 unused_000[0x28];
    PoolLink link;
};
static_assert(offsetof(PooledTicker, link) == 0x28);

/// a sound that hangs on an object
struct PooledSound {
    u8 unused_000[0x28];
    u64 source; ///< the SceneNode
    u32 live;
    u8 unused_034[0x4];
    PoolLink link;
    u8 unused_048[0x8];
    u32 flags; ///< the code reads it together with mode
    u32 mode; ///< what sets value: 0, 1, 5, 6 = the distance to the camera in our step; 2 = the strength of a contact
    u8 unused_058[0x4];
    u32 sound_name; ///< id in the name table
    u8 unused_060[0x24];
    float value;
    u8 unused_088[0x10];
    float greatest_value;
    u8 unused_09c[0x78];
    u32 impact_level;
    u8 unused_118[0x4];
    float rest_time;
};
static_assert(offsetof(PooledSound, source) == 0x28);
static_assert(offsetof(PooledSound, live) == 0x30);
static_assert(offsetof(PooledSound, link) == 0x38);
static_assert(offsetof(PooledSound, flags) == 0x50);
static_assert(offsetof(PooledSound, mode) == 0x54);
static_assert(offsetof(PooledSound, sound_name) == 0x5c);
static_assert(offsetof(PooledSound, value) == 0x84);
static_assert(offsetof(PooledSound, greatest_value) == 0x98);
static_assert(offsetof(PooledSound, impact_level) == 0x114);
static_assert(offsetof(PooledSound, rest_time) == 0x11c);

struct SoundVoice {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x4ec];
    u32 flags; ///< bit 7 = muted
};
static_assert(offsetof(SoundVoice, references) == 0x8);
static_assert(offsetof(SoundVoice, flags) == 0x4f8);

/// a SceneNode that sounds
struct SoundEmitter {
    u8 unused_000[0x120];
    float position[4];
    u8 unused_130[0x12c];
    u32 path_flags; ///< bit 2 = nothing between it and the listener
    u8 unused_260[0x20];
    float camera_distance;
};
static_assert(offsetof(SoundEmitter, position) == 0x120);
static_assert(offsetof(SoundEmitter, path_flags) == 0x25c);
static_assert(offsetof(SoundEmitter, camera_distance) == 0x280);

struct SmoothedValue {
    u8 is_first; ///< 1 = the next target is taken over at once
    u8 unused_001[0x3];
    float target;
    float current;
};
static_assert(offsetof(SmoothedValue, is_first) == 0x0);
static_assert(offsetof(SmoothedValue, target) == 0x4);
static_assert(offsetof(SmoothedValue, current) == 0x8);
static_assert(sizeof(SmoothedValue) == 0xc);

/// sounds from the place of another object; hangs on the nearest open SoundEmitter while its own way is blocked
struct AttachedEmitter {
    u8 unused_000[0x28];
    u64 object; ///< the SceneNode it belongs to
    u32 live;
    u8 unused_034[0x50];
    SmoothedValue passage[2]; ///< from the SoundMaterial in the way
    u8 unused_09c[0x38];
    u32 flags;
    u8 unused_0d8[0x4c];
    float emitter_distance; ///< to the SoundEmitter it hangs on
    u8 unused_128[0x28];
    u32 has_own_position;
    u8 unused_154[0xc];
    float own_position[4];
    u32 followed_name; ///< id in the name table
    u8 unused_174[0x10];
    u32 being_moved; ///< 1 while it goes to another SoundEmitter
};
static_assert(offsetof(AttachedEmitter, object) == 0x28);
static_assert(offsetof(AttachedEmitter, live) == 0x30);
static_assert(offsetof(AttachedEmitter, passage) == 0x84);
static_assert(offsetof(AttachedEmitter, flags) == 0xd4);
static_assert(offsetof(AttachedEmitter, emitter_distance) == 0x124);
static_assert(offsetof(AttachedEmitter, has_own_position) == 0x150);
static_assert(offsetof(AttachedEmitter, own_position) == 0x160);
static_assert(offsetof(AttachedEmitter, followed_name) == 0x170);
static_assert(offsetof(AttachedEmitter, being_moved) == 0x184);

struct SoundMaterial {
    u8 unused_000[0x588];
    float passage[2]; ///< [0] = how open, [1] = 100 where there is no material
};
static_assert(offsetof(SoundMaterial, passage) == 0x588);

/// one place where two bodies touch
struct ContactPoint {
    u8 unused_000[0xc];
    float normal[3];
    u8 unused_018[0x4];
};
static_assert(offsetof(ContactPoint, normal) == 0xc);
static_assert(sizeof(ContactPoint) == 0x1c);

struct ContactRecord {
    u8 unused_000[0xc];
    ContactPoint points[4];
    u32 point_count; ///< may be higher than what the record holds
    u8 unused_080[0x10];
};
static_assert(offsetof(ContactRecord, points) == 0xc);
static_assert(offsetof(ContactRecord, point_count) == 0x7c);
static_assert(sizeof(ContactRecord) == 0x90);

struct ContactEvent {
    u8 unused_000[0x20];
    u64 components[2]; ///< the ObjectComponents that touch
    ContactRecord contact;
};
static_assert(offsetof(ContactEvent, components) == 0x20);
static_assert(offsetof(ContactEvent, contact) == 0x30);

/// the camera object that asks for a sound mode
struct SoundCamera {
    u8 unused_000[0xe4];
    s32 sound_mode;
};
static_assert(offsetof(SoundCamera, sound_mode) == 0xe4);

struct WetSource {
    u8 unused_000[0xa4];
    float level;
};
static_assert(offsetof(WetSource, level) == 0xa4);

struct WetFader {
    u8 unused_000[0x1c8];
    float rate; ///< per second
};
static_assert(offsetof(WetFader, rate) == 0x1c8);

/// the record named by the global at TricoSoundRecordName
struct SoundState {
    u8 unused_000[0x64];
    u32 idle;
    u32 boy_on[2];
    u8 unused_070[0x4];
    float plain_level;
    float boy_levels[2];
    float boy_wet; ///< the greatest of boy_levels
    u8 unused_084[0x4];
    u64 plain_source; ///< a WetSource, 0 = none
    u64 boy_sources[2];
    u64 boy_fader; ///< the WetFader
    float boy_fades[2];
    float boy_wet_fade;
    u8 unused_0b4[0x4];
    u32 trico_on[4];
    u8 unused_0c8[0x4];
    float trico_levels[4];
    float trico_wet; ///< the greatest of trico_levels
    u64 trico_sources[4];
    u64 trico_fader;
    float trico_fades[4];
    float trico_wet_fade;
    u32 tail_hits; ///< number of tail_probes that hit
    float tail_distance; ///< the mean of the hits
    u32 player_word;
    u8 unused_128[0x30];
    s32 camera_mode;
    u32 manager_word;
};
static_assert(offsetof(SoundState, idle) == 0x64);
static_assert(offsetof(SoundState, boy_on) == 0x68);
static_assert(offsetof(SoundState, plain_level) == 0x74);
static_assert(offsetof(SoundState, boy_levels) == 0x78);
static_assert(offsetof(SoundState, boy_wet) == 0x80);
static_assert(offsetof(SoundState, plain_source) == 0x88);
static_assert(offsetof(SoundState, boy_sources) == 0x90);
static_assert(offsetof(SoundState, boy_fader) == 0xa0);
static_assert(offsetof(SoundState, boy_fades) == 0xa8);
static_assert(offsetof(SoundState, boy_wet_fade) == 0xb0);
static_assert(offsetof(SoundState, trico_on) == 0xb8);
static_assert(offsetof(SoundState, trico_levels) == 0xcc);
static_assert(offsetof(SoundState, trico_wet) == 0xdc);
static_assert(offsetof(SoundState, trico_sources) == 0xe0);
static_assert(offsetof(SoundState, trico_fader) == 0x100);
static_assert(offsetof(SoundState, trico_fades) == 0x108);
static_assert(offsetof(SoundState, trico_wet_fade) == 0x118);
static_assert(offsetof(SoundState, tail_hits) == 0x11c);
static_assert(offsetof(SoundState, tail_distance) == 0x120);
static_assert(offsetof(SoundState, player_word) == 0x124);
static_assert(offsetof(SoundState, camera_mode) == 0x158);
static_assert(offsetof(SoundState, manager_word) == 0x15c);

/// "the player's object, as far as the sound state reads it"
struct PlayerSoundPart {
    u8 unused_000[0x59c];
    u32 sound_word;
};
static_assert(offsetof(PlayerSoundPart, sound_word) == 0x59c);

} // namespace Core::Binding
