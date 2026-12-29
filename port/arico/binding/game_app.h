// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: game app. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// the game application (the global at App)
struct GameApp {
    u8 unused_000[0x8];
    GameArray pending_callbacks; ///< of PendingCallback
    u32 callbacks_waiting; ///< 1 while pending_callbacks is not empty; also read as "an overlay covers the game"
    u8 unused_024[0x4];
    u64 file_system; ///< the object that opens and lists files
    u64 game_state; ///< address of the game's own state (GameState)
    u64 resource_manager; ///< address of the ResourceManager
    u64 script_manager; ///< address of the script manager (ScriptManager)
    u64 graphics; ///< address of the graphics owner
    u64 mode_settings; ///< address of the mode settings (ModeSettings)
    u64 frame_data[2]; ///< each a FrameData; frame_data_index says which is being filled
    u64 frame_records[2]; ///< the FrameRecord of each side
    u64 overlay_batches[2]; ///< addresses of the overlay batches, picked by overlay_index
    u32 frame_data_index;
    u32 frame_index; ///< the entry of frame_records in use
    u32 overlay_index; ///< the entry of overlay_batches in use
    u8 unused_094[0x4];
    u64 hud_state;
    u8 unused_0a0[0x8];
    u64 scene; ///< address of the drawn scene
    u64 physics_manager; ///< address of the physics manager (PhysicsManager)
    u64 animation_manager; ///< address of the animation manager
    u64 ragdoll_manager; ///< address of the ragdoll manager
    u8 unused_0c8[0x8];
    u64 event_manager; ///< address of the event manager (EventManager)
    u8 unused_0d8[0x10];
    u64 config; ///< the GameConfig
    u64 particle_manager; ///< address of the particle manager
    u64 modifier_manager; ///< address of the modifier manager (ModifierManager)
    u64 sound_manager; ///< address of the sound manager
    u64 world; ///< address of the world (World)
    u64 debug_manager; ///< address of the debug manager
    u64 screen_target; ///< the ViewOutput
    u8 unused_120[0x6c];
    float run_time; ///< seconds
    float raw_frame_time; ///< the frame's step for work that ignores the pause
    float real_step; ///< time step of the running frame before slow motion; 0 while the game is paused
    float guide_step; ///< step of the guides and of the spell; 0: they stand still
    float scaled_step; ///< time step of the running frame, in seconds
    float camera_step; ///< the time step the camera takes, s
    float step_error;
    u32 frame_number;
    u32 world_step_result;
    float time_scale; ///< multiplied into scaled_step
    u8 unused_1b4[0x4];
    float second_time_scale; ///< slow motion asked for by the play; multiplied into the step as well
    u32 paused; ///< 0: the world runs
    u8 unused_1c0[0x8];
    u32 restart_wanted;
    u8 unused_1cc[0xc];
    u32 display_width;
    u32 display_height;
    u32 config_word; ///< the GameConfig's kept_word
    u32 mode_above_0; ///< what the GameConfig's mode is, as yes or no
    u32 mode_above_1;
    u32 mode_is_3;
    u32 config_flag; ///< bit 0 of the GameConfig's flags
    u32 debug_view; ///< which parts of the game draw their debug shapes
    u32 exit_wanted; ///< not 0: the game ends; resource requests are refused
    s32 exit_code; ///< -1 until the start-up has finished
    u32 no_screen_origin; ///< 0 = the origin of the ViewOutput counts
    u32 option_n; ///< cleared by the -n argument
    u32 option_copy; ///< set by the -copy argument
    u32 option_reboot; ///< set by the -reboot argument
    u32 option_force_large; ///< set by the -force2k argument
    u8 unused_214[0xc24];
    float first_stick[2]; ///< of pad 0; pad 1 is 0x20 further on, the same for the next three
    float first_stick_strength;
    float second_stick[2];
    float second_stick_strength;
    u8 unused_e50[0x2c];
    u32 pad_buttons;
    u8 unused_e80[0xb0];
    u64 spill_table;
    u32 option_mode; ///< 1: the check of the options is left out
    s32 argument_count;
    u64 arguments;
    u64 program_name;
    u64 user_record; ///< address of the UserRecord
    u64 install_dialog; ///< address of the InstallDialog
    u8 unused_f60[0x8];
    u64 trophy_queue; ///< address of the TrophyQueue
    u64 log_object;
    u8 unused_f78[0x8];
    u32 camera_cut_wanted;
    u8 unused_f84[0x4];
    u32 keep_allocators;
};
static_assert(offsetof(GameApp, pending_callbacks) == 0x8);
static_assert(offsetof(GameApp, callbacks_waiting) == 0x20);
static_assert(offsetof(GameApp, file_system) == 0x28);
static_assert(offsetof(GameApp, game_state) == 0x30);
static_assert(offsetof(GameApp, resource_manager) == 0x38);
static_assert(offsetof(GameApp, script_manager) == 0x40);
static_assert(offsetof(GameApp, graphics) == 0x48);
static_assert(offsetof(GameApp, mode_settings) == 0x50);
static_assert(offsetof(GameApp, frame_data) == 0x58);
static_assert(offsetof(GameApp, frame_records) == 0x68);
static_assert(offsetof(GameApp, overlay_batches) == 0x78);
static_assert(offsetof(GameApp, frame_data_index) == 0x88);
static_assert(offsetof(GameApp, frame_index) == 0x8c);
static_assert(offsetof(GameApp, overlay_index) == 0x90);
static_assert(offsetof(GameApp, hud_state) == 0x98);
static_assert(offsetof(GameApp, scene) == 0xa8);
static_assert(offsetof(GameApp, physics_manager) == 0xb0);
static_assert(offsetof(GameApp, animation_manager) == 0xb8);
static_assert(offsetof(GameApp, ragdoll_manager) == 0xc0);
static_assert(offsetof(GameApp, event_manager) == 0xd0);
static_assert(offsetof(GameApp, config) == 0xe8);
static_assert(offsetof(GameApp, particle_manager) == 0xf0);
static_assert(offsetof(GameApp, modifier_manager) == 0xf8);
static_assert(offsetof(GameApp, sound_manager) == 0x100);
static_assert(offsetof(GameApp, world) == 0x108);
static_assert(offsetof(GameApp, debug_manager) == 0x110);
static_assert(offsetof(GameApp, screen_target) == 0x118);
static_assert(offsetof(GameApp, run_time) == 0x18c);
static_assert(offsetof(GameApp, raw_frame_time) == 0x190);
static_assert(offsetof(GameApp, real_step) == 0x194);
static_assert(offsetof(GameApp, guide_step) == 0x198);
static_assert(offsetof(GameApp, scaled_step) == 0x19c);
static_assert(offsetof(GameApp, camera_step) == 0x1a0);
static_assert(offsetof(GameApp, step_error) == 0x1a4);
static_assert(offsetof(GameApp, frame_number) == 0x1a8);
static_assert(offsetof(GameApp, world_step_result) == 0x1ac);
static_assert(offsetof(GameApp, time_scale) == 0x1b0);
static_assert(offsetof(GameApp, second_time_scale) == 0x1b8);
static_assert(offsetof(GameApp, paused) == 0x1bc);
static_assert(offsetof(GameApp, restart_wanted) == 0x1c8);
static_assert(offsetof(GameApp, display_width) == 0x1d8);
static_assert(offsetof(GameApp, display_height) == 0x1dc);
static_assert(offsetof(GameApp, config_word) == 0x1e0);
static_assert(offsetof(GameApp, mode_above_0) == 0x1e4);
static_assert(offsetof(GameApp, mode_above_1) == 0x1e8);
static_assert(offsetof(GameApp, mode_is_3) == 0x1ec);
static_assert(offsetof(GameApp, config_flag) == 0x1f0);
static_assert(offsetof(GameApp, debug_view) == 0x1f4);
static_assert(offsetof(GameApp, exit_wanted) == 0x1f8);
static_assert(offsetof(GameApp, exit_code) == 0x1fc);
static_assert(offsetof(GameApp, no_screen_origin) == 0x200);
static_assert(offsetof(GameApp, option_n) == 0x204);
static_assert(offsetof(GameApp, option_copy) == 0x208);
static_assert(offsetof(GameApp, option_reboot) == 0x20c);
static_assert(offsetof(GameApp, option_force_large) == 0x210);
static_assert(offsetof(GameApp, first_stick) == 0xe38);
static_assert(offsetof(GameApp, first_stick_strength) == 0xe40);
static_assert(offsetof(GameApp, second_stick) == 0xe44);
static_assert(offsetof(GameApp, second_stick_strength) == 0xe4c);
static_assert(offsetof(GameApp, pad_buttons) == 0xe7c);
static_assert(offsetof(GameApp, spill_table) == 0xf30);
static_assert(offsetof(GameApp, option_mode) == 0xf38);
static_assert(offsetof(GameApp, argument_count) == 0xf3c);
static_assert(offsetof(GameApp, arguments) == 0xf40);
static_assert(offsetof(GameApp, program_name) == 0xf48);
static_assert(offsetof(GameApp, user_record) == 0xf50);
static_assert(offsetof(GameApp, install_dialog) == 0xf58);
static_assert(offsetof(GameApp, trophy_queue) == 0xf68);
static_assert(offsetof(GameApp, log_object) == 0xf70);
static_assert(offsetof(GameApp, camera_cut_wanted) == 0xf80);
static_assert(offsetof(GameApp, keep_allocators) == 0xf88);

/// the jobs of the frame
struct JobService {
    u8 unused_000[0x138];
    GameArray jobs; ///< pointers to FrameJob
};
static_assert(offsetof(JobService, jobs) == 0x138);

struct FrameJob {
    u8 unused_000[0x74];
    u32 kind; ///< 2 = records on the async compute context
};
static_assert(offsetof(FrameJob, kind) == 0x74);

struct RenderSystem {
    u8 unused_000[0x130];
    u64 shadow_settings; ///< address of ShadowMapSettings
};
static_assert(offsetof(RenderSystem, shadow_settings) == 0x130);

struct GameConfig {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x24];
    s32 frame_buffers; ///< 1 to 4
    u8 unused_034[0x4];
    u32 display_width;
    u32 display_height;
    u64 screen;
    u64 cleared_long; ///< 0 at the start
    u8 unused_050[0x14];
    u32 kept_word; ///< copied to the GameApp
    s32 mode; ///< 1 at the start; the GameApp keeps what it compares to
    u32 flags; ///< bit 3 = the scene's list of batch items is kept from frame to frame
    u8 unused_070[0x18];
    u32 mode_name; ///< id in the name table; the -M argument sets it
    u8 unused_08c[0x4];
    u32 data_root; ///< name of the data folder
    u32 asset_root; ///< name of the asset folder
};
static_assert(offsetof(GameConfig, references) == 0x8);
static_assert(offsetof(GameConfig, frame_buffers) == 0x30);
static_assert(offsetof(GameConfig, display_width) == 0x38);
static_assert(offsetof(GameConfig, display_height) == 0x3c);
static_assert(offsetof(GameConfig, screen) == 0x40);
static_assert(offsetof(GameConfig, cleared_long) == 0x48);
static_assert(offsetof(GameConfig, kept_word) == 0x64);
static_assert(offsetof(GameConfig, mode) == 0x68);
static_assert(offsetof(GameConfig, flags) == 0x6c);
static_assert(offsetof(GameConfig, mode_name) == 0x88);
static_assert(offsetof(GameConfig, data_root) == 0x90);
static_assert(offsetof(GameConfig, asset_root) == 0x94);

struct GpuPool {
    u8 unused_000[0x100d0];
    s64 free_bytes; ///< as counted at the last frame
};
static_assert(offsetof(GpuPool, free_bytes) == 0x100d0);

/// a function the main loop calls every frame until it returns non-zero
struct PendingCallback {
    u64 function;
    u64 argument;
};
static_assert(offsetof(PendingCallback, function) == 0x0);
static_assert(offsetof(PendingCallback, argument) == 0x8);
static_assert(sizeof(PendingCallback) == 0x10);

struct DebugManager {
    u8 unused_000[0x30];
    u8 state_bits; ///< bit 1 = write a line for every frame
};
static_assert(offsetof(DebugManager, state_bits) == 0x30);

/// "the on-screen display's state, as far as we copy into it"
struct HudState {
    u8 unused_000[0xc];
    u32 mode;
};
static_assert(offsetof(HudState, mode) == 0xc);

/// bytes of the object the game keeps its log in (GameApp::log_object)
inline constexpr u32 LogObjectBytes = 0x30;

} // namespace Core::Binding
