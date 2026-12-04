// SPDX-License-Identifier: GPL-2.0-or-later
#include "tlg_settings.h"
#include "tlg_graphics.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace TlgSettings {

namespace {

const char* Path() {
    const char* env = std::getenv("TLG_CONFIG");
    return env && env[0] ? env : "tlg.ini";
}

float Clamp(float v, float lo, float hi) {
    return std::clamp(v, lo, hi);
}

// tlg: tlg.ini has the anti-aliasing row's upscaler (aa_row=1). Before it the launcher chose DLSS
// for DLAA, and files kept the FSR 3.1 default.
bool aa_row_file = false;
// ConfigureDlssSupport ran: a reload without DLSS keeps the FSR 3.1 fallback.
bool dlss_checked = false;
// dlss_supported in tlg.ini: the game's last DLSS check, for the launcher (-1: none).
int dlss_supported_file = -1;
// dlss_fg_supported in tlg.ini: the game's last DLSS frame generation check, for the launcher (-1: none).
int dlss_fg_supported_file = -1;
// ConfigureXessSupport ran / xess_supported in tlg.ini (-1: none), as for DLSS.
bool xess_checked = false;
int xess_supported_file = -1;
// The upscaler tlg.ini selected before a fallback to FSR 3.1 (-1: none): Save writes it back.
int selected_upscaler = -1;
// fsr4_default in tlg.ini: the one-time switch from FSR 3.1 to FSR 4 native AA on a card that
// runs FSR 4 ran (once per install; later choices stay).
bool fsr4_default_done = false;
// fsr4_supported in tlg.ini: the game's last FSR 4 check, for the launcher (-1: none).
int fsr4_supported_file = -1;

void DlssFallback(Values& v) {
    if (v.upscaler == UpscalerDlss && dlss_checked && !v.dlss_supported) FallBackToFsr3();
    if (v.upscaler == UpscalerXess && xess_checked && !v.xess_supported) FallBackToFsr3();
}

// tlg.ini keys: one row per key with how it reads (from tlg.ini, a preset or its TLG_* override)
// and how it is written back. Save writes the rows in this order. A new setting: add a row here,
// then the menu, the launcher and the language packs (see tests/test_settings_snapshot.cpp for
// how a key's loading and saving is pinned).
using Text = const std::string&;
struct Key {
    const char* name;
    const char* env;                                        // environment override, or nullptr
    void (*set)(const Key&, Values&, Text);                 // a value from tlg.ini, a preset or env
    void (*save)(const Key&, const Values&, std::string&);  // nullptr: read, never written
    double lo = 0, hi = 0, other = 0;                       // range; value outside it / when empty
};

int ToInt(Text s) {
    return std::atoi(s.c_str());
}

void Put(std::string& out, const Key& k, std::string_view value) {
    out.append(k.name).append("=").append(value).append("\n");
}

template <auto M>
void Write(const Key& k, const Values& v, std::string& out) {
    const auto value = (v.*M).load();
    if constexpr (std::is_floating_point_v<decltype(value)>) {
        char text[32];
        std::snprintf(text, sizeof(text), "%.2f", value);
        Put(out, k, text);
    } else {
        Put(out, k, std::to_string(int(value)));
    }
}

// 0 = off, any other number = on.
template <auto M>
constexpr Key Bool(const char* name, const char* env = nullptr) {
    return {name, env, [](const Key&, Values& v, Text s) { v.*M = ToInt(s) != 0; }, Write<M>};
}
// As Bool, and an empty value is on.
template <auto M>
constexpr Key BoolOn(const char* name, const char* env = nullptr) {
    return {name, env, [](const Key&, Values& v, Text s) { v.*M = s.empty() || ToInt(s) != 0; }, Write<M>};
}
// A whole number, clamped to lo..hi.
template <auto M>
constexpr Key Int(const char* name, int lo, int hi, const char* env = nullptr) {
    return {name, env, [](const Key& k, Values& v, Text s) { v.*M = std::clamp(ToInt(s), int(k.lo), int(k.hi)); },
            Write<M>, double(lo), double(hi)};
}
// A whole number in lo..hi, anything else loads as `other`.
template <auto M>
constexpr Key IntOr(const char* name, int lo, int hi, int other, const char* env = nullptr) {
    return {name, env,
            [](const Key& k, Values& v, Text s) {
                const int i = ToInt(s);
                v.*M = i >= int(k.lo) && i <= int(k.hi) ? i : int(k.other);
            },
            Write<M>, double(lo), double(hi), double(other)};
}
// A number, clamped to lo..hi; an empty value is `empty`. Written with two decimals.
template <auto M>
constexpr Key Float(const char* name, float lo, float hi, const char* env = nullptr, float empty = 0.0f) {
    return {name, env,
            [](const Key& k, Values& v, Text s) {
                v.*M = Clamp(s.empty() ? float(k.other) : float(std::atof(s.c_str())), float(k.lo), float(k.hi));
            },
            Write<M>, double(lo), double(hi), double(empty)};
}
// A colour adjustment (TlgGraphics::ClampColor); an empty value is `empty`.
template <auto M, const TlgGraphics::ColorRange& R>
constexpr Key Color(const char* name, float empty) {
    return {name, nullptr,
            [](const Key& k, Values& v, Text s) {
                v.*M = TlgGraphics::ClampColor(R, s.empty() ? float(k.other) : float(std::atof(s.c_str())));
            },
            Write<M>, 0, 0, double(empty)};
}
// Pad buttons, as "l2+r3"; a value without a known button keeps the old one.
template <auto M>
constexpr Key Combo(const char* name) {
    return {name, nullptr, [](const Key&, Values& v, Text s) { (v.*M).store(ParseCombo(s, (v.*M).load())); },
            [](const Key& k, const Values& v, std::string& out) { Put(out, k, ComboText(v.*M)); }};
}
// Free text (LockedText).
template <auto M>
constexpr Key Words(const char* name) {
    return {name, nullptr, [](const Key&, Values& v, Text s) { (v.*M).Set(s); },
            [](const Key& k, const Values& v, std::string& out) { Put(out, k, (v.*M).Get()); }};
}
// One item of the performance overlay (bit N of overlay_items).
template <unsigned N>
constexpr Key OverlayItem(const char* name) {
    return {name, nullptr,
            [](const Key&, Values& v, Text s) {
                v.overlay_items = ToInt(s) ? (v.overlay_items | 1u << N) : (v.overlay_items & ~(1u << N));
            },
            [](const Key& k, const Values& v, std::string& out) { Put(out, k, std::to_string(v.overlay_items >> N & 1)); }};
}
// The game's last check of a feature, kept for the launcher (*file: -1 = none yet); `checked`: the
// game checked it this run, so the live value counts.
template <int* File, bool* Checked, auto M>
constexpr Key Support(const char* name) {
    return {name, nullptr, [](const Key&, Values&, Text s) { *File = ToInt(s) != 0; },
            [](const Key& k, const Values& v, std::string& out) {
                if (*Checked || *File >= 0) Put(out, k, std::to_string(*Checked ? int((v.*M).load()) : *File));
            }};
}
constexpr Key Unsaved(Key k) {
    k.save = nullptr;
    return k;
}

constexpr Key Keys[] = {
    {"aa_row", nullptr, [](const Key&, Values&, Text s) { aa_row_file = ToInt(s) != 0; },
     [](const Key& k, const Values&, std::string& out) { Put(out, k, "1"); }},
    {"upscaler", nullptr,
     [](const Key&, Values& v, Text s) {
         for (int u = 0; u < UpscalerCount; ++u)
             if (s == UpscalerName(u)) v.upscaler = u;
     },
     [](const Key& k, const Values& v, std::string& out) {
         // A fallback still running FSR 3.1 keeps the selection in the file.
         Put(out, k, UpscalerName(selected_upscaler >= 0 && v.upscaler == UpscalerFsr3 ? selected_upscaler
                                                                                        : v.upscaler.load()));
     }},
    {"preset", "TLG_UPSCALE_PRESET",
     [](const Key&, Values& v, Text s) {
         // Supersampling removed from the menus (user 2026-11-10): old files load it as Off.
         const int i = ToInt(s);
         v.preset = IsSupersampling(i) ? int(NativeAA) : std::clamp(i, 0, PresetCount - 1);
     },
     Write<&Values::preset>},
    Bool<&Values::sharpen>("sharpen"),
    Float<&Values::sharpness>("sharpness", 0.0f, 4.0f, "TLG_FSR_SHARPNESS"),
    Bool<&Values::jitter>("jitter", "TLG_JITTER"),
    Bool<&Values::reactive>("reactive", "TLG_REACTIVE"),
    Bool<&Values::object_motion>("object_motion"),
    Float<&Values::reactive_scale>("reactive_scale", 0.0f, 16.0f, "TLG_REACTIVE_SCALE"),
    Float<&Values::reactive_threshold>("reactive_threshold", 0.0f, 1.0f, "TLG_REACTIVE_THRESHOLD"),
    Float<&Values::reactive_max>("reactive_max", 0.0f, 1.0f, "TLG_REACTIVE_MAX"),
    Int<&Values::debug_view>("debug_view", 0, DebugViewCount - 1),
    Bool<&Values::show_fps>("show_fps", "TLG_SHOW_FPS"),
    Bool<&Values::fsr4_auto_exposure>("fsr4_auto_exposure"),
    Bool<&Values::fsr4_invert_jitter>("fsr4_invert_jitter"),
    Float<&Values::fsr_velocity>("fsr_velocity", 0.0f, 1.0f, "TLG_FSR_VELOCITY"),
    Int<&Values::dlss_preset>("dlss_preset", 0, 15, "TLG_DLSS_PRESET"),
    {"output_res", nullptr,
     [](const Key&, Values& v, Text s) {
         for (int r = 0; r < OutputCount; ++r)
             if (s == std::to_string(OutputWidths[r]) + "x" + std::to_string(OutputHeights[r])) v.output_res = r;
     },
     [](const Key& k, const Values& v, std::string& out) {
         Put(out, k, std::to_string(OutputWidths[v.output_res]) + "x" + std::to_string(OutputHeights[v.output_res]));
     }},
    OverlayItem<0>("overlay_fps"),
    OverlayItem<1>("overlay_frametime"),
    OverlayItem<2>("overlay_upscaler"),
    OverlayItem<3>("overlay_gpu"),
    OverlayItem<4>("overlay_cpu"),
    OverlayItem<5>("overlay_ram"),
    OverlayItem<6>("overlay_vram"),
    Int<&Values::overlay_scale>("overlay_scale", 50, 300),
    IntOr<&Values::overlay_corner>("overlay_corner", 0, 3, 1),
    Int<&Values::overlay_opacity>("overlay_opacity", 0, 100),
    IntOr<&Values::overlay_layout>("overlay_layout", 0, 1, 0),
    IntOr<&Values::menu_tab>("menu_tab", 0, 6, 0),
    {"display_mode", nullptr, [](const Key&, Values& v, Text s) { v.display_mode = TlgGraphics::ParseDisplayMode(s); },
     [](const Key& k, const Values& v, std::string& out) {
         Put(out, k, TlgGraphics::DisplayModeKeys[std::clamp(v.display_mode.load(), 0, 2)]);
     }},
    Bool<&Values::vsync>("vsync"),
    {"fps_limit", nullptr, [](const Key&, Values& v, Text s) { v.fps_limit = TlgGraphics::ParseFpsLimit(ToInt(s)); },
     Write<&Values::fps_limit>},
    // FSR 1 removed (user 2026-11-10): old files and presets load it off.
    {"fsr1", "TLG_FSR1", [](const Key&, Values& v, Text) { v.fsr1 = false; }, Write<&Values::fsr1>},
    {"frames_queued", "TLG_FRAMES_AHEAD",
     [](const Key&, Values& v, Text s) { v.frames_queued = TlgGraphics::ParseFramesQueued(s.empty() ? -1 : ToInt(s)); },
     Write<&Values::frames_queued>},
    {"readback_batch", nullptr,
     [](const Key&, Values& v, Text s) { v.readback_batch = TlgGraphics::ParseReadbackBatch(s.empty() ? 0 : ToInt(s)); },
     Write<&Values::readback_batch>},
    BoolOn<&Values::texture_cleanup>("texture_cleanup"),
    {"render_resolution", nullptr,
     [](const Key&, Values& v, Text s) { v.render_resolution = TlgGraphics::ParseResolution(s); },
     [](const Key& k, const Values& v, std::string& out) {
         Put(out, k, TlgGraphics::Resolutions[std::clamp(v.render_resolution.load(), 0, 5)]);
     }},
    {"engine_fps", nullptr, [](const Key&, Values& v, Text s) { v.engine_fps = TlgGraphics::ParseEngineFps(ToInt(s)); },
     Write<&Values::engine_fps>},
    Bool<&Values::hdr>("hdr", "TLG_HDR"),
    Bool<&Values::deferred_readback>("deferred_readback", "TLG_DEFERRED_READBACK"),
    Bool<&Values::stale_readback>("stale_readback", "TLG_STALE_READBACK"),
    Bool<&Values::restart_unconfirmed>("restart_unconfirmed"),
    IntOr<&Values::frame_generation>("frame_generation", 0, 2, 0, "TLG_FG"),
    Words<&Values::audio_device>("audio_device"),
    Bool<&Values::audio_surround>("audio_surround"),
    Words<&Values::trophy_key>("trophy_key"),
    Bool<&Values::trophy_popup>("trophy_popup"),
    BoolOn<&Values::keep_gpu_textures>("keep_gpu_textures"),
    BoolOn<&Values::shader_prebuild>("shader_prebuild", "TLG_SHADER_PREBUILD"),
    BoolOn<&Values::arena_release>("arena_release", "TLG_ARENA_RELEASE"),
    BoolOn<&Values::gc_live_budget>("gc_live_budget", "TLG_GC_LIVE_BUDGET"),
    Bool<&Values::mouse_enabled>("mouse_enabled", "TLG_MOUSE"),
    Float<&Values::mouse_sensitivity>("mouse_sensitivity", 0.05f, 10.0f, "TLG_MOUSE_SENS", 1.0f),
    Bool<&Values::mouse_invert_y>("mouse_invert_y", "TLG_MOUSE_INVERT_Y"),
    Float<&Values::mouse_smoothing>("mouse_smoothing", 0.0f, 0.95f, "TLG_MOUSE_SMOOTHING"),
    Float<&Values::mouse_accel>("mouse_accel", 0.0f, 2.0f, "TLG_MOUSE_ACCEL"),
    Float<&Values::mouse_deadzone>("mouse_deadzone", 0.0f, 0.5f, "TLG_MOUSE_DEADZONE"),
    Words<&Values::key_map>("key_map"),
    Bool<&Values::dlaa>("dlaa", "TLG_DLAA"),
    {"shadow_scale", nullptr,
     [](const Key&, Values& v, Text s) {
         const int i = ToInt(s);
         v.shadow_scale = i >= 4 ? 4 : i >= 2 ? 2 : 1;
     },
     Write<&Values::shadow_scale>},
    Bool<&Values::smaa>("smaa", "TLG_SMAA"),
    Bool<&Values::color_adjust>("color_adjust", "TLG_COLOR_ADJUST"),
    Color<&Values::brightness, TlgGraphics::Brightness>("color_brightness", 0.0f),
    Color<&Values::contrast, TlgGraphics::Contrast>("color_contrast", 1.0f),
    Color<&Values::saturation, TlgGraphics::Saturation>("color_saturation", 1.0f),
    Color<&Values::color_gamma, TlgGraphics::Gamma>("color_gamma", 1.0f),
    Bool<&Values::game_smaa>("game_smaa"),
    Bool<&Values::level_select>("level_select", "TLG_LEVEL_SELECT"),
    Bool<&Values::photo_hdr>("photo_hdr"),
    Combo<&Values::combo_quit>("pad_combo_quit"),
    Combo<&Values::combo_menu>("pad_combo_menu"),
    Combo<&Values::combo_qa>("pad_combo_qa"),
    Combo<&Values::combo_photo>("pad_combo_photo"),
    {"quit_key", nullptr,
     [](const Key&, Values& v, Text s) {
         uint32_t mods = 0, code = 0;
         if (ParseQuitKey(s, mods, code)) {
             v.quit_key_mods = mods;
             v.quit_key = code;
         }
     },
     [](const Key& k, const Values& v, std::string& out) { Put(out, k, QuitKeyText(v.quit_key_mods, v.quit_key)); }},
    Combo<&Values::photo_shot>("pad_photo_shot"),
    Combo<&Values::photo_up>("pad_photo_up"),
    Combo<&Values::photo_down>("pad_photo_down"),
    Combo<&Values::photo_fast>("pad_photo_fast"),
    Combo<&Values::photo_slow>("pad_photo_slow"),
    Combo<&Values::photo_help>("pad_photo_help"),
    Combo<&Values::photo_world>("pad_photo_world"),
    Combo<&Values::photo_sticks>("pad_photo_sticks"),
    Bool<&Values::photo_invert_y>("photo_invert_y"),
    IntOr<&Values::trico_drool>("trico_drool", 0, 2, 0, "TLG_TRICO_DROOL"),
    IntOr<&Values::trico_helmet>("trico_helmet", 0, 4, 0, "TLG_TRICO_HELMET"),
    Int<&Values::trico_fur>("trico_fur", 0, 500),
    {"button_icons", "TLG_BUTTON_ICONS",
     [](const Key&, Values& v, Text s) {
         const int i = ToInt(s);
         v.button_icons = s == "playstation" ? 1 : s == "xbox" ? 2 : i == 1 || i == 2 ? i : 0;
     },
     Write<&Values::button_icons>},
    Bool<&Values::hide_hints>("hide_hints", "TLG_HIDE_HINTS"),
    {"trico_favourites", nullptr, [](const Key&, Values& v, Text s) { v.trico_favourites = s; },
     [](const Key& k, const Values& v, std::string& out) { Put(out, k, v.trico_favourites); }},
    Int<&Values::trico_bar_group>("trico_bar_group", 0, INT_MAX),
    Bool<&Values::mod_treasures>("mod_treasures", "TLG_MOD_TREASURES"),
    Bool<&Values::mod_horns>("mod_horns", "TLG_MOD_HORNS"),
    Bool<&Values::mod_foxtail>("mod_foxtail", "TLG_MOD_FOXTAIL"),
    Bool<&Values::mod_plays>("mod_plays", "TLG_MOD_PLAYS"),
    IntOr<&Values::mod_throw_up>("mod_throw_up", 0, 1, 0, "TLG_MOD_THROW_UP"),
    Bool<&Values::mod_hints>("mod_hints", "TLG_MOD_HINTS"),
    Bool<&Values::mod_mischief>("mod_mischief", "TLG_MOD_MISCHIEF"),
    Int<&Values::trust_meter>("trust_meter", 0, 2, "TLG_TRUST_METER"),
    Int<&Values::leaf_ao>("leaf_ao", 0, 4),
    // The game's own effects, in percent (100 = as shipped).
    Int<&Values::bloom>("bloom", 0, 400),
    Int<&Values::dof>("dof", 0, 400),
    Int<&Values::motion_blur>("motion_blur", 0, 400),
    Int<&Values::vignette>("vignette_add", 0, 400),
    Int<&Values::ssao>("ssao", 0, 400),
    Int<&Values::ssr>("ssr", 0, 400),
    Int<&Values::game_sharpen>("game_sharpen", 0, 400),
    Int<&Values::shadow_distance>("shadow_distance", 0, 400, "TLG_SHADOW_DISTANCE"),
    Int<&Values::trico_feathers>("trico_feathers", 0, 400),
    Int<&Values::boy_wind>("boy_wind", 0, 400),
    Int<&Values::tree_wind>("tree_wind", 0, 400),
    Int<&Values::fog_distance>("fog_distance", 0, 400),
    Int<&Values::haze_fringe>("haze_fringe", 0, 400),
    Int<&Values::grass_smooth>("grass_smooth", 0, 400),
    Int<&Values::shadow_lite>("shadow_lite", 0, 400, "TLG_SHADOW_LITE"),
    Int<&Values::fov>("fov", 50, 110),
    IntOr<&Values::slow_motion>("slow_motion", 0, 1, 0),
    {"credits_fps", nullptr,
     [](const Key&, Values& v, Text s) {
         const int i = ToInt(s);
         v.credits_fps = i == 0 ? 0 : i == 60 ? 60 : 30;
     },
     Write<&Values::credits_fps>},
    Int<&Values::lod_bias>("lod_bias", -12, 4),
    {"aniso", nullptr,
     [](const Key&, Values& v, Text s) {
         const int i = ToInt(s);
         v.aniso = i >= 16 ? 16 : i >= 8 ? 8 : i >= 4 ? 4 : i >= 2 ? 2 : 0;
     },
     Write<&Values::aniso>},
    {"texture_pack", nullptr,
     [](const Key&, Values& v, Text s) {
         // A pack folder name (presets) or an index (older tlg.ini files).
         const auto& names = TexturePackNames();
         const auto found = std::find(names.begin(), names.end(), s);
         v.texture_pack = found != names.end() ? int(found - names.begin()) + 1 : std::clamp(ToInt(s), 0, int(names.size()));
     },
     [](const Key& k, const Values& v, std::string& out) {
         const int pack = v.texture_pack;
         Put(out, k, pack > 0 ? TexturePackNames()[pack - 1] : std::string("off"));
     }},
    Support<&dlss_supported_file, &dlss_checked, &Values::dlss_supported>("dlss_supported"),
    Support<&xess_supported_file, &xess_checked, &Values::xess_supported>("xess_supported"),
    {"dlss_fg_supported", nullptr, [](const Key&, Values&, Text s) { dlss_fg_supported_file = ToInt(s) != 0; },
     [](const Key& k, const Values& v, std::string& out) {
         // dlss_fg_supported >= 0: the game checked it this run.
         if (const int fg = v.dlss_fg_supported >= 0 ? v.dlss_fg_supported.load() : dlss_fg_supported_file; fg >= 0)
             Put(out, k, std::to_string(fg));
     }},
    {"fsr4_supported", nullptr, [](const Key&, Values&, Text s) { fsr4_supported_file = ToInt(s) != 0; },
     [](const Key& k, const Values&, std::string& out) {
         if (fsr4_supported_file >= 0) Put(out, k, std::to_string(fsr4_supported_file));
     }},
    {"fsr4_default", nullptr, [](const Key&, Values&, Text s) { fsr4_default_done = ToInt(s) != 0; },
     [](const Key& k, const Values&, std::string& out) {
         if (fsr4_default_done) Put(out, k, "1");
     }},
    // Read by the launcher at start.
    {"live_resolution", nullptr,
     [](const Key&, Values& v, Text s) { v.live_resolution = s == "auto" ? -1 : std::clamp(ToInt(s), 0, 1); },
     [](const Key& k, const Values& v, std::string& out) {
         Put(out, k, v.live_resolution < 0 ? "auto" : v.live_resolution ? "1" : "0");
     }},
    // One Sharpening setting (2026-11-07): rcas / cas are still read but no longer used or written.
    Unsaved(Bool<&Values::rcas>("rcas", "TLG_RCAS")),
    {"rcas_strength", nullptr,
     [](const Key&, Values& v, Text s) { v.rcas_strength = TlgGraphics::ParseRcasStrength(s.empty() ? -1 : ToInt(s)); },
     nullptr},
    Unsaved(Bool<&Values::cas>("cas", "TLG_CAS")),
    {"cas_strength", nullptr,
     [](const Key&, Values& v, Text s) { v.cas_strength = TlgGraphics::ParseRcasStrength(s.empty() ? -1 : ToInt(s), 100); },
     nullptr},
};

const Key* Find(std::string_view name) {
    for (const Key& k : Keys)
        if (name == k.name) return &k;
    return nullptr;
}

void Set(Values& v, const std::string& key, const std::string& value) {
    if (const Key* k = Find(key)) k->set(*k, v, value);
}

} // namespace

namespace {
// label: PlayStation name; xbox: the same button on an Xbox pad (as the launcher's XBOX_LABEL).
struct ComboName { uint32_t bit; const char* key; const char* label; const char* xbox; };
constexpr ComboName ComboNames[] = {
    {PadCross, "cross", "Cross", "A"}, {PadCircle, "circle", "Circle", "B"},
    {PadSquare, "square", "Square", "X"}, {PadTriangle, "triangle", "Triangle", "Y"},
    {PadL1, "l1", "L1", "LB"}, {PadR1, "r1", "R1", "RB"}, {PadL2, "l2", "L2", "LT"},
    {PadR2, "r2", "R2", "RT"}, {PadL3, "l3", "L3", "LS"}, {PadR3, "r3", "R3", "RS"},
    {PadShare, "share", "Share", "View"}, {PadOptions, "options", "Options", "Menu"},
    {PadTouchpad, "touchpad", "Touchpad", "Touchpad"}, {PadPs, "ps", "PS", "Xbox"},
    {PadUp, "up", "Up", "Up"}, {PadDown, "down", "Down", "Down"}, {PadLeft, "left", "Left", "Left"},
    {PadRight, "right", "Right", "Right"},
};
} // namespace

uint32_t ParseCombo(const std::string& text, uint32_t fallback) {
    uint32_t bits = 0;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('+', start);
        if (end == std::string::npos) end = text.size();
        std::string part = text.substr(start, end - start);
        for (char& c : part) c = char(std::tolower(static_cast<unsigned char>(c)));
        for (const auto& n : ComboNames)
            if (part == n.key) bits |= n.bit;
        start = end + 1;
    }
    return bits ? bits : fallback;
}

static std::string ComboJoin(uint32_t bits, bool label, bool xbox = false) {
    std::string out;
    for (const auto& n : ComboNames) {
        if (!(bits & n.bit)) continue;
        if (!out.empty()) out += label ? " + " : "+";
        out += !label ? n.key : xbox ? n.xbox : n.label;
    }
    return out;
}
std::string ComboText(uint32_t bits) { return ComboJoin(bits, false); }

bool QuitKeyAllowed(uint32_t mods, uint32_t key) {
    if (key >= QuitKeyF1 + 1 && key <= QuitKeyF1 + 12) {
        return (key != QuitKeyF1 + 9 && key != QuitKeyF1 + 10) || mods;
    }
    const bool plain = (key >= 'a' && key <= 'z') || (key >= '0' && key <= '9');
    return plain && (mods & (QuitModCtrl | QuitModAlt));
}

bool ParseQuitKey(const std::string& text, uint32_t& mods, uint32_t& key) {
    std::string t;
    for (char c : text) {
        if (c != ' ') t += char(std::tolower(static_cast<unsigned char>(c)));
    }
    if (t == "off" || t == "none") {
        mods = 0;
        key = 0;
        return true;
    }
    uint32_t m = 0, k = 0;
    size_t start = 0;
    while (start <= t.size()) {
        size_t end = t.find('+', start);
        if (end == std::string::npos) end = t.size();
        const std::string part = t.substr(start, end - start);
        start = end + 1;
        if (part == "ctrl" || part == "control") m |= QuitModCtrl;
        else if (part == "alt") m |= QuitModAlt;
        else if (part == "shift") m |= QuitModShift;
        else if (k) return false;  // two keys
        else if (part.size() == 1) k = uint32_t(static_cast<unsigned char>(part[0]));
        else if (part.size() <= 3 && part[0] == 'f' && std::isdigit(static_cast<unsigned char>(part[1])))
            k = QuitKeyF1 + uint32_t(std::atoi(part.c_str() + 1));
        else return false;
    }
    if (!QuitKeyAllowed(m, k)) return false;
    mods = m;
    key = k;
    return true;
}

static std::string QuitKeyJoin(uint32_t mods, uint32_t key, bool label) {
    if (!key) return label ? "" : "off";
    std::string out;
    if (mods & QuitModCtrl) out += label ? "Ctrl+" : "ctrl+";
    if (mods & QuitModAlt) out += label ? "Alt+" : "alt+";
    if (mods & QuitModShift) out += label ? "Shift+" : "shift+";
    if (key > QuitKeyF1) out += (label ? "F" : "f") + std::to_string(key - QuitKeyF1);
    else out += char(label ? std::toupper(int(key)) : int(key));
    return out;
}
std::string QuitKeyText(uint32_t mods, uint32_t key) { return QuitKeyJoin(mods, key, false); }
std::string QuitKeyLabel(uint32_t mods, uint32_t key) { return QuitKeyJoin(mods, key, true); }
std::string ComboLabel(uint32_t bits) { return ComboJoin(bits, true, Get().XboxIcons()); }

Values& Get() {
    static Values values;
    return values;
}

namespace {
const char* PackRoot() {
    const char* env = std::getenv("TLG_TEXPACK_DIR");
    return env && env[0] ? env : "texpack";
}
} // namespace

const std::vector<std::string>& TexturePackNames() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> list;
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(PackRoot(), error)) {
            if (entry.is_directory() && std::filesystem::exists(entry.path() / "index.txt")) {
                list.push_back(entry.path().filename().string());
            }
        }
        std::sort(list.begin(), list.end());
        return list;
    }();
    return names;
}

std::string TexturePackDir(int index) {
    const auto& names = TexturePackNames();
    return index >= 1 && index <= int(names.size()) ? std::string(PackRoot()) + "/" + names[index - 1]
                                                    : std::string();
}

namespace {
bool ReadFile(Values& v) {
    FILE* file = std::fopen(Path(), "r");
    if (!file) {
        return false;
    }
    char line[2048]; // key_map can be long
    while (std::fgets(line, sizeof(line), file)) {
        std::string text{line};
        text.erase(text.find_last_not_of(" \t\r\n") + 1);
        const auto eq = text.find('=');
        if (text.empty() || text[0] == '#' || eq == std::string::npos) {
            continue;
        }
        Set(v, text.substr(0, eq), text.substr(eq + 1));
    }
    std::fclose(file);
    return true;
}
} // namespace

void ReloadIfRequested() {
    static const char* trigger = std::getenv("TLG_SETTINGS_RELOAD");
    if (trigger && trigger[0] && std::remove(trigger) == 0 && ReadFile(Get())) {
        selected_upscaler = -1;
        DlssFallback(Get());
        std::printf("Settings: reloaded %s\n", Path());
    }
}

void Load() {
    auto& v = Get();
    if (ReadFile(v)) {
        std::printf("Settings: %s\n", Path());
    }
    // tlg: the upscaler row: Built-in (off), DLSS, FSR 3.1 or FSR 4; at Native AA quality the
    // choice is the anti-aliasing (DLAA, FSR native AA). Files from before the AA row, and
    // other upscalers, load as DLSS. The quality (preset) is the render size the launcher
    // patches in (startup); the menu keeps it for the next launch.
    if (!aa_row_file || (v.upscaler != UpscalerTaa && v.upscaler != UpscalerFsr3 &&
                         v.upscaler != UpscalerFsr4 && v.upscaler != UpscalerXess &&
                         v.upscaler != UpscalerOff)) {
        v.upscaler = UpscalerDlss;
    }
    // tlg: the AA row is gone (2026-11-07); a file with AA off keeps its picture as Built-in.
    if (!v.dlaa && v.upscaler != UpscalerOff) {
        std::printf("Settings: anti-aliasing was off; upscaler set to Built-in\n");
        v.upscaler = UpscalerOff;
    }
    v.dlaa = v.upscaler != UpscalerOff;
    DlssFallback(v);
    // Environment overrides (scripts, A/B tests).
    if (const char* env = std::getenv("TLG_UPSCALER")) {
        v.upscaler = UpscalerOff;
        for (int u = 0; u < UpscalerCount; ++u) {
            if (std::strcmp(env, UpscalerName(u)) == 0) v.upscaler = u;
        }
    }
    for (const Key& k : Keys) {
        if (const char* value = k.env ? std::getenv(k.env) : nullptr; value && value[0]) {
            k.set(k, v, value);
        }
    }
    // Async shader compilation: environment only (tests), a stored async_shaders=1 is ignored.
    if (const char* value = std::getenv("TLG_ASYNC_SHADERS"); value && value[0]) {
        v.async_shaders = std::atoi(value) != 0;
    }
    // Object motion: environment only (launcher Debug > Flags); a stored object_motion=1 is ignored.
    v.object_motion = false;
    if (const char* value = std::getenv("TLG_OBJECT_MOTION"); value && value[0]) {
        v.object_motion = std::atoi(value) != 0;
    }
    v.startup_preset = v.preset;
    v.startup_upscaler = v.upscaler;
    v.startup_object_motion = v.object_motion;
    v.startup_output_res = v.output_res;
    v.startup_live_resolution = v.live_resolution;
    v.startup_render_resolution = v.render_resolution;
    v.startup_engine_fps = v.engine_fps;
    const char* applied = std::getenv("TLG_ENGINE_FPS");
    v.applied_engine_fps = applied && applied[0] ? TlgGraphics::ParseAppliedEngineFps(std::atoi(applied))
                                                 : v.engine_fps.load();
    v.startup_deferred_readback = v.deferred_readback;
    v.startup_stale_readback = v.stale_readback;
    v.startup_hdr = v.hdr;
    v.startup_shader_prebuild = v.shader_prebuild;
}

namespace {
// TLG_LEAF_AO=<strength 0..1>[,<radius m>[,<material entry>...]] or "off", parsed once.
struct LeafAoEnv {
    bool set = false, off = false;
    float strength = 0.0f, radius = 2.0f;
    unsigned materials = 1u << 14; // the game's leaf cards
};
const LeafAoEnv& LeafAoFromEnv() {
    static const LeafAoEnv env = [] {
        LeafAoEnv r;
        const char* e = std::getenv("TLG_LEAF_AO");
        if (e == nullptr || *e == 0) {
            return r;
        }
        if (std::strcmp(e, "off") == 0) {
            r.off = true;
            return r;
        }
        r.set = true;
        float v[2]{0.0f, 2.0f};
        unsigned materials = 0;
        const char* p = e;
        for (unsigned i = 0; *p != 0; ++i) {
            char* end = nullptr;
            const float x = std::strtof(p, &end);
            if (end == p) {
                break;
            }
            if (i < 2) {
                v[i] = x;
            } else if (x >= 0.0f && x < 32.0f) {
                materials |= 1u << static_cast<unsigned>(x);
            }
            p = *end == ',' ? end + 1 : end;
        }
        r.strength = std::clamp(v[0], 0.0f, 1.0f);
        r.radius = std::clamp(v[1], 0.1f, 10.0f);
        if (materials != 0) {
            r.materials = materials;
        }
        return r;
    }();
    return env;
}
} // namespace

unsigned LeafAoMaterials() {
    const auto& env = LeafAoFromEnv();
    return env.off ? 0u : env.materials;
}

void LeafAoLive(float& strength, float& radius) {
    const auto& env = LeafAoFromEnv();
    if (env.set) {
        strength = env.strength;
        radius = env.radius;
        return;
    }
    // low, medium, high, extreme
    static constexpr float kLevels[4][2] = {{0.3f, 1.5f}, {0.5f, 2.0f}, {0.75f, 2.5f}, {1.0f, 4.0f}};
    const int level = Get().leaf_ao.load(std::memory_order_relaxed);
    if (level < 1 || level > 4) {
        strength = 0.0f;
        radius = 2.0f;
        return;
    }
    strength = kLevels[level - 1][0];
    radius = kLevels[level - 1][1];
}

bool GraphicsNeedRestart() {
    const auto& v = Get();
    return v.render_resolution != v.startup_render_resolution ||
           v.engine_fps != v.startup_engine_fps ||
           v.deferred_readback != v.startup_deferred_readback ||
           v.stale_readback != v.startup_stale_readback || v.hdr != v.startup_hdr ||
           QualityNeedsRestart();
}

bool QualityNeedsRestart() {
    const auto& v = Get();
    return v.preset != v.startup_preset;
}

void OutputSize(int& width, int& height) {
    width = 1920;
    height = 1080;
    if (const char* patch = std::getenv("TLG_RESOLUTION_PATCH"); patch && patch[0]) {
        if (std::sscanf(patch, "%dx%d", &width, &height) != 2 || width <= 0 || height <= 0) {
            width = 1920;
            height = 1080;
        }
    }
}

void StartupRenderSize(int& width, int& height) {
    OutputSize(width, height);
    if (const char* render = std::getenv("TLG_RENDER_RESOLUTION"); render && render[0]) {
        int w = 0, h = 0;
        if (std::sscanf(render, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
            width = w;
            height = h;
        }
    }
}

bool EngineUpscaleMode() {
    static const bool smaller = [] {
        int ow, oh, rw, rh;
        OutputSize(ow, oh);
        StartupRenderSize(rw, rh);
        return rw <= ow && rh <= oh && (rw < ow || rh < oh);
    }();
    return smaller && Get().upscaler != UpscalerOff;
}

bool AaOn() {
    return Get().dlaa || EngineUpscaleMode();
}

namespace {
std::atomic<long long> aa_sharpened_ms{-1000000};
std::atomic<const char*> aa_sharpener{"AA step"};
long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

void MarkAaSharpened(const char* sharpener) {
    aa_sharpener.store(sharpener, std::memory_order_relaxed);
    aa_sharpened_ms.store(NowMs(), std::memory_order_relaxed);
}

const char* AaSharpenerName() {
    return aa_sharpener.load(std::memory_order_relaxed);
}

bool AaSharpenedRecently() {
    return NowMs() - aa_sharpened_ms.load(std::memory_order_relaxed) < 250;
}

namespace {
// Rewrites only these keys in tlg.ini (the launcher reads them before the menu saves).
bool WriteKeys(const std::vector<std::pair<std::string, std::string>>& keys) {
    std::vector<std::string> lines;
    if (std::ifstream in{Path()}) {
        for (std::string line; std::getline(in, line);) {
            bool replaced = false;
            for (const auto& [key, value] : keys) replaced |= line.starts_with(key + "=");
            if (!replaced) lines.push_back(line);
        }
    }
    if (lines.empty()) return false;
    std::ofstream out{Path()};
    if (!out) return false;
    for (const auto& line : lines) out << line << '\n';
    for (const auto& [key, value] : keys) out << key << '=' << value << '\n';
    return true;
}
} // namespace

void ConfigureUpscalerSupport(bool fsr4, bool fsr411) {
    auto& v = Get();
    v.fsr4_supported = fsr4;
    v.fsr411_supported = fsr4 && fsr411;
    const int requested = v.upscaler;
    if ((requested == UpscalerFsr4 && !v.fsr4_supported) ||
        (requested == UpscalerFsr411 && !v.fsr411_supported)) {
        v.fsr4_problem = "GPU does not support the selected FSR 4 shaders; using FSR 3.1";
        std::printf("Upscaler: %s unsupported on this GPU; falling back to FSR 3.1 before the first frame\n",
                    UpscalerName(requested));
        FallBackToFsr3();
    }
}

void ConfigureDlssFgSupport(bool available) {
    Get().dlss_fg_supported = int(available);
    if (dlss_fg_supported_file != int(available)) {
        // Only this line changes: the launcher leaves DLSS out of its Frame generation row from it.
        if (WriteKeys({{"dlss_fg_supported", std::to_string(int(available))}}))
            dlss_fg_supported_file = available;
    }
}

bool FrameGenerationBlocked() {
    const auto& v = Get();
    return TlgGraphics::EffectiveFps(v.fps_limit, v.applied_engine_fps) <= 30;
}

int EffectiveFrameGeneration() {
    const auto& v = Get();
    const int mode = v.frame_generation;
    const std::uint32_t lock = v.credits_fps_lock;
    if (mode == 0 || FrameGenerationBlocked() || (lock != 0 && lock <= 30)) return 0;
    return mode == 1 && v.dlss_fg_supported == 0 ? 0 : mode;
}

void ConfigureDlssSupport(bool available, const char* problem) {
    auto& v = Get();
    v.dlss_supported = available;
    dlss_checked = true;
    if (dlss_supported_file != int(available)) {
        // Only this line changes: the launcher greys DLAA out from it.
        if (WriteKeys({{"dlss_supported", std::to_string(int(available))}}))
            dlss_supported_file = available;
    }
    static std::string kept;
    kept = problem ? problem : "";
    v.dlss_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerDlss && !available) {
        std::printf("Upscaler: DLSS unavailable (%s); falling back to FSR 3.1\n",
                    kept.empty() ? "tlg_dlss.dll or nvngx_dlss.dll missing" : kept.c_str());
        FallBackToFsr3();
    }
    // tlg: once per install, a card that runs FSR 4 moves from FSR 3.1 native AA (chosen, or
    // the fallback from DLAA without DLSS) to FSR 4 native AA. Later choices stay; scripts that
    // set TLG_UPSCALER keep theirs.
    const char* env = std::getenv("TLG_UPSCALER");
    std::vector<std::pair<std::string, std::string>> keys;
    if (v.fsr4_supported && !fsr4_default_done && !(env && env[0])) {
        fsr4_default_done = true;
        keys.emplace_back("fsr4_default", "1");
        if (v.dlaa && v.upscaler == UpscalerFsr3) {
            std::printf("Upscaler: this GPU runs FSR 4; native AA moves from FSR 3.1 to FSR 4 (once)\n");
            v.upscaler = UpscalerFsr4;
            selected_upscaler = -1;
            v.preset = NativeAA;
            keys.emplace_back("upscaler", "fsr4");
        }
    }
    if (fsr4_supported_file != int(v.fsr4_supported.load())) {
        keys.emplace_back("fsr4_supported", std::to_string(int(v.fsr4_supported.load())));
        fsr4_supported_file = v.fsr4_supported;
    }
    if (!keys.empty()) WriteKeys(keys);
}

void ConfigureXessSupport(bool available, const char* problem) {
    auto& v = Get();
    v.xess_supported = available;
    xess_checked = true;
    if (xess_supported_file != int(available)) {
        // Only this line changes: the launcher greys XeSS out from it.
        if (WriteKeys({{"xess_supported", std::to_string(int(available))}}))
            xess_supported_file = available;
    }
    static std::string kept;
    kept = problem ? problem : "";
    v.xess_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerXess && !available) {
        std::printf("Upscaler: XeSS unavailable (%s); falling back to FSR 3.1\n",
                    kept.empty() ? "libxess.dll missing" : kept.c_str());
        FallBackToFsr3();
    }
}

void FallBackToFsr3() {
    auto& v = Get();
    if (v.upscaler != UpscalerFsr3) selected_upscaler = v.upscaler;
    v.upscaler = UpscalerFsr3;
}

int SelectedUpscaler() {
    const auto& v = Get();
    return selected_upscaler >= 0 && v.upscaler == UpscalerFsr3 ? selected_upscaler : v.upscaler.load();
}

int DefaultAaUpscaler() {
    const auto& v = Get();
    return v.dlss_supported ? UpscalerDlss : v.fsr4_supported ? UpscalerFsr4 : UpscalerFsr3;
}

void SetUpscaler(int upscaler) {
    // tlg: the upscaler choice is the anti-aliasing too (user, 2026-11-07: no separate AA row):
    // Built-in = the game's own, any other = its AA (native) or upscaling (below native).
    auto& v = Get();
    v.upscaler = std::clamp(upscaler, 0, UpscalerCount - 1);
    v.dlaa = v.upscaler != UpscalerOff;
    v.game_smaa = true;  // the AA row's Off sets it false after this call
    selected_upscaler = -1;
    if (v.upscaler == UpscalerDlss && !v.dlss_supported) FallBackToFsr3();
    if (v.upscaler == UpscalerXess && !v.xess_supported) FallBackToFsr3();
}

bool FixedRenderSession() {
    const char* size = std::getenv("TLG_RENDER_RES");
    return size && size[0];
}

int RenderPreset() {
    // The resolution patch (TLG_RESOLUTION_PATCH, tlg_run.py) renders natively: no reduced presets.
    static const bool resolution_patch = std::getenv("TLG_RESOLUTION_PATCH") != nullptr;
    if (resolution_patch) return NativeAA;
    const auto& v = Get();
    return FixedRenderSession() ? v.startup_preset :
        v.upscaler == UpscalerTaa ? NativeAA : v.preset.load();
}

bool ResolutionNeedsRestart() {
    const auto& v = Get();
    // TAA needs the live path (native guest targets): the launcher selects it on restart.
    return FixedRenderSession() &&
        (v.preset != v.startup_preset || v.output_res != v.startup_output_res ||
         (v.upscaler == UpscalerOff) != (v.startup_upscaler == UpscalerOff) ||
         (v.upscaler == UpscalerTaa) != (v.startup_upscaler == UpscalerTaa));
}

void Save() {
    const auto& v = Get();
    std::string text = "# tlg settings (in-game menu: Insert / R3+L2)\n";
    for (const Key& k : Keys)
        if (k.save) k.save(k, v, text);
    FILE* file = std::fopen(Path(), "w");
    if (!file) {
        std::printf("Settings: cannot write %s\n", Path());
        return;
    }
    std::fputs(text.c_str(), file);
    std::fclose(file);
}

namespace {
// The game as shipped: none of the port's filters, the game's own shadows, filtering and textures.
constexpr const char* StockLines = "dlaa=0\nsmaa=0\nfsr1=0\nsharpen=0\nshadow_scale=1\nfov=70\n"
                                   "color_adjust=0\nlod_bias=0\naniso=0\ntexture_pack=off\ngrass_smooth=0\nhaze_fringe=100\n";

void ApplyLines(Values& v, const std::string& lines) {
    std::istringstream stream{lines};
    std::string text;
    while (std::getline(stream, text)) {
        text.erase(text.find_last_not_of(" \t\r") + 1);
        const auto eq = text.find('=');
        if (!text.empty() && text[0] != '#' && eq != std::string::npos) {
            Set(v, text.substr(0, eq), text.substr(eq + 1));
        }
    }
}

// The keys a graphics preset sets, in a fixed order (presets are matched on this text).
// One Sharpening setting (2026-11-07): rcas / cas keys are still read but no longer used.
constexpr const char* GraphicsKeys[] = {
    "dlaa", "smaa", "fsr1", "sharpen", "sharpness", "shadow_scale", "fov",
    "bloom", "dof", "motion_blur", "vignette_add", "ssao", "ssr", "game_sharpen", "shadow_distance",
    "trico_feathers", "boy_wind", "tree_wind", "fog_distance", "haze_fringe", "grass_smooth", "shadow_lite",
    "color_adjust", "color_brightness", "color_contrast", "color_saturation", "color_gamma",
    "lod_bias", "aniso", "texture_pack",
};

std::string GraphicsText(const Values& v) {
    std::string text;
    for (const char* name : GraphicsKeys) {
        const Key* k = Find(name);
        k->save(*k, v, text);
    }
    return text;
}

// The preset's lines on top of the defaults, in GraphicsText form (for matching).
std::string Normalized(const std::string& lines) {
    const auto v = std::make_unique<Values>();
    ApplyLines(*v, lines);
    return GraphicsText(*v);
}

std::filesystem::path PresetDir() {
    return std::filesystem::path(Path()).parent_path() / "presets";
}

struct GraphicsPreset {
    std::string name, text;
};

std::vector<GraphicsPreset> ReadPresets() {
    // Low-end PC (#85, #75): Stock with shadows at 50% distance and Lite shadows (launcher
    // preset_share GAME_LOWEND).
    std::vector<GraphicsPreset> list{{"Stock", Normalized(StockLines)},
                                     {"Recommended", Normalized("")},
                                     {"Low-end PC", Normalized(std::string(StockLines) + "shadow_distance=50\nshadow_lite=1\n")}};
    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(PresetDir(), error)) {
        if (entry.path().extension() == ".ini") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
        std::ifstream in{file};
        std::stringstream lines;
        lines << in.rdbuf();
        list.push_back({file.stem().string(), Normalized(lines.str())});
    }
    return list;
}

std::vector<GraphicsPreset>& Presets() {
    static std::vector<GraphicsPreset> list = ReadPresets();
    return list;
}
} // namespace

std::vector<std::string> GraphicsPresetNames() {
    std::vector<std::string> names;
    for (const auto& preset : Presets()) names.push_back(preset.name);
    return names;
}

void ApplyGraphicsPreset(int index) {
    if (index < 0 || index >= int(Presets().size())) return;
    auto& v = Get();
    ApplyLines(v, Presets()[index].text);
    // dlaa is the upscaler choice now (no AA row): Stock (dlaa=0) is Built-in, a preset with
    // dlaa=1 on Built-in picks the card's best upscaler.
    if (!v.dlaa && SelectedUpscaler() != UpscalerOff) SetUpscaler(UpscalerOff);
    if (v.dlaa && v.upscaler == UpscalerOff) SetUpscaler(DefaultAaUpscaler());
    v.game_smaa = true;  // Stock is the game as shipped: its own SMAA (launcher preset_picked too)
}

int MatchingGraphicsPreset() {
    const std::string now = GraphicsText(Get());
    for (int i = 0; i < int(Presets().size()); ++i) {
        if (Presets()[i].text == now) return i;
    }
    return -1;
}

int SaveGraphicsPreset(const std::string& name) {
    std::string clean;
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' || c == '_') clean += c;
    }
    clean.erase(0, clean.find_first_not_of(' '));
    clean.erase(clean.find_last_not_of(' ') + 1);
    if (clean.empty() || clean == "Stock" || clean == "Recommended" || clean == "Low-end PC" ||
        clean == "Steam Deck")
        return -1;
    std::error_code error;
    std::filesystem::create_directories(PresetDir(), error);
    std::ofstream out{PresetDir() / (clean + ".ini")};
    if (!out) return -1;
    out << "# tlg graphics preset (in-game menu: Image tab; launcher)\n" << GraphicsText(Get());
    out.close();
    Presets() = ReadPresets();
    const auto names = GraphicsPresetNames();
    return int(std::find(names.begin(), names.end(), clean) - names.begin());
}

void DeleteGraphicsPreset(int index) {
    if (index < BuiltInPresets || index >= int(Presets().size())) return;
    std::error_code error;
    std::filesystem::remove(PresetDir() / (Presets()[index].name + ".ini"), error);
    Presets() = ReadPresets();
}

float PresetScale(int preset) {
    static constexpr float scales[PresetCount] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f, 1.0f / 1.5f, 0.5f};
    return scales[std::clamp(preset, 0, PresetCount - 1)];
}

const char* PresetName(int preset) {
    static constexpr const char* names[PresetCount] = {
        "Native AA", "Quality", "Balanced", "Performance", "Ultra Performance",
        "Supersampling 150% (experimental)", "Supersampling 200% (experimental)"};
    return names[std::clamp(preset, 0, PresetCount - 1)];
}

void PresetRenderSize(int preset, int output_width, int output_height, int& width, int& height) {
    // The same rule as the launcher (tlg_run.render_resolution): output / scale, each side
    // rounded to the nearest even number.
    const float scale = PresetScale(preset);
    width = int(std::lround(output_width / scale / 2.0f)) * 2;
    height = int(std::lround(output_height / scale / 2.0f)) * 2;
}

const char* UpscalerName(int upscaler) {
    static constexpr const char* names[UpscalerCount] = {"off", "fsr3", "fsr4", "fsr411", "taa", "dlss", "xess"};
    return names[std::clamp(upscaler, 0, UpscalerCount - 1)];
}

int AaModeOf() {
    const auto& v = Get();
    if (!AaOn() || v.upscaler == UpscalerTaa || v.upscaler == UpscalerOff) return AaOff;
    if (v.upscaler == UpscalerFsr3) return AaFsr3Native;
    if (v.upscaler == UpscalerXess) return AaXessNative;
    return v.upscaler == UpscalerFsr4 ? AaFsr4Native : AaDlaa;
}

void SetAaMode(int mode) {
    auto& v = Get();
    mode = std::clamp(mode, 0, AaModeCount - 1);
    v.dlaa = mode != AaOff;
    if (mode == AaOff) return;
    v.upscaler = mode == AaDlaa         ? UpscalerDlss
                 : mode == AaFsr4Native ? UpscalerFsr4
                 : mode == AaXessNative ? UpscalerXess
                                        : UpscalerFsr3;
    selected_upscaler = -1;
    v.preset = NativeAA;
}

bool AaModeSupported(int mode) {
    if (mode == AaDlaa) return Get().dlss_supported;
    if (mode == AaFsr4Native) return Get().fsr4_supported;
    if (mode == AaXessNative) return Get().xess_supported;
    return true;
}

const char* AaModeName(int mode) {
    static constexpr const char* names[AaModeCount] = {"Off", "DLAA", "FSR 3.1 Native AA", "FSR 4 Native AA",
                                                                "XeSS Native AA"};
    return names[std::clamp(mode, 0, AaModeCount - 1)];
}

} // namespace TlgSettings
