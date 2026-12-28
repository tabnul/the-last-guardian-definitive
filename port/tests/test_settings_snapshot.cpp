// tlg.ini read and write (tlg_settings.cpp), pinned to a checked-in snapshot: a run of Load + Save
// over many tlg.ini files (every key with a normal, a too high, a negative, an empty and a garbage
// value) and the environment overrides, with each step's saved file and the fields Save leaves out.
// A change to how a key loads or saves shows here as a changed line.
//
// Run with the snapshot path (ctest does). On purpose changed? Rebuild, then run once with
// TLG_UPDATE_SNAPSHOT=1 to rewrite tests/data/settings_snapshot.txt, and check the diff.
//
// The settings are one process-wide object: the steps run in a fixed order and each step starts
// from what the step before it left (as a reload in the game does).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "tlg_settings.h"

namespace {

void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void Unset(const char* name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

// Every environment switch Load reads.
const char* const EnvSwitches[] = {
    "TLG_UPSCALER", "TLG_FSR_SHARPNESS", "TLG_JITTER", "TLG_REACTIVE", "TLG_REACTIVE_SCALE",
    "TLG_REACTIVE_THRESHOLD", "TLG_REACTIVE_MAX", "TLG_UPSCALE_PRESET", "TLG_DEFERRED_READBACK",
    "TLG_STALE_READBACK", "TLG_FSR1", "TLG_RCAS", "TLG_FRAMES_AHEAD", "TLG_SHOW_FPS", "TLG_FSR_VELOCITY",
    "TLG_DLSS_PRESET", "TLG_MOUSE", "TLG_MOUSE_SENS", "TLG_MOUSE_INVERT_Y", "TLG_SMAA", "TLG_DLAA", "TLG_LEVEL_SELECT", "TLG_TRICO_DROOL",
    "TLG_TRICO_HELMET", "TLG_BOY_TATTOOS", "TLG_BUTTON_ICONS", "TLG_HIDE_HINTS", "TLG_MOD_TREASURES", "TLG_MOD_HORNS",
    "TLG_MOD_PLAYS", "TLG_MOD_THROW_UP", "TLG_MOD_HINTS", "TLG_MOD_FOXTAIL", "TLG_MOD_MISCHIEF",
    "TLG_TRUST_METER", "TLG_CAS", "TLG_COLOR_ADJUST", "TLG_HDR", "TLG_FG", "TLG_ARENA_RELEASE",
    "TLG_GC_LIVE_BUDGET", "TLG_SHADOW_LITE", "TLG_SHADER_PREBUILD",
    "TLG_ASYNC_SHADERS", "TLG_OBJECT_MOTION", "TLG_ENGINE_FPS", "TLG_RESOLUTION_PATCH",
    "TLG_RENDER_RESOLUTION", "TLG_RENDER_RES", "TLG_SETTINGS_RELOAD"};

// Every key Set reads, plus one it does not know.
const char* const Keys[] = {
    "overlay_fps", "overlay_frametime", "overlay_upscaler", "overlay_gpu", "overlay_cpu", "overlay_ram",
    "overlay_vram", "overlay_scale", "overlay_corner", "overlay_opacity", "overlay_layout", "menu_tab",
    "aa_row", "dlss_supported", "xess_supported", "dlss_fg_supported", "fsr4_supported", "fsr4_default",
    "key_map", "audio_device", "trophy_key", "pad_combo_quit", "pad_combo_menu", "pad_combo_qa",
    "pad_combo_photo", "quit_key", "pad_photo_shot", "pad_photo_up", "pad_photo_down", "pad_photo_fast",
    "pad_photo_slow", "pad_photo_help", "pad_photo_world", "pad_photo_sticks", "pad_photo_bogus",
    "photo_invert_y", "audio_surround", "audio_mute", "upscaler", "preset", "sharpen", "sharpness", "jitter", "reactive",
    "object_motion", "reactive_scale", "reactive_threshold", "reactive_max", "fsr_velocity", "dlss_preset",
    "debug_view", "show_fps", "display_mode", "vsync", "fps_limit", "fsr1", "rcas", "rcas_strength",
    "game_smaa", "dlaa", "level_select", "shadow_scale", "bloom", "dof", "motion_blur", "vignette_add",
    "ssao", "ssr", "game_sharpen", "trico_feathers", "boy_wind", "tree_wind",
    "fog_distance", "haze_fringe", "grass_smooth", "shadow_lite", "fov", "lod_bias", "texture_pack",
    "aniso", "smaa", "cas", "cas_strength", "color_adjust", "color_brightness", "color_contrast",
    "color_saturation", "color_gamma", "frames_queued", "frame_generation", "readback_batch",
    "texture_cleanup", "credits_fps", "slow_motion", "trico_fur", "trico_drool", "trico_helmet", "boy_tattoos",
    "button_icons", "hide_hints", "trophy_popup", "trico_favourites", "trico_bar_group", "mod_treasures",
    "mod_horns", "mod_foxtail", "mod_mischief", "trust_meter", "mod_plays", "mod_throw_up", "mod_hints",
    "leaf_ao", "keep_gpu_textures", "shader_prebuild", "arena_release", "gc_live_budget",
    "resolution", "render_resolution" /* removed (issue 368): Load ignores it */, "engine_fps", "hdr", "photo_hdr", "deferred_readback", "stale_readback",
    "restart_unconfirmed", "fsr4_auto_exposure", "fsr4_invert_jitter", "live_resolution",
    "mouse_enabled", "mouse_invert_y", "mouse_sensitivity", "output_res", "not_a_key",
    "mouse_smoothing" /* removed (issue #136): old files keep it, Load ignores it */,
    "shadow_distance" /* removed: old files keep it, Load ignores it */};

const char* const ConfigPath = "settings-snapshot-test.ini";

// Line ends dropped to \n: Save() writes the platform's own (\r\n on Windows).
std::string ReadAll(const char* path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    std::string text = s.str();
    std::erase(text, '\r');
    return text;
}

void WriteAll(const char* path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

std::string AllKeys(const char* value) {
    std::string text;
    for (const char* key : Keys) text += std::string(key) + "=" + value + "\n";
    return text;
}

std::string output;

// Load (file = nullptr: no tlg.ini), save, and record the saved file and the fields Save leaves out.
void Step(const char* name, const char* file) {
    std::remove(ConfigPath);
    if (file) WriteAll(ConfigPath, file);
    TlgSettings::Load();
    TlgSettings::Save();
    const auto& v = TlgSettings::Get();
    char extra[512];
    std::snprintf(extra, sizeof(extra),
                  "-- not saved: rcas=%d rcas_strength=%d cas=%d cas_strength=%d async_shaders=%d\n"
                  "-- startup: preset=%d upscaler=%d object_motion=%d output_res=%d live_resolution=%d "
                  "resolution=%d engine_fps=%d applied_engine_fps=%d deferred_readback=%d "
                  "stale_readback=%d hdr=%d shader_prebuild=%d\n",
                  int(v.rcas.load()), v.rcas_strength.load(), int(v.cas.load()), v.cas_strength.load(),
                  int(v.async_shaders.load()), v.startup_preset, v.startup_upscaler, int(v.startup_object_motion),
                  v.startup_output_res, v.startup_live_resolution, v.startup_resolution,
                  v.startup_engine_fps, v.applied_engine_fps.load(), int(v.startup_deferred_readback),
                  int(v.startup_stale_readback), int(v.startup_hdr), int(v.startup_shader_prebuild));
    output += std::string("== ") + name + "\n" + ReadAll(ConfigPath) + extra;
}

void EnvStep(const char* name, const std::vector<std::pair<const char*, const char*>>& env) {
    for (const auto& [key, value] : env) SetEnv(key, value);
    Step(name, ReadAll(ConfigPath).c_str());
    for (const auto& [key, value] : env) Unset(key);
}

} // namespace

int main(int argc, char** argv) {
    assert(argc >= 2 && "usage: settings-snapshot-test <tests/data/settings_snapshot.txt>");
    for (const char* name : EnvSwitches) Unset(name);
    SetEnv("TLG_CONFIG", ConfigPath);
    SetEnv("TLG_TEXPACK_DIR", "settings-snapshot-test-no-packs");

    Step("no tlg.ini", nullptr);
    Step("empty tlg.ini", "");
    Step("comments and lines without =", "# comment\n\nupscaler\n=1\n  \n");
    Step("every key 1", AllKeys("1").c_str());
    Step("every key 0", AllKeys("0").c_str());
    Step("every key 2", AllKeys("2").c_str());
    Step("every key too high", AllKeys("9999").c_str());
    Step("every key negative", AllKeys("-5").c_str());
    Step("every key a fraction", AllKeys("0.5").c_str());
    Step("every key empty", AllKeys("").c_str());
    Step("every key garbage", AllKeys("abc").c_str());
    Step("a normal file",
         "aa_row=1\nupscaler=fsr4\npreset=2\nsharpen=1\nsharpness=0.35\njitter=1\nreactive=1\n"
         "reactive_scale=1.50\nreactive_threshold=0.20\nreactive_max=0.90\nfsr_velocity=0.75\n"
         "dlss_preset=11\ndebug_view=0\nshow_fps=1\ndisplay_mode=borderless\nvsync=0\nfps_limit=144\n"
         "output_res=2560x1440\nresolution=1280x720\nengine_fps=60\nhdr=1\nframe_generation=1\n"
         "audio_device=Speakers (Realtek)\naudio_surround=1\ntrophy_key=F9\ntrophy_popup=0\n"
         "key_map=w=up;s=down\nmouse_enabled=1\nmouse_sensitivity=2.25\nmouse_smoothing=0.30\n"
         "mouse_accel=0.50\nmouse_deadzone=0.10\ndlaa=1\nshadow_scale=4\nsmaa=1\ncolor_adjust=1\n"
         "color_brightness=0.10\ncolor_contrast=1.20\ncolor_saturation=0.80\ncolor_gamma=1.10\n"
         "pad_combo_quit=L2+R2+Options\npad_combo_menu=R3+L2\nquit_key=Ctrl+X\npad_photo_shot=Square\n"
         "trico_favourites=3,7,12\ntrico_bar_group=2\nbutton_icons=xbox\nlive_resolution=auto\n"
         "texture_pack=Remaster\nbloom=150\nfov=90\nlod_bias=-2\naniso=12\ncredits_fps=60\n"
         "overlay_scale=120\noverlay_corner=2\noverlay_opacity=80\noverlay_layout=1\nmenu_tab=3\n"
         "dlss_supported=1\nxess_supported=0\ndlss_fg_supported=1\nfsr4_supported=1\nfsr4_default=1\n"
         "rcas=0\nrcas_strength=40\ncas=0\ncas_strength=30\n");
    for (const char* upscaler : {"off", "taa", "dlss", "fsr3", "fsr4", "fsr411", "xess", "bogus"}) {
        const std::string name = std::string("upscaler=") + upscaler;
        Step(name.c_str(), ("aa_row=1\ndlaa=1\nupscaler=" + std::string(upscaler) + "\n").c_str());
    }
    Step("old file without aa_row", "upscaler=fsr3\ndlaa=1\n");
    Step("old file with AA off", "aa_row=1\nupscaler=fsr3\ndlaa=0\n");
    Step("button icons by name", "button_icons=playstation\n");
    Step("output_res not in the list", "output_res=1234x567\n");
    Step("resolution: the running size", "resolution=1920x1080\n");  // issue 368: no pending pick, not saved
    Step("resolution not in the list", "resolution=1440p\n");
    Step("long key_map", ("key_map=" + std::string(1500, 'k') + "\n").c_str());

    EnvStep("env: every override 1", [] {
        std::vector<std::pair<const char*, const char*>> env;
        for (const char* name : EnvSwitches)
            if (std::string(name) != "TLG_UPSCALER" && std::string(name) != "TLG_SETTINGS_RELOAD")
                env.push_back({name, "1"});
        return env;
    }());
    EnvStep("env: every override 0", [] {
        std::vector<std::pair<const char*, const char*>> env;
        for (const char* name : EnvSwitches)
            if (std::string(name) != "TLG_UPSCALER" && std::string(name) != "TLG_SETTINGS_RELOAD")
                env.push_back({name, "0"});
        return env;
    }());
    EnvStep("env: numbers", {{"TLG_FSR_SHARPNESS", "0.8"}, {"TLG_REACTIVE_SCALE", "3.5"},
                             {"TLG_UPSCALE_PRESET", "3"}, {"TLG_FRAMES_AHEAD", "2"}, {"TLG_DLSS_PRESET", "12"},
                             {"TLG_MOUSE_SENS", "0.01"}, {"TLG_TRICO_DROOL", "2"}, {"TLG_TRICO_HELMET", "4"},
                             {"TLG_BUTTON_ICONS", "playstation"}, {"TLG_TRUST_METER", "2"}, {"TLG_FG", "2"},
                             {"TLG_ENGINE_FPS", "1000"}});
    EnvStep("env: upscaler dlss", {{"TLG_UPSCALER", "dlss"}});
    EnvStep("env: upscaler fsr4", {{"TLG_UPSCALER", "fsr4"}});
    EnvStep("env: upscaler bogus", {{"TLG_UPSCALER", "bogus"}});
    Step("back to a normal file", "aa_row=1\nupscaler=dlss\ndlaa=1\npreset=1\n");
    // The removed shadow distance (Low-end PC had 50): no effect, and the file is that preset again.
    TlgSettings::ApplyGraphicsPreset(2);
    TlgSettings::Save();
    Step("old Low-end PC file with the removed shadow distance", (ReadAll(ConfigPath) + "shadow_distance=50\n").c_str());
    assert(TlgSettings::GraphicsPresetNames()[2] == "Low-end PC" && TlgSettings::MatchingGraphicsPreset() == 2);
    std::remove(ConfigPath);

    const char* snapshot = argv[1];
    if (const char* update = std::getenv("TLG_UPDATE_SNAPSHOT"); update && update[0] == '1') {
        WriteAll(snapshot, output);
        std::printf("settings snapshot: wrote %s\n", snapshot);
        return 0;
    }
    const std::string expected = ReadAll(snapshot);
    if (expected == output) {
        std::printf("settings snapshot: ok\n");
        return 0;
    }
    WriteAll("settings-snapshot-actual.txt", output);
    std::istringstream a{expected}, b{output};
    std::string want, got;
    for (int line = 1;; ++line) {
        const bool more_a = bool(std::getline(a, want)), more_b = bool(std::getline(b, got));
        if (!more_a && !more_b) break;
        if (!more_a || !more_b || want != got) {
            std::printf("settings snapshot: line %d differs\n  expected: %s\n  got:      %s\n"
                        "(full output in settings-snapshot-actual.txt)\n",
                        line, more_a ? want.c_str() : "<end>", more_b ? got.c_str() : "<end>");
            break;
        }
    }
    return 1;
}
