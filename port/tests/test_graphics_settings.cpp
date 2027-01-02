// tlg.ini graphics keys (tlg_settings.cpp, tlg_graphics.h).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include "platform/settings/tlg_graphics.h"
#include "platform/settings/tlg_settings.h"

#ifndef _WIN32
static int _putenv_s(const char* name, const char* value) { return setenv(name, value, 1); }
#endif

namespace G = TlgGraphics;

static std::string Read(const char* path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

int main() {
    assert(G::ParseDisplayMode("borderless") == G::Borderless && G::ParseDisplayMode("bogus") == G::Windowed);
    assert(G::ParseFpsLimit(240) == 240 && G::ParseFpsLimit(75) == 0);
    assert(G::ParseResolution("2560x1440") == 2 && G::ParseResolution("1280x800") == 11 && G::ParseResolution("1440p") == -1);
    // Public issue 234: a custom size (the same limits as tlg_run.custom_size, test_ingame_resolution.py)
    assert((G::ParseCustomSize("2556x1179") == G::CustomSize{2556, 1178}));
    assert((G::ParseCustomSize("1280x1024") == G::CustomSize{1280, 1024}));
    for (const char* bad : {"1080x1920", "7680x4320", "320x240", "1440p", "", "1920x", "4000x1000"}) {
        assert(G::ParseCustomSize(bad).width == 0);
    }
    for (const auto size : G::OutputSizes) assert(G::SizeText(G::ParseCustomSize(size)) == size);
    for (int w = 0; w < 9000; w += 7) {
        for (int h = 0; h < 6000; h += 97) {
            const auto size = G::ClampCustomSize(w, h);
            assert(G::ParseCustomSize(G::SizeText(size)) == size);
        }
    }
    assert(G::ParseEngineFps(240) == 240 && G::ParseEngineFps(90) == 120);
    // unlocked (experimental): no ceiling, a menu limit still applies
    assert(G::ParseAppliedEngineFps(1000) == 1000 && G::ParseEngineFps(1000) == 120);
    assert(G::PresentLimit(0, 1000) == 0 && G::PresentLimit(144, 1000) == 144);
    // "Unlimited" in the launcher's modes: the engine's rate; unlocked 1000 and not 0 (0 waits for the next tick)
    assert(G::UnlimitedPresentLimit(1000, 1000) == 1000 && G::UnlimitedPresentLimit(120, 240) == 120);
    assert(G::UnlimitedPresentLimit(30, 240) == 30 && G::UnlimitedPresentLimit(60, 60) == 0);
    assert(G::UnlimitedPresentLimit(1000, 60) == 0);  // a slower refresh paces the frames
    assert(G::ParseFramesQueued(2) == 2 && G::ParseFramesQueued(0) == 0 && G::ParseFramesQueued(5) == 1);
    assert(G::ClampColor(G::Gamma, 9.0f) == 2.0f && G::ClampColor(G::Contrast, 0.1f) == 0.5f);
    assert(G::ClampColor(G::Saturation, 0.0f / 0.0f) == 1.0f && G::ClampColor(G::Brightness, 0.25f) == 0.25f);
    assert(G::EffectiveFps(0, 120) == 120 && G::EffectiveFps(240, 120) == 120 && G::EffectiveFps(60, 240) == 60);
    // An unpatched engine steps 1/60 s per frame: presenting faster speeds the game up.
    assert(G::PresentLimit(120, 60) == 60 && G::PresentLimit(240, 120) == 120 && G::PresentLimit(240, 240) == 240);
    assert(G::PresentLimit(0, 60) == 0 && G::PresentLimit(30, 60) == 30);  // 0: paced by vblank

    const char* path = "graphics-settings-test.ini";
    {
        std::ofstream out(path);
        out << "display_mode=borderless\nvsync=0\nfps_limit=240\n"
               "resolution=1920x1080\nengine_fps=240\nframes_queued=2\n"
               "smaa=1\nfsr1=1\nreadback_batch=16\nnot_a_key=1\ncolor_adjust=1\ncolor_brightness=0.10\n"
               "color_contrast=1.20\ncolor_saturation=0.80\ncolor_gamma=9\nrenderer=vulkan\n";
    }
    _putenv_s("TLG_CONFIG", path);
    auto& v = TlgSettings::Get();
    // SMAA is off by default; the SDR color adjustment (neutral, gamma 1) is on.
    assert(!v.smaa && v.color_adjust && v.color_gamma == 1.0f);
    TlgSettings::Load();
    assert(v.display_mode == G::Borderless && !v.vsync && v.fps_limit == 240);
    // resolution: the size this launch runs at (no TLG_RESOLUTION_PATCH: 1920x1080) is no pending pick
    assert(v.resolution == 1 && v.startup_resolution == 1 && v.engine_fps == 240);
    assert(v.frames_queued == 2);
    assert(v.smaa && v.color_adjust && v.color_gamma == 2.0f);
    assert(v.brightness == 0.10f && v.contrast == 1.20f && v.saturation == 0.80f);
    assert(!TlgSettings::GraphicsNeedRestart());
    assert(v.applied_engine_fps == 240);  // no TLG_ENGINE_FPS: the configured rate
    _putenv_s("TLG_ENGINE_FPS", "60");    // tlg_run.py: the frame rate patch did not apply
    TlgSettings::Load();
    assert(v.engine_fps == 240 && v.applied_engine_fps == 60 && !TlgSettings::GraphicsNeedRestart());
    _putenv_s("TLG_ENGINE_FPS", "");
    v.engine_fps = 120;
    assert(TlgSettings::GraphicsNeedRestart());
    // Frame generation: off at a 30 FPS game rate (limit, launch mode, end credits), the choice stays.
    v.frame_generation = 2;
    v.applied_engine_fps = 120;
    v.fps_limit = 0;
    assert(!TlgSettings::FrameGenerationBlocked() && TlgSettings::EffectiveFrameGeneration() == 2);
    v.fps_limit = 30;
    assert(TlgSettings::FrameGenerationBlocked() && TlgSettings::EffectiveFrameGeneration() == 0);
    v.fps_limit = 60;
    assert(!TlgSettings::FrameGenerationBlocked() && TlgSettings::EffectiveFrameGeneration() == 2);
    v.applied_engine_fps = 30;
    assert(TlgSettings::FrameGenerationBlocked() && TlgSettings::EffectiveFrameGeneration() == 0);
    v.applied_engine_fps = 120;
    v.credits_fps_lock = 30;  // not greyed in the menu, paused while it lasts
    assert(!TlgSettings::FrameGenerationBlocked() && TlgSettings::EffectiveFrameGeneration() == 0);
    v.credits_fps_lock = 60;
    assert(TlgSettings::EffectiveFrameGeneration() == 2);
    v.credits_fps_lock = 0;
    v.frame_generation = 1;  // DLSS: off only once the card's check said no
    assert(TlgSettings::EffectiveFrameGeneration() == 1);
    v.dlss_fg_supported = 0;
    assert(TlgSettings::EffectiveFrameGeneration() == 0 && v.frame_generation == 1);
    v.dlss_fg_supported = -1;
    v.frame_generation = 0;
    v.applied_engine_fps = 60;
    v.fps_limit = 60;  // live: no restart because of it
    v.engine_fps = 240;
    assert(!TlgSettings::GraphicsNeedRestart());

    TlgSettings::Save();
    const std::string saved = Read(path);
    for (const char* line : {"display_mode=borderless\n", "vsync=0\n", "fps_limit=60\n",
                             "engine_fps=240\n", "frames_queued=2\n", "smaa=1\n",
                             "color_adjust=1\n", "color_brightness=0.10\n", "color_contrast=1.20\n",
                             "color_saturation=0.80\n", "color_gamma=2.00\n",
                             "renderer=vulkan\n"}) {  // issue 188: an older release's engine choice survives the menu's Save
        assert(saved.find(line) != std::string::npos);
    }
    // Keys only the Classic Engine read are left out, as every unknown key.
    for (const char* gone : {"fsr1", "readback_batch", "not_a_key"}) assert(saved.find(gone) == std::string::npos);
    // Issue 368: no resolution line while the pick is the running size; the old key is gone.
    assert(saved.find("\nresolution=") == std::string::npos && saved.find("render_resolution") == std::string::npos);
    v.resolution = 0;  // Display > Resolution: 1280x720 for the next start
    assert(TlgSettings::ResolutionPending() && TlgSettings::GraphicsNeedRestart());
    TlgSettings::Save();
    assert(Read(path).find("\nresolution=1280x720\n") != std::string::npos);
    _putenv_s("TLG_RESOLUTION_PATCH", "1280x720");  // the launcher took it: the next launch runs at it
    TlgSettings::Load();
    assert(v.resolution == 0 && v.startup_resolution == 0 && !TlgSettings::ResolutionPending());
    _putenv_s("TLG_RESOLUTION_PATCH", "1366x768");  // a size the row does not list
    TlgSettings::Load();
    assert(v.startup_resolution == G::CustomResolution && TlgSettings::ResolutionPending());
    v.resolution = G::CustomResolution;  // Custom (public issue 234): another height than the running one
    v.custom_width = 1366;
    v.custom_height = 1024;
    TlgSettings::Save();
    assert(Read(path).find("\nresolution=1366x1024\n") != std::string::npos);
    TlgSettings::Load();
    assert(v.resolution == G::CustomResolution && v.custom_height == 1024 && TlgSettings::ResolutionPending());
    v.custom_height = 768;
    assert(!TlgSettings::ResolutionPending());
    _putenv_s("TLG_RESOLUTION_PATCH", "");

    {
        std::ofstream out(path);
        out << "display_mode=huge\nfps_limit=7\nresolution=8K\nengine_fps=1\nframes_queued=9\n";
    }
    TlgSettings::Load();
    assert(v.display_mode == G::Windowed && v.fps_limit == 0 && v.resolution == -1 && v.engine_fps == 120);
    assert(v.frames_queued == 1);
    std::remove(path);
    std::puts("PASS: graphics settings");
}
