// SPDX-License-Identifier: GPL-2.0-or-later
// Saved FSR 4 choices must be safe before the first rendered frame on older GPUs.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include "platform/settings/tlg_settings.h"

// Windows has no setenv/unsetenv; an empty value removes the variable there.
static void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}
static void UnsetEnv(const char* name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

int main() {
    using namespace TlgSettings;
    const char* path = "upscaler-support-test.ini";
    SetEnv("TLG_CONFIG", path);
    UnsetEnv("TLG_UPSCALER");
    UnsetEnv("TLG_UPSCALE_PRESET");
    UnsetEnv("TLG_RENDER_RES");
    auto& s = Get();
    s.upscaler = UpscalerTaa;
    s.preset = Performance;
    assert(RenderPreset() == NativeAA && s.preset == Performance);
    Save();
    s.upscaler = UpscalerOff;
    Load();
    assert(s.upscaler == UpscalerTaa && s.preset == Performance);
    assert(RenderPreset() == NativeAA);
    s.upscaler = UpscalerFsr3;
    assert(RenderPreset() == Performance);
    for (bool fsr4 : {false, true}) {
        for (int requested = 0; requested < UpscalerCount; ++requested) {
            FILE* config = std::fopen(path, "w");
            assert(config);
            // aa_row=1: a file from after the AA row (older files load every upscaler as DLSS).
            std::fprintf(config, "aa_row=1\ndlaa=1\nupscaler=%s\npreset=3\n", UpscalerName(requested));
            std::fclose(config);
            s.fsr4_problem = nullptr;
            Load();
            assert(s.upscaler == requested);
            ConfigureUpscalerSupport(fsr4);
            const bool unsupported = requested == UpscalerFsr4 && !fsr4;
            assert(s.upscaler == (unsupported ? UpscalerFsr3 : requested));
            assert(s.fsr4_supported == fsr4);
            assert(bool(s.fsr4_problem.load()) == unsupported);
            assert(s.preset == Performance);
            // Startup patch settings still describe the already applied guest patches.
            assert(s.startup_upscaler == requested);
            ConfigureUpscalerSupport(fsr4);
            assert(s.upscaler == (unsupported ? UpscalerFsr3 : requested));
        }
    }
    // "fsr411" was a test setting of older releases: a file or switch that still has it gets FSR 4.
    {
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "aa_row=1\ndlaa=1\nupscaler=fsr411\n");
        std::fclose(config);
        Load();
        assert(s.upscaler == UpscalerFsr4);
        s.upscaler = UpscalerOff;
        SetEnv("TLG_UPSCALER", "fsr411");
        Load();
        UnsetEnv("TLG_UPSCALER");
        assert(s.upscaler == UpscalerFsr4);
    }
    std::string name;
    AaProblem problem = AaStopped;
    while (TakeAaNotice(name, problem)) {
    }
    // The one rule (2026-12-15). The game does not pick: the launcher selects for a fresh tlg.ini
    // (tlg_run.select_first_aa). Without it (no aa_row) the DLSS placeholder runs where DLSS runs;
    // where it cannot, FSR 3.1 with a message, saved. DefaultAaUpscaler (F8, presets): DLSS where
    // it runs, else FSR 4 where it runs fast (RDNA 4), else FSR 3.1.
    struct Pick {
        bool dlss, fsr4, fast;
        int expect;
    };
    for (const Pick p : {Pick{true, true, true, UpscalerDlss}, Pick{false, true, true, UpscalerFsr4},
                         Pick{false, true, false, UpscalerFsr3}, Pick{false, false, false, UpscalerFsr3}}) {
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "dlaa=1\npreset=0\n");
        std::fclose(config);
        s.dlss_supported = p.dlss;
        Load();
        ConfigureUpscalerSupport(p.fsr4, p.fast);
        ConfigureDlssSupport(p.dlss, p.dlss ? nullptr : "test");
        assert(DefaultAaUpscaler() == p.expect);
        assert(s.upscaler == (p.dlss ? UpscalerDlss : UpscalerFsr3));
        assert(TakeAaNotice(name, problem) == !p.dlss);
        assert(p.dlss || (name == "DLSS" && problem == AaNotOnThisCard));
        Load();
        assert(s.upscaler == (p.dlss ? UpscalerDlss : UpscalerFsr3));
    }
    assert(IsRdna4(0x1002, 0x7550) && IsRdna4(0x1002, 0x7590) && !IsRdna4(0x1002, 0x744c) && !IsRdna4(0x10de, 0x7550));
    // A stale choice this PC cannot run (DLSS after a card swap): FSR 3.1, tlg.ini rewritten, a message.
    {
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "aa_row=1\ndlaa=1\nupscaler=dlss\npreset=0\n");
        std::fclose(config);
        s.dlss_supported = true; // the last check, before this start's
        Load();
        assert(s.upscaler == UpscalerDlss);
        ConfigureUpscalerSupport(true, false);
        ConfigureDlssSupport(false, "test", true); // its files are not in the game folder
        assert(s.upscaler == UpscalerFsr3 && SelectedUpscaler() == UpscalerFsr3);
        assert(TakeAaNotice(name, problem) && name == "DLSS" && problem == AaFilesMissing);
        assert(!TakeAaNotice(name, problem));
        Load();
        assert(s.upscaler == UpscalerFsr3);
    }
    // It ran, then failed: FSR 3.1 until the next start; tlg.ini keeps the choice.
    {
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "aa_row=1\ndlaa=1\nupscaler=dlss\npreset=0\n");
        std::fclose(config);
        s.dlss_supported = true;
        Load();
        ConfigureDlssSupport(true, nullptr);
        assert(s.upscaler == UpscalerDlss);
        AaCannotRun("DLSS", AaStopped, "test");
        AaCannotRun("DLSS", AaStopped, "test"); // the same failure twice in a row: one message
        assert(s.upscaler == UpscalerFsr3 && SelectedUpscaler() == UpscalerDlss);
        assert(TakeAaNotice(name, problem) && name == "DLSS" && problem == AaStopped);
        assert(!TakeAaNotice(name, problem));
        Save();
        Load();
        assert(s.upscaler == UpscalerDlss);
    }
    s.startup_preset = Quality;
    s.startup_upscaler = UpscalerFsr3;
    s.upscaler = UpscalerFsr3;
    s.preset = Performance;
    assert(RenderPreset() == Performance);
    SetEnv("TLG_RENDER_RES", "1706x960");
    assert(RenderPreset() == Quality);
    SetEnv("TLG_RENDER_RES", "");
    assert(!FixedRenderSession());
    UnsetEnv("TLG_RENDER_RES");
    std::remove(path);
    std::puts("Upscaler support: saved choices and FSR 3.1 fallback PASS");
}
