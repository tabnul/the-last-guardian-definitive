// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: game state. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct PlayerManager {
    u8 unused_000[0x98];
    u64 player_node; ///< its SceneNode
    u8 unused_0a0[0x148];
    u64 player; ///< address of the player's object
    u8 unused_1f0[0xe2c];
    float environment_factors[2];
    u8 unused_1024[0x124];
    u64 environment_target; ///< address of the object the environment is applied to
};
static_assert(offsetof(PlayerManager, player_node) == 0x98);
static_assert(offsetof(PlayerManager, player) == 0x1e8);
static_assert(offsetof(PlayerManager, environment_factors) == 0x101c);
static_assert(offsetof(PlayerManager, environment_target) == 0x1148);

struct ModeSettings {
    u8 unused_000[0x100];
    u32 mode_bits; ///< bit 2: starting or restarting, bit 3: scripts are told the game is paused
    u32 world_step_unbounded; ///< 0 = the world step gets 2000 microseconds a frame
    u8 unused_108[0xb0];
    u32 load_pending; ///< set to 0 at every kick of the loader
};
static_assert(offsetof(ModeSettings, mode_bits) == 0x100);
static_assert(offsetof(ModeSettings, world_step_unbounded) == 0x104);
static_assert(offsetof(ModeSettings, load_pending) == 0x1b8);

/// the parts of the running game (the address held by the global at Game)
struct GameState {
    u8 unused_000[0x20];
    u64 sensors; ///< the SensorSet
    u64 controller_set; ///< the ControllerSet
    u8 unused_030[0x8];
    u64 ai_world; ///< the AiManager
    u64 player_manager; ///< address of the PlayerManager
    u64 object_manager; ///< address of the ObjectManager
    u64 electricity; ///< the ElectricityManager
    u64 trico_physics; ///< the TricoPhysics; it also has the spears
    u8 unused_060[0x10];
    u64 guide_world; ///< told when the camera's name lists are ready; asked whether a character is guided
    u64 sound_task; ///< the SoundTask
    u64 ordered_task; ///< the task the frame limiter puts before or after the Lua task
    u8 unused_088[0x8];
    u64 point_trackers; ///< address of the PointTrackerManager
    u64 delayed_tasks; ///< the DelayedTasks; it also has the current view
    u8 unused_0a0[0x8];
    u64 trico_particles; ///< the TricoParticleManager
    u8 unused_0b0[0x8];
    u64 screen_effects; ///< the ScreenEffects; it also has the play bits
    u64 flicker_lights; ///< the FlickerLightManager
    u64 small_animal_manager; ///< SmallAnimalManager
    u64 parameter_holder; ///< address of the ParameterHolder
    u8 unused_0d8[0x28];
    u64 hud; ///< address of the Hud
    u64 save_data; ///< address of the SaveData
    u8 unused_110[0x10];
    u64 penetration_solver; ///< the PenetrationSolver
    u64 menu_mode; ///< address of the MenuMode
    u8 unused_130[0x8];
    u64 tracking_manager; ///< address of the TrackingManager
    float time_scales[4]; ///< 1: full speed; [1] is the spell's
    u8 unused_150[0x8];
    u64 frame_time_stamp; ///< CPU clock count when the frame began
    u8 unused_160[0x24];
    u32 play_bits; ///< bit 0: the camera manager runs its debug step, bit 1: play time counts
    u32 next_play_bits; ///< play_bits of the next frame
    u8 unused_18c[0x10];
    u32 frame_rate_mode; ///< the mode the task order was last made for (mode_bits bit 3 of the settings)
};
static_assert(offsetof(GameState, sensors) == 0x20);
static_assert(offsetof(GameState, controller_set) == 0x28);
static_assert(offsetof(GameState, ai_world) == 0x38);
static_assert(offsetof(GameState, player_manager) == 0x40);
static_assert(offsetof(GameState, object_manager) == 0x48);
static_assert(offsetof(GameState, electricity) == 0x50);
static_assert(offsetof(GameState, trico_physics) == 0x58);
static_assert(offsetof(GameState, guide_world) == 0x70);
static_assert(offsetof(GameState, sound_task) == 0x78);
static_assert(offsetof(GameState, ordered_task) == 0x80);
static_assert(offsetof(GameState, point_trackers) == 0x90);
static_assert(offsetof(GameState, delayed_tasks) == 0x98);
static_assert(offsetof(GameState, trico_particles) == 0xa8);
static_assert(offsetof(GameState, screen_effects) == 0xb8);
static_assert(offsetof(GameState, flicker_lights) == 0xc0);
static_assert(offsetof(GameState, small_animal_manager) == 0xc8);
static_assert(offsetof(GameState, parameter_holder) == 0xd0);
static_assert(offsetof(GameState, hud) == 0x100);
static_assert(offsetof(GameState, save_data) == 0x108);
static_assert(offsetof(GameState, penetration_solver) == 0x120);
static_assert(offsetof(GameState, menu_mode) == 0x128);
static_assert(offsetof(GameState, tracking_manager) == 0x138);
static_assert(offsetof(GameState, time_scales) == 0x140);
static_assert(offsetof(GameState, frame_time_stamp) == 0x158);
static_assert(offsetof(GameState, play_bits) == 0x184);
static_assert(offsetof(GameState, next_play_bits) == 0x188);
static_assert(offsetof(GameState, frame_rate_mode) == 0x19c);

struct GameView {
    u8 unused_000[0x31e30];
    u64 point_list; ///< the list of points starts here
};
static_assert(offsetof(GameView, point_list) == 0x31e30);

/// what the game wants done to the whole picture, and whether play is paused
struct ScreenEffects {
    u8 unused_000[0x24];
    float brightness; ///< set by the camera's fade
    float brightness_scales[2];
    float first_color[3];
    float first_amount;
    float second_color[3];
    float second_amount;
    float third_color[3];
    float third_amount;
    u32 state_bits; ///< 1: off, 2: playing (or colours left of the picture), 4: paused (or colours left of the picture)
};
static_assert(offsetof(ScreenEffects, brightness) == 0x24);
static_assert(offsetof(ScreenEffects, brightness_scales) == 0x28);
static_assert(offsetof(ScreenEffects, first_color) == 0x30);
static_assert(offsetof(ScreenEffects, first_amount) == 0x3c);
static_assert(offsetof(ScreenEffects, second_color) == 0x40);
static_assert(offsetof(ScreenEffects, second_amount) == 0x4c);
static_assert(offsetof(ScreenEffects, third_color) == 0x50);
static_assert(offsetof(ScreenEffects, third_amount) == 0x5c);
static_assert(offsetof(ScreenEffects, state_bits) == 0x60);

struct StickSettings {
    u8 unused_000[0x40];
    float second_stick_speed[2];
};
static_assert(offsetof(StickSettings, second_stick_speed) == 0x40);

/// "the task the frame limiter orders" 
struct OrderedTask {
    u8 unused_000[0x1c8];
    u64 break_state; ///< a BreakState
};
static_assert(offsetof(OrderedTask, break_state) == 0x1c8);

/// "shared state of the breakable markers"
struct BreakState {
    u8 unused_000[0x30];
    s32 mode; ///< 1 or 2 = the markers wait
    u8 unused_034[0x8];
    s32 paused; ///< 1 = the markers wait
    u8 unused_040[0x24];
    s32 step;
};
static_assert(offsetof(BreakState, mode) == 0x30);
static_assert(offsetof(BreakState, paused) == 0x3c);
static_assert(offsetof(BreakState, step) == 0x64);

} // namespace Core::Binding
