// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: user settings changed at run time from the in-game menu (tlg_overlay.h) and kept
// in tlg.ini (TLG_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once
#include "tlg_perf_stats.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace TlgSettings {

/// A text setting that one thread (the menu) can change while others read it. std::string itself
/// is not safe for that, so every access takes a small lock and readers get their own copy.
class LockedText {
public:
    std::string Get() const {
        std::lock_guard<std::mutex> lock{mutex};
        return text;
    }
    void Set(std::string value) {
        std::lock_guard<std::mutex> lock{mutex};
        text = std::move(value);
    }

private:
    mutable std::mutex mutex;
    std::string text;
};

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerXess = 6,
                      UpscalerCount };
/// FSR 4 v07 or FSR 4.1.1: the same inputs, settings and placement in the frame.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411;
}
/// Quality: the render size relative to the output. Native AA renders at the output size;
/// Quality .. Ultra Performance render smaller and the upscaler (DLSS, FSR 3.1, FSR 4 or the
/// game's own pass) enlarges; Super150 / Super200 (experimental) render larger and the game's
/// own pass shrinks (needs the GPU heap above 4 GiB, scripts/tlg_patches.py). The render size
/// is a startup patch: a change takes a restart.
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, Super150, Super200,
                    PresetCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };

/// Live output resolutions: the upscaler's output and the UI host targets.
inline constexpr int OutputWidths[] = {1280, 1920, 2560, 3840};
inline constexpr int OutputHeights[] = {720, 1080, 1440, 2160};
inline constexpr int OutputCount = 4;
inline constexpr int OutputDefault = 1; ///< 1920x1080, the game's own size

/// Controller buttons as bits: SDL_GamepadButton numbers, the triggers above them.
enum PadCombo : uint32_t {
    PadCross = 1u << 0, PadCircle = 1u << 1, PadSquare = 1u << 2, PadTriangle = 1u << 3,
    PadShare = 1u << 4, PadPs = 1u << 5, PadOptions = 1u << 6, PadL3 = 1u << 7, PadR3 = 1u << 8,
    PadL1 = 1u << 9, PadR1 = 1u << 10, PadUp = 1u << 11, PadDown = 1u << 12, PadLeft = 1u << 13,
    PadRight = 1u << 14, PadTouchpad = 1u << 20, PadL2 = 1u << 24, PadR2 = 1u << 25,
    PadComboQuit = PadShare | PadOptions, PadComboMenu = PadR3 | PadL2, PadComboQa = PadL1 | PadL3,
    PadComboPhoto = PadL3 | PadR3,
};
/// Keyboard quit key (tlg.ini quit_key, "ctrl+x"): modifier bits, and the key as 'a'..'z',
/// '0'..'9' or QuitKeyF1 + n (F1..F12); key 0 = off.
enum QuitKey : uint32_t {
    QuitModCtrl = 1u << 0, QuitModAlt = 1u << 1, QuitModShift = 1u << 2, QuitKeyF1 = 0x100,
    QuitKeyDefaultMods = QuitModCtrl, QuitKeyDefaultKey = 'x',
};

struct Values {
    std::atomic<int> upscaler{UpscalerFsr3};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{1.75f};
    std::atomic<bool> jitter{true};
    /// Debug (TLG_JITTER_DEBUG=1): F6 asks the rasterizer for a marked draw map of one frame.
    std::atomic<bool> jitter_mark{false};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{false};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    /// FSR 3 fVelocityFactor 0..1: how much motion cuts the history (1 = AMD's default, the
    /// history drops to 15% from half a 4K pixel per frame; 0 keeps it while moving).
    std::atomic<float> fsr_velocity{1.0f};
    /// NVSDK_NGX_DLSS_Hint_Render_Preset for every DLSS mode (0 = the driver's default,
    /// 1..15 = presets A..O, e.g. 11 = K).
    std::atomic<int> dlss_preset{0};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{false};
    /// DLAA (NVIDIA DLSS at native size on the game's motion vectors, vk_temporal_upscaler);
    /// off: the game's own SMAA only. F8 switches it (a label shows which one for a moment).
    std::atomic<bool> dlaa{true};
    /// With dlaa off at native size: the game's own SMAA (true, "Game's own") or no anti-aliasing
    /// at all (false, "Off"; its weight pass is cleared). Choosing any upscaler sets it back.
    std::atomic<bool> game_smaa{true};
    /// Debug (launcher, at start; tlg_lua.cpp): the game's level select and QA menu.
    std::atomic<bool> level_select{false};
    /// Enhancements (menu, live): shadow map resolution as a multiple of the game's 2048
    /// (1 or 2; vk_scene_resolution SetShadowScale). 4 (8192) was removed: no visible gain.
    std::atomic<int> shadow_scale{1};
    /// Game effects (menu, live): percent of the game's own value, written into its
    /// post-process and camera objects through Lua (tlg_lua.cpp). 100 = as shipped.
    std::atomic<int> bloom{100}, dof{100}, motion_blur{100}, vignette{0},
        ssao{100}, ssr{100}, game_sharpen{100}, shadow_distance{100}, trico_feathers{100},
        boy_wind{100}, tree_wind{100}, fog_distance{100}, haze_fringe{0};
    /// Grass animated every frame (1, default) or every 4th frame as shipped (0); tlg_lua.cpp.
    std::atomic<int> grass_smooth{1};
    /// Lite shadows (1) or as shipped (0): the closest of the sun's four shadow layers left out
    /// (first split distance -1), as the game's own *_Lite cascade presets do; tlg_lua.cpp.
    std::atomic<int> shadow_lite{0};
    /// Shadow timing (Arico Engine only): 0 = every shadow map every frame (default, as shipped), 1 = the far
    /// maps redrawn less often (nearest every frame, next every 2nd, far ones every 3rd); native_render_scene.cpp.
    std::atomic<int> shadow_stagger{0};
    /// Feathers and other fur drawn (Arico Engine only, live): 100 = all (default), 50 = every second, 33 = every third; the rest moves on unseen (native_vkb_compute.cpp FeatherPipeline).
    std::atomic<int> feather_count{100};
    /// The fog's cells across the picture (Arico Engine only, from the next start): 100 = 128 x 72 as shipped, below = half of both; native_post_effects.cpp.
    std::atomic<int> fog_detail{100};
    /// Engine mode (issue 88): 0 = by the graphics card in use (default), 1 = for a card of its own, 2 = for graphics inside the processor. How the engine works, never the look;
    /// from the next start (native/engine_preset.h).
    std::atomic<int> engine_preset{0};
    /// Lab tab (menu, live; tuning tests): texture LOD bias under DLAA in quarter steps (-4 =
    /// -1.0, the DLSS guide value), anisotropic filtering forced on mipmapped textures (0 = the
    /// game's own), the half-resolution effect targets drawn at 2x (fog, particles, AO;
    /// vk_scene_resolution SetHalfScale) and the wind skinning frame skip (-1 = the game's 1).
    std::atomic<int> lod_bias{-4}, aniso{16}, half_scale{1}, wind_skip{-1};
    /// Texture pack (menu, live): 0 = off (default), n = TexturePackNames()[n - 1].
    std::atomic<int> texture_pack{0};
    /// Camera field of view in degrees (menu, live); 70 = as shipped.
    std::atomic<int> fov{70};
    /// Performance overlay (tlg_perf_stats.h): items shown, font size and background opacity
    /// in percent, corner (0 top left, 1 top right, 2 bottom left, 3 bottom right), layout
    /// (0 one line, 1 one item per line). menu_tab: the menu's last tab.
    std::atomic<unsigned> overlay_items{TlgPerfStats::DefaultItems};
    std::atomic<int> overlay_scale{100}, overlay_corner{1}, overlay_opacity{50}, overlay_layout{0};
    std::atomic<int> menu_tab{0};
    // Graphics (tlg_graphics.h). Live: applied on the next frame.
    std::atomic<int> display_mode{0};
    std::atomic<bool> vsync{true};
    std::atomic<int> fps_limit{0};
    /// The end credits' frame limit while they play (tlg_lua.cpp, from credits_fps), 0 = none.
    std::atomic<std::uint32_t> credits_fps_lock{0};
    /// Off: an async compile skips the draw, and a skipped exposure pass right after a load left the
    /// condor scene overexposed (2026-10-27). Not in tlg.ini or any menu; TLG_ASYNC_SHADERS=1 for tests.
    std::atomic<bool> async_shaders{false};
    std::atomic<bool> fsr1{false};
    std::atomic<bool> rcas{true};
    std::atomic<int> rcas_strength{75};
    /// Filters on the final image (postfx_pass.h, post_process.frag), all off by default:
    /// SMAA 1x, AMD CAS (replaces RCAS while on) and the color adjustments.
    std::atomic<bool> smaa{false};
    std::atomic<bool> cas{true};
    std::atomic<int> cas_strength{100};
    std::atomic<bool> color_adjust{true};
    std::atomic<float> brightness{0.0f}, contrast{1.0f}, saturation{1.0f}, color_gamma{1.0f};
    /// Set by the presenter: sharpening ran on the last frame (it needs FSR 1 when the game's
    /// image is smaller than the window).
    std::atomic<bool> rcas_applied{false};
    /// Set by the presenter: the game's image and the window it is shown in, in pixels.
    std::atomic<int> image_width{0}, image_height{0}, window_width{0}, window_height{0};
    std::atomic<int> frames_queued{1};
    /// Frame generation: 0 off, 1 DLSS, 2 FSR 3.1. Live; TLG_FG overrides it at start.
    std::atomic<int> frame_generation{0};
    /// A guest fault on GPU-written memory also downloads the arena's other GPU-written data, up
    /// to this many MiB (0: off). Live; TLG_BUFFER_READBACK_BATCH_MB overrides it.
    std::atomic<int> readback_batch{0};
    /// After each stage load, free the textures the new stage does not use (TextureCache::
    /// CleanUpAfterLoad). Off: as the emulator does it, they stay until VRAM runs short. Live.
    /// Off by default: the game still gets slower over many loads with it on (issue #20).
    std::atomic<bool> texture_cleanup{false};
    /// Texture cache cleanup keeps GPU-written images whose only valid copy is on the GPU (a CPU
    /// write next to them blocks the copy back) until VRAM is critical, instead of freeing them
    /// and losing that picture. From SpartanPort (@maze1377). Live. Off: freed as before.
    std::atomic<bool> keep_gpu_textures{true};
    /// Performance > Build shaders ahead (tlg.ini shader_prebuild, env TLG_SHADER_PREBUILD wins):
    /// at start the shader list next to the executable (ShaderList::Path) is built into the shader
    /// cache in the background, and a stage load waits for that build. On by default. Read at
    /// start only (startup_shader_prebuild); a change applies at the next start.
    std::atomic<bool> shader_prebuild{true};
    bool startup_shader_prebuild = true;
    /// Buffer memory return from v0.5.2 (SotC port, issue #38), each live, all on by default.
    /// arena_release: give buffer memory back when the game unmaps it (env TLG_ARENA_RELEASE).
    /// gc_live_budget: the texture collector follows the driver's budget (TLG_GC_LIVE_BUDGET).
    std::atomic<bool> arena_release{true};
    std::atomic<bool> gc_live_budget{true};
    /// End credits frame rate (tlg.ini credits_fps, env TLG_CREDITS_FPS=30|60|unlocked wins): 30, 60, 0 = unlimited.
    std::atomic<int> credits_fps{30};
    /// Slow motion above 30 FPS (s06 tail catch, s10 collapsing bridge; tlg.ini slow_motion, env
    /// TLG_SLOW_MOTION wins): 0 = keep it, at the full frame rate (default), 1 = skip it.
    std::atomic<int> slow_motion{0};
    /// Trico's drool, a feature the developers switched off before release (condorcommonslaver.lua;
    /// tlg.ini trico_drool, env TLG_TRICO_DROOL wins): 0 = off as shipped, 1 = always,
    /// 2 = as the developers planned (only while he wants a smell pot or the boy's smell bottle).
    std::atomic<int> trico_drool{0};
    /// Trico's helmet (tlg.ini trico_helmet, env TLG_TRICO_HELMET wins; tlg_lua.cpp Helmet):
    /// 0 = as the story has it, 1 = armour helmet, 2 = broken helmet, 3 = the other Trico's mask,
    /// 4 = none. Kept through story look changes and stage loads.
    std::atomic<int> trico_helmet{0};
    /// Trico's coat (Extras tab, live; tlg.ini trico_fur): percent of the game's own fur and feather
    /// length, 0..500, written into his FurTypes through Lua (tlg_lua.cpp Fur). 100 = as shipped.
    std::atomic<int> trico_fur{100};
    /// Button icons in the game's hints (issue #61; tlg.ini button_icons, env TLG_BUTTON_ICONS wins):
    /// 0 = automatic (follows the controller, keyboard or mouse used last), 1 = PlayStation (the
    /// game's own), 2 = Xbox, 3 = keyboard and mouse (issue #136). See IconMode().
    std::atomic<int> button_icons{0};
    /// Hide the game's button hints (issue #84; tlg.ini hide_hints, env TLG_HIDE_HINTS wins): the
    /// hint boxes are never shown, the game's tutorial logic runs on (tlg_lua.cpp HideHints). Live.
    std::atomic<bool> hide_hints{false};
    /// The trophy pop-up and chime on an unlock (issue #60; tlg.ini trophy_popup). Off: unlocks are
    /// still saved and listed in the Trophies tab, only the pop-up and sound are left out. Live.
    std::atomic<bool> trophy_popup{false};
    /// Not a setting: the controller used last is an Xbox-style one (runtime_pad.c, tlggpu_pad_kind).
    std::atomic<bool> pad_is_xbox{false};
    /// Not a setting: the keyboard or mouse was used last, not a controller (runtime_pad.c,
    /// tlggpu_input_device).
    std::atomic<bool> input_kbm{false};
    /// Not a setting: how much the game's Controls screen shows (its guideProgressNumber, set at every
    /// pause: tlg_lua.cpp "--TLGGUIDE"): 0 = the first buttons, 1 = Call Trico, 2 = the mirror too,
    /// 3 = all. With the mirror our Controls pictures are others (MirrorControls).
    std::atomic<int> guide_progress{0};
    /// The boy has the mirror: the game adds "Equip/Unequip Mirror" and a line to a DualShock's d-pad.
    bool MirrorControls() const { return guide_progress.load() >= 2; }
    /// What the hints show: 0 = PlayStation pad, 1 = Xbox pad, 2 = keyboard and mouse.
    int IconMode() const {
        const int icons = button_icons.load();
        if (icons == 1 || icons == 2) return icons - 1;
        if (icons == 3) return 2;
        return input_kbm.load() ? 2 : pad_is_xbox.load() ? 1 : 0;
    }
    /// The hints show an Xbox pad: picture swapped in vk_texture_pack.cpp, glow moved in tlg_lua.cpp.
    bool XboxIcons() const { return IconMode() == 1; }
    /// The hints show keys and the mouse (issue #136): tlg_keycaps.cpp draws the pictures.
    bool KeyboardIcons() const { return IconMode() == 2; }
    /// Trico's moves bar (Trico Tricks tab and the F12 bar, in game only): the favourite moves
    /// (tlg.ini trico_favourites, control command names, comma separated, at most 16; the menu
    /// thread only) and the last group shown (trico_bar_group: 0 = favourites, then the groups).
    std::string trico_favourites;
    std::atomic<int> trico_bar_group{0};
    /// Mods > All treasures (tlg.ini mod_treasures, env TLG_MOD_TREASURES wins): owns every treasure
    /// and opens the Treasures menu. Written to the save: turning it off takes nothing back.
    std::atomic<bool> mod_treasures{false};
    /// Boy's look (tlg.ini boy_look, env TLG_BOY_LOOK wins; tlg_lua.cpp BoyLook): 0 = the boy,
    /// 1..11 = one of the village children (the game's own models, built on the boy's skeleton).
    std::atomic<int> boy_look{0};
    /// Tattoos (tlg.ini boy_tattoos, env TLG_BOY_TATTOOS wins; tlg_lua.cpp Tattoos): 0 = as in the
    /// story, 1 none, 2 full, 3 full and glowing, 4 faded. The game's own tattoo level and glow, on the boy's
    /// skin material only; the save keeps its own level.
    std::atomic<int> boy_tattoos{0};
    /// Mods > ICO horns (tlg.ini mod_horns, env TLG_MOD_HORNS wins): the boy wears ICO-style horns
    /// (own models, tlg_lua.cpp Horns).
    std::atomic<bool> mod_horns{false};
    /// Mods > Foxtail toy (tlg.ini mod_foxtail, env TLG_MOD_FOXTAIL wins): the Trico Tricks buttons
    /// Foxtail and Foxtail play give the boy the cut foxtail toy (own model, tlg_lua.cpp FoxtailLua).
    std::atomic<bool> mod_foxtail{false};
    /// Mods > Restored trophy (tlg.ini mod_mischief, env TLG_MOD_MISCHIEF wins): the cut trophy
    /// TROPHY_Set_on_Sleeping_Trico ("Mischief") can be won again (tlg_lua.cpp MischiefLua).
    std::atomic<bool> mod_mischief{false};
    /// Mods > Trust meter (tlg.ini trust_meter, env TLG_TRUST_METER wins): Trico's trust in the boy
    /// (the game's own level per stage, 1-16), bottom left (tlg_overlay.cpp TrustMeter).
    /// 0 = off, 1 = always, 2 = only while the game's pause menu is open.
    std::atomic<int> trust_meter{0};
    /// Mods > Trico plays (tlg.ini mod_plays, env TLG_MOD_PLAYS wins): the developers' sealed act
    /// where he sniffs the boy and paws at him (tlg_lua.cpp Plays). On by default (user 2026-11-14).
    std::atomic<bool> mod_plays{true};
    /// Mods > Trico throws up (tlg.ini mod_throw_up, env TLG_MOD_THROW_UP wins): 0 = sealed as
    /// released, 1 = as the developers designed, after a stomach full of barrels (tlg_lua.cpp ThrowUp).
    std::atomic<int> mod_throw_up{0};
    /// Mods > Cut narrator hints (tlg.ini mod_hints, env TLG_MOD_HINTS wins): the 23 narrator
    /// hints cut on 2016-09-20 play again where their triggers are (tlg_lua.cpp CutHints). Off by
    /// default: they give puzzle solutions away.
    std::atomic<bool> mod_hints{false};
    /// Extras > Realistic tree shade (tlg.ini leaf_ao): darker ambient light inside tree crowns, 0 = off
    /// (default), 1..4 = low, medium, high, extreme. Live (LeafAoLive); TLG_LEAF_AO wins.
    std::atomic<int> leaf_ao{0};
    /// Set by tlg_lua.cpp when the game ends a stage load; the texture cache takes it.
    std::atomic<bool> stage_loaded{false};
    // Startup: tlg_run.py turns them into patches and environment variables; "Apply and restart".
    /// Display > Resolution (issue 368): the output size picked in the menu for the next start, an
    /// index into TlgGraphics::OutputSizes; -1 = none picked. Saved as tlg.ini resolution=WxH only
    /// while it differs from the size this launch runs at; the launcher takes it from there at the
    /// next start into its own setting (tlg_run.load_settings) and removes the line.
    std::atomic<int> resolution{-1};
    std::atomic<int> engine_fps{120};
    std::atomic<bool> deferred_readback{true};
    std::atomic<bool> stale_readback{true};
    /// The game's own HDR10 output (BT.2020 PQ) when Windows HDR is on (TLG_HDR overrides). Off by default (owner 2026-12-28). In tlg.ini `hdr10`: the older
    /// `hdr` was saved as 1 for everybody, chosen or not, so it is no longer read.
    std::atomic<bool> hdr{false};
    /// Photo mode with HDR on: next to the normal PNG also <name>-hdr.png, the HDR10 signal
    /// as it is (vk_presenter SaveScreenshot). Live.
    std::atomic<bool> photo_hdr{true};
    /// Set before an "Apply and restart"; cleared once the new launch shows the game. tlg_run.py
    /// restores the previous startup options when a launch never cleared it.
    std::atomic<bool> restart_unconfirmed{false};
    /// The output size this launch runs at (OutputSize), an index into OutputSizes; -1 = not listed.
    int startup_resolution = -1;
    int startup_engine_fps = 120;
    /// The engine rate this launch really runs at (tlg_run.py's TLG_ENGINE_FPS): 60 when the frame
    /// rate patch does not apply to this game build.
    std::atomic<int> applied_engine_fps{120};
    bool startup_deferred_readback = true, startup_stale_readback = true, startup_hdr = true;
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    std::atomic<int> output_res{OutputDefault}; ///< index into OutputWidths
    /// Live resolution and preset changes (launcher): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false};
    /// FSR 4 runs fast here (an RDNA 4 card, RX 9000): only then is it the default pick.
    std::atomic<bool> fsr4_fast{false};
    /// DLSS (tlg_dlss.dll, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};
    /// XeSS (Intel's libxess.dll, Windows) is ready, or why not (null before the device exists).
    std::atomic<bool> xess_supported{false};
    std::atomic<const char*> xess_problem{nullptr};
    /// DLSS frame generation (NVIDIA RTX 40 or newer) can run: -1 not checked yet, 0 no, 1 yes.
    /// Set by the presenter on its first frame.
    std::atomic<int> dlss_fg_supported{-1};

    // Mouse and keyboard (src/runtime_pad.c through tlggpu_input_settings, src/mouse_stick.h):
    // the mouse turns the camera (directly, or as the right stick). Live from the menu.
    std::atomic<bool> mouse_enabled{true}, mouse_invert_y{false};
    std::atomic<float> mouse_sensitivity{3.0f};
    /// Keyboard and mouse button remap (TLG_KEY_MAP syntax); written by Load only, read once.
    LockedText key_map;
    /// Sound output (src/runtime_audio.c through tlggpu_audio_settings), applied at the next start:
    /// the playback device's name (empty = system default) and "always send 7.1".
    LockedText audio_device;
    LockedText trophy_key; // tlg: PS4 trophy key, 32 hex digits (issue #60); empty = numbered trophies
    std::atomic<bool> audio_surround{false};
    /// Mute game sound (tlg.ini audio_mute): silences the game and the trophy chime, live from the menu.
    std::atomic<bool> audio_mute{false};
    /// Controller button combos (Controls tab + launcher Controller page, tlg.ini pad_combo_*):
    /// PadCombo bits. Quit game (held 2 s, tlg_overlay.cpp), our menu (tlg_overlay.cpp) and the
    /// QA menu of level_select (tlg_lua.cpp) and photo mode on/off (tlg_overlay.cpp). Defaults are the combos the port always used.
    std::atomic<uint32_t> combo_quit{PadComboQuit}, combo_menu{PadComboMenu}, combo_qa{PadComboQa},
        combo_photo{PadComboPhoto};
    /// Keyboard quit (Controls tab + launcher Controller page, tlg.ini quit_key; tlg_overlay.cpp):
    /// QuitKey modifier bits and key, key 0 = off. Default Ctrl+X (issue #86: the old fixed Alt+Q
    /// clashed with the RTSS overlay key).
    std::atomic<uint32_t> quit_key_mods{QuitKeyDefaultMods}, quit_key{QuitKeyDefaultKey};
    /// Photo mode buttons (Controls tab + launcher Controller page, tlg.ini pad_photo_*): one
    /// button each (PadCombo bit). Read by tlg_overlay.cpp, which hands the held state to the
    /// photo camera tick (TlgFun::PhotoPad). photo_invert_y: pushing the right stick forward
    /// looks down (default on, user 2026-11-16).
    std::atomic<uint32_t> photo_shot{PadCross}, photo_up{PadR2}, photo_down{PadL2}, photo_fast{PadR1},
        photo_slow{PadL1}, photo_help{PadUp}, photo_world{PadDown}, photo_sticks{PadLeft};
    std::atomic<bool> photo_invert_y{true};

    /// Startup settings for the explicit TLG_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerFsr3;
    bool startup_object_motion = true;
    int startup_output_res = OutputDefault;
    int startup_live_resolution = 0;
};

Values& Get();

/// "share+options" (tlg.ini) <-> PadCombo bits; unknown names are skipped, an empty result keeps `fallback`.
uint32_t ParseCombo(const std::string& text, uint32_t fallback);
std::string ComboText(uint32_t bits);
/// "Share + Options" for the menus; Xbox names ("View + Menu") while the game shows Xbox icons.
std::string ComboLabel(uint32_t bits);
/// "ctrl+x" / "alt+f4" / "off" (tlg.ini) <-> quit key; false (nothing changed) on unknown or not
/// allowed text. Allowed: a letter or a number with Ctrl or Alt, or F1..F12 (F9/F10 only with a
/// modifier: the port uses them alone). Same rule as the launcher (pad_page.py quit_key_allowed).
bool ParseQuitKey(const std::string& text, uint32_t& mods, uint32_t& key);
bool QuitKeyAllowed(uint32_t mods, uint32_t key);
std::string QuitKeyText(uint32_t mods, uint32_t key);
/// "Ctrl+X" for the menus, empty when off.
std::string QuitKeyLabel(uint32_t mods, uint32_t key);

/// Pack folders with an index.txt under TLG_TEXPACK_DIR (default "texpack"), sorted; read once.
const std::vector<std::string>& TexturePackNames();
/// Folder of pack `index` (1-based, as texture_pack).
std::string TexturePackDir(int index);

/// Graphics presets: the look settings (Image tab, texture rows of the Lab tab) as one set.
/// 0 = Stock (the game as shipped), 1 = Recommended (the defaults), 2 = Low-end PC (Stock with
/// shadows at 50% distance, Lite shadows and 1024 shadow maps), then the files presets/<name>.ini next to tlg.ini, sorted. The
/// launcher uses the same files.
constexpr int BuiltInPresets = 3;
std::vector<std::string> GraphicsPresetNames();
/// Sets the preset's values (live; the caller saves tlg.ini).
void ApplyGraphicsPreset(int index);
/// The preset the current values match, or -1 (Custom).
int MatchingGraphicsPreset();
/// Writes presets/<name>.ini from the current values; returns its index, or -1.
int SaveGraphicsPreset(const std::string& name);
/// Removes a saved preset (index BuiltInPresets and up).
void DeleteGraphicsPreset(int index);

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// An RDNA 4 card (RX 9000): AMD, PCI device range 0x75xx (Navi 48: 0x7550, 0x7551; Navi 44:
/// 0x7590). RDNA 3 is 0x74xx, RDNA 2 0x73xx. FSR 4 runs fast only there.
inline bool IsRdna4(uint32_t vendor, uint32_t device) {
    return vendor == 0x1002 && (device & 0xff00u) == 0x7500u;
}
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1 (AaCannotRun).
/// `fast`: FSR 4 runs fast on this card (IsRdna4): F8 and a preset with AA on pick it.
void ConfigureUpscalerSupport(bool fsr4, bool fsr411, bool fast = false);
/// After device creation: DLSS availability; a DLSS setting uses FSR 3.1 without it (AaCannotRun).
/// `files_missing`: its files are not in the game folder (else: the card or driver cannot run it).
void ConfigureDlssSupport(bool available, const char* problem, bool files_missing = false);
/// The renderer's XeSS check; kept in tlg.ini (xess_supported) for the launcher.
void ConfigureXessSupport(bool available, const char* problem, bool files_missing = false);
/// The presenter's DLSS frame generation check; kept in tlg.ini (dlss_fg_supported) for the launcher.
void ConfigureDlssFgSupport(bool available);
/// The frame rate settings rule frame generation out: the game runs at 30 FPS (launch mode or
/// Frame rate limit), where the made-up images stay on screen too long. The menus grey the row out.
bool FrameGenerationBlocked();
/// frame_generation as it really runs: 0 while blocked, while the end credits or a slow motion
/// scene hold the game at 30 FPS, and for DLSS on a card without it. The stored choice stays.
int EffectiveFrameGeneration();
/// The selected upscaler does not work here: runs FSR 3.1, while Save keeps the selection.
void FallBackToFsr3();
/// The one rule for an anti-aliasing choice that cannot run (both renderers; owner 2026-12-15:
/// "it just needs to run what you select", the fallback is always FSR 3.1, never silent).
/// `name`: what the player chose, as the menu names it ("DLSS", "FSR 4", "XeSS").
/// Every cause but AaStopped: this PC cannot run it as it is: FSR 3.1 runs and tlg.ini is
///   rewritten to fsr3 (not under TLG_UPSCALER), so the stale choice is gone.
/// AaStopped: it ran (or should have), then failed: FSR 3.1 until the next start; tlg.ini keeps it.
/// All write a log line (`why`, for us) and put a message on screen that says, in the player's
/// words, what happened and what helps (TakeAaNotice, the overlay's AaNoticeText).
enum AaProblem : int {
    AaFilesMissing,  ///< its files are not in the game folder: reinstalling the game puts them back
    AaNotOnThisCard, ///< this graphics card (or, for DLSS, its driver) cannot run it
    AaStartFailed,   ///< it should run here but did not start: a driver update may help
    AaStopped,       ///< it failed during play: FSR 3.1 until the game is restarted
};
void AaCannotRun(const char* name, AaProblem problem, const char* why = nullptr);
/// The message waiting for the overlay (it shows it once it draws): true with the chosen name
/// and the cause, at most once per AaCannotRun (the same name twice in a row is one).
bool TakeAaNotice(std::string& name, AaProblem& problem);
/// Startup-patched scene dimensions cannot change until the launcher prepares a new image.
bool FixedRenderSession();
int RenderPreset();
bool ResolutionNeedsRestart();
/// A startup graphics option differs from the one this launch started with.
bool GraphicsNeedRestart();
/// A Resolution row pick that differs from the size this launch runs at (issue 368).
bool ResolutionPending();
/// Realistic tree shade (leaf_ambient_occlusion_pass.cpp): the material entries the shader pass treats
/// as leaves (0: TLG_LEAF_AO=off, the pass is left out), read once at start.
unsigned LeafAoMaterials();
/// The live strength (0..1, 0 = off) and radius in metres, from TLG_LEAF_AO=<s>[,<r>] or else
/// the menu level. Called per compute dispatch.
void LeafAoLive(float& strength, float& radius);
/// TLG_SETTINGS_RELOAD=<file> (tests): when the file appears it is removed and tlg.ini is read
/// again, so a script can switch live options without the menu. Called once per frame.
void ReloadIfRequested();
/// Writes the file (menu changes).
void Save();

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ..., 0.5 supersampling 200%).
float PresetScale(int preset);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);
/// The render size of a quality preset for an output size (both sides rounded to even).
void PresetRenderSize(int preset, int output_width, int output_height, int& width, int& height);
/// The preset renders larger than the output (supersampling, experimental).
inline bool IsSupersampling(int preset) {
    return preset == Super150 || preset == Super200;
}
/// This launch renders smaller than its output with DLSS or FSR replacing the game's own
/// upscale pass (TLG_RENDER_RESOLUTION below TLG_RESOLUTION_PATCH; the upscaler row not
/// Built-in). The upscaler is the anti-aliasing then: the AA row does not apply.
bool EngineUpscaleMode();
/// The output size of this launch (TLG_RESOLUTION_PATCH, else 1920x1080).
void OutputSize(int& width, int& height);
/// The render size of this launch (TLG_RENDER_RESOLUTION, else the output size).
void StartupRenderSize(int& width, int& height);
/// DLAA / FSR native AA runs: the AA row, or forced by the engine upscale mode.
bool AaOn();
/// The AA row's Off: no anti-aliasing at all (not the game's SMAA, no DLAA / FSR / TAA) at the native render size.
/// Classic renderer: the game's SMAA weights are cleared (SkipGameSmaa); new engine: RenderScene's final AA takes the engine's own mode 0.
bool NoAaChosen();
/// The AA step (DLSS / FSR / TAA) ran and sharpened with its own RCAS: the menu's one
/// Sharpening slider then belongs to it, and the presenter leaves CAS off (2026-11-07).
void MarkAaSharpened(const char* sharpener);
/// The sharpener named by the last MarkAaSharpened (a string literal).
const char* AaSharpenerName();
/// The AA step ran within the last quarter second.
bool AaSharpenedRecently();
/// The quality (render size) differs from the one this launch started with.
bool QualityNeedsRestart();
/// The upscaler row: the selection (a fallback to FSR 3.1 keeps it) and setting it.
int SelectedUpscaler();
void SetUpscaler(int upscaler);
/// DLSS where it runs, else FSR 4 where it runs fast (fsr4_fast), else FSR 3.1: what F8 and a
/// preset with AA on pick from Built-in (the launcher makes the same pick for a fresh tlg.ini).
int DefaultAaUpscaler();

/// tlg: the anti-aliasing row (menu, launcher): one choice over dlaa + upscaler (native size).
enum AaMode : int { AaOff = 0, AaDlaa, AaFsr3Native, AaFsr4Native, AaXessNative, AaModeCount };
int AaModeOf();
/// Sets dlaa and the upscaler for a mode.
void SetAaMode(int mode);
bool AaModeSupported(int mode);
const char* AaModeName(int mode);

} // namespace TlgSettings
