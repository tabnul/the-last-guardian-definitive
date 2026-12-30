// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: effects. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/recursive_lock.h"

namespace Core::Binding {

/// a light as the effects move and colour it
struct LightNode {
    u8 unused_000[0x20];
    u8 dirty_bits;
    u8 unused_021[0xcf];
    float position[4];
    u8 unused_100[0x10];
    float rotation[4];
    u8 unused_120[0x120];
    u32 light_bits; ///< bit 0: on
    u8 unused_244[0x4];
    u8 colour[4]; ///< red, green, blue
    float intensity;
    u8 unused_250[0x8];
    u32 settings_word;
};
static_assert(offsetof(LightNode, dirty_bits) == 0x20);
static_assert(offsetof(LightNode, position) == 0xf0);
static_assert(offsetof(LightNode, rotation) == 0x110);
static_assert(offsetof(LightNode, light_bits) == 0x240);
static_assert(offsetof(LightNode, colour) == 0x248);
static_assert(offsetof(LightNode, intensity) == 0x24c);
static_assert(offsetof(LightNode, settings_word) == 0x258);

struct WindSettings {
    u8 unused_000[0x24];
    u8 switches; ///< bit 0 = the swing is off
};
static_assert(offsetof(WindSettings, switches) == 0x24);

/// a component that swings in the wind
struct WindSwing {
    u8 unused_000[0x178];
    u32 flags; ///< bit 0 = far from Trico
};
static_assert(offsetof(WindSwing, flags) == 0x178);

/// an entry of the list of water samplers
struct SamplerEntry {
    u64 sampler; ///< the WaterSampler
    u64 value; ///< copied along with it
};
static_assert(offsetof(SamplerEntry, sampler) == 0x0);
static_assert(offsetof(SamplerEntry, value) == 0x8);
static_assert(sizeof(SamplerEntry) == 0x10);

struct WaterSampler {
    u8 unused_000[0x38];
    u64 target; ///< the SceneNode it follows
};
static_assert(offsetof(WaterSampler, target) == 0x38);

struct WaterBody {
    u8 unused_000[0x30];
    u32 live;
    u8 unused_034[0x68];
    u8 state_bits; ///< bit 0 = asleep
    u8 sampling_bits; ///< bit 0 is cleared when the body is not sampled
    u8 unused_09e[0x42];
    u32 busy;
    u32 has_samples;
};
static_assert(offsetof(WaterBody, live) == 0x30);
static_assert(offsetof(WaterBody, state_bits) == 0x9c);
static_assert(offsetof(WaterBody, sampling_bits) == 0x9d);
static_assert(offsetof(WaterBody, busy) == 0xe0);
static_assert(offsetof(WaterBody, has_samples) == 0xe4);

struct ElectricityManager {
    u8 unused_000[0x280];
    GameArray effects; ///< of ElectricEffect
    u64 first_link; ///< a ListNode, its item an ElectricLink
    u8 unused_2a0[0x8];
    RecursiveLock lock;
    u8 unused_2c0[0x38];
    GameArray pending; ///< effects to let go
};
static_assert(offsetof(ElectricityManager, effects) == 0x280);
static_assert(offsetof(ElectricityManager, first_link) == 0x298);
static_assert(offsetof(ElectricityManager, lock) == 0x2a8);
static_assert(offsetof(ElectricityManager, pending) == 0x2f8);

struct ElectricEffect {
    u8 unused_000[0x20];
    u32 removal_wanted;
    u8 unused_024[0xc];
    u32 live;
};
static_assert(offsetof(ElectricEffect, removal_wanted) == 0x20);
static_assert(offsetof(ElectricEffect, live) == 0x30);

/// a chain of lights between two objects
/// one of the sparks that run along an electric link
struct LinkSpark {
    u8 unused_000[0x80];
    float phases[2]; ///< the link's
    u8 unused_088[0x18];
    float age;
    float life_time;
    float time_left; ///< with life_time: above 0 = it still lives
    u8 unused_0ac[0x20];
    float age_speed;
    u32 active;
    u8 unused_0d4[0xc];
};
static_assert(offsetof(LinkSpark, phases) == 0x80);
static_assert(offsetof(LinkSpark, age) == 0xa0);
static_assert(offsetof(LinkSpark, life_time) == 0xa4);
static_assert(offsetof(LinkSpark, time_left) == 0xa8);
static_assert(offsetof(LinkSpark, age_speed) == 0xcc);
static_assert(offsetof(LinkSpark, active) == 0xd0);
static_assert(sizeof(LinkSpark) == 0xe0);

struct ElectricLink {
    u8 unused_000[0x50];
    float end_offset[3]; ///< added to the position of the end object
    u8 unused_05c[0x4];
    float phases[2];
    u8 unused_068[0x8];
    LinkSpark sparks[20];
    u64 start; ///< the ObjectComponent it starts from
    u64 end; ///< the ObjectComponent it goes to
    u64 settings; ///< the ElectricSettings
    GameArray nodes; ///< of LightNode
    GameArray node_lives; ///< of NodeLife
};
static_assert(offsetof(ElectricLink, end_offset) == 0x50);
static_assert(offsetof(ElectricLink, phases) == 0x60);
static_assert(offsetof(ElectricLink, sparks) == 0x70);
static_assert(offsetof(ElectricLink, start) == 0x11f0);
static_assert(offsetof(ElectricLink, end) == 0x11f8);
static_assert(offsetof(ElectricLink, settings) == 0x1200);
static_assert(offsetof(ElectricLink, nodes) == 0x1208);
static_assert(offsetof(ElectricLink, node_lives) == 0x1220);

struct NodeLife {
    float time_left;
    float life_time;
};
static_assert(offsetof(NodeLife, time_left) == 0x0);
static_assert(offsetof(NodeLife, life_time) == 0x4);
static_assert(sizeof(NodeLife) == 0x8);

struct ElectricSettings {
    u8 unused_000[0xc4];
    float intensity;
    u8 unused_0c8[0x8];
    u8 colour[4];
    float intensity_range; ///< added to intensity over a node's life
    float node_spacing;
    u32 node_word;
    u8 unused_0e0[0x18];
    float first_phase_speed;
    u8 unused_0fc[0xc];
    float second_phase_speed;
};
static_assert(offsetof(ElectricSettings, intensity) == 0xc4);
static_assert(offsetof(ElectricSettings, colour) == 0xd0);
static_assert(offsetof(ElectricSettings, intensity_range) == 0xd4);
static_assert(offsetof(ElectricSettings, node_spacing) == 0xd8);
static_assert(offsetof(ElectricSettings, node_word) == 0xdc);
static_assert(offsetof(ElectricSettings, first_phase_speed) == 0xf8);
static_assert(offsetof(ElectricSettings, second_phase_speed) == 0x108);

struct FlickerLightManager {
    u8 unused_000[0x10];
    u64 fresh_lights; ///< first of the lights added since the last frame
    u64 dropped_lights;
    u64 live_lights;
    GameArray lights; ///< of FlickerLight
    u32 light_count;
    u32 fresh_lock;
};
static_assert(offsetof(FlickerLightManager, fresh_lights) == 0x10);
static_assert(offsetof(FlickerLightManager, dropped_lights) == 0x18);
static_assert(offsetof(FlickerLightManager, live_lights) == 0x20);
static_assert(offsetof(FlickerLightManager, lights) == 0x28);
static_assert(offsetof(FlickerLightManager, light_count) == 0x40);
static_assert(offsetof(FlickerLightManager, fresh_lock) == 0x44);

struct FlickerLight {
    u8 unused_000[0x28];
    u64 node; ///< the LightNode
    u8 unused_030[0x8];
    u64 link; ///< the manager's lists go through it
    u8 unused_040[0x8];
    float phase; ///< of the noise; -1 = pick a new one
    u8 unused_04c[0x4];
    float base_position[4];
    float position[4];
    u32 flags; ///< bit 0 = off, bit 1 = intensity, bit 2 = position, bit 3 = colour
    float speed;
    float intensity;
    float intensity_range;
    float position_range[3];
    float position_step; ///< between the noise values of the three axes
    u8 colour[4];
    float colour_intensity; ///< the intensity while the colour flickers too
    u8 unused_098[0x8];
    float colour_ranges[3]; ///< blue, green, red
    float colour_intensity_range;
};
static_assert(offsetof(FlickerLight, node) == 0x28);
static_assert(offsetof(FlickerLight, link) == 0x38);
static_assert(offsetof(FlickerLight, phase) == 0x48);
static_assert(offsetof(FlickerLight, base_position) == 0x50);
static_assert(offsetof(FlickerLight, position) == 0x60);
static_assert(offsetof(FlickerLight, flags) == 0x70);
static_assert(offsetof(FlickerLight, speed) == 0x74);
static_assert(offsetof(FlickerLight, intensity) == 0x78);
static_assert(offsetof(FlickerLight, intensity_range) == 0x7c);
static_assert(offsetof(FlickerLight, position_range) == 0x80);
static_assert(offsetof(FlickerLight, position_step) == 0x8c);
static_assert(offsetof(FlickerLight, colour) == 0x90);
static_assert(offsetof(FlickerLight, colour_intensity) == 0x94);
static_assert(offsetof(FlickerLight, colour_ranges) == 0xa0);
static_assert(offsetof(FlickerLight, colour_intensity_range) == 0xac);

} // namespace Core::Binding
