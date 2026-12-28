// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: graphics options of the in-game menu (Insert / R3+L2), kept in tlg.ini. The live ones
// apply on the next frame; the startup ones (patches, GPU readback modes) are read by tlg_run.py and
// apply through "Apply and restart". The launcher reads and writes the same keys.
#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace TlgGraphics {

enum DisplayMode : int { Windowed = 0, Borderless = 1, Fullscreen = 2, DisplayModeCount };
inline constexpr std::array<std::string_view, DisplayModeCount> DisplayModeKeys = {
    "windowed", "borderless", "fullscreen"};
inline constexpr std::array<const char*, DisplayModeCount> DisplayModeNames = {
    "Windowed", "Borderless", "Fullscreen"};

/// Present rate limits; 0 = unlimited.
inline constexpr std::array<int, 6> FpsLimits = {30, 60, 90, 120, 240, 0};

/// The output sizes of the in-game Resolution row (issue 368), in the order of the launcher's list
/// (tlg_run.RESOLUTIONS; tests/test_ingame_resolution.py keeps the two equal): 16:9, 21:9 and
/// 32:9 (experimental), 16:10. The launcher's resolution patch makes the game draw at the size.
inline constexpr std::array<std::string_view, 14> OutputSizes = {
    "1280x720",  "1920x1080", "2560x1440", "3840x2160", "2560x1080", "3440x1440", "3840x1600",
    "5120x2160", "3840x1080", "5120x1440", "7680x2160", "1280x800",  "1920x1200", "2560x1600"};
/// Engine frame rate ceilings: 60 is the game's own, 120 and 240 are frame rate patches.
inline constexpr std::array<int, 3> EngineFps = {60, 120, 240};

template <typename T, std::size_t N>
constexpr int IndexOf(const std::array<T, N>& values, const T& value, int fallback) {
    for (std::size_t i = 0; i < N; ++i) {
        if (values[i] == value) return int(i);
    }
    return fallback;
}

/// Case-insensitive: the launchers wrote "Borderless"/"Fullscreen" and every such tlg.ini
/// opened the game windowed.
inline int ParseDisplayMode(std::string_view text) {
    for (std::size_t i = 0; i < DisplayModeKeys.size(); ++i) {
        const std::string_view key = DisplayModeKeys[i];
        if (key.size() == text.size() &&
            std::equal(key.begin(), key.end(), text.begin(), [](char a, char b) {
                return a == (b >= 'A' && b <= 'Z' ? char(b - 'A' + 'a') : b);
            })) {
            return int(i);
        }
    }
    return Windowed;
}
/// A listed limit, else unlimited.
inline int ParseFpsLimit(int value) {
    return IndexOf(FpsLimits, value, -1) >= 0 ? value : 0;
}
/// Index into OutputSizes ("WxH"); -1 for any other text.
inline int ParseResolution(std::string_view text) {
    return IndexOf(OutputSizes, text, -1);
}
/// A listed ceiling, else 120 (the default patch).
inline int ParseEngineFps(int value) {
    return IndexOf(EngineFps, value, -1) >= 0 ? value : 120;
}
/// tlg: the launch's TLG_ENGINE_FPS (launcher/tlg_run.py, TLG_FPS): 30 unpatched, 60 with the
/// 60 FPS patches, 120 the fixed 120 mode, 1000 unlocked (experimental: no ceiling); another
/// value is taken as a 60/120/240 ceiling.
inline constexpr int UncappedEngineFps = 1000;
inline int ParseAppliedEngineFps(int value) {
    return value == 30 || value == UncappedEngineFps ? value : ParseEngineFps(value);
}

/// Frames the GPU command thread may queue ahead of the GPU; 0 = unbounded.
inline constexpr std::array<int, 3> FramesQueued = {1, 2, 0};
inline int ParseFramesQueued(int value) {
    return IndexOf(FramesQueued, value, -1) >= 0 ? value : 1;
}
/// Readback batch limit in MiB (buffer_cache.cpp): 0 = off, only the window around a fault.
inline constexpr std::array<int, 3> ReadbackBatchMb = {0, 16, 64};
inline int ParseReadbackBatch(int value) {
    return IndexOf(ReadbackBatchMb, value, -1) >= 0 ? value : 0;
}
/// RCAS / CAS strength in percent; invalid values fall back to `fallback` (RCAS 75, CAS 100).
inline int ParseRcasStrength(int value, int fallback = 75) {
    return value >= 0 && value <= 100 ? value : fallback;
}
/// CAS sharpness (0 to 1) for a strength in percent.
inline float CasSharpness(int strength) {
    return float(ParseRcasStrength(strength, 100)) / 100.0f;
}

/// CAS sharpness (0 to 1) from the one Sharpening slider (0 to 4; CAS stops at 1).
inline float CasFromSharpness(float sharpness) {
    return sharpness != sharpness ? 0.0f : sharpness < 0.0f ? 0.0f : sharpness > 1.0f ? 1.0f : sharpness;
}

/// Color adjustments (post_process.frag): range and neutral value of each slider.
struct ColorRange {
    float min, max, neutral;
};
inline constexpr ColorRange Brightness{-0.5f, 0.5f, 0.0f};
inline constexpr ColorRange Contrast{0.5f, 1.5f, 1.0f};
inline constexpr ColorRange Saturation{0.0f, 2.0f, 1.0f};
inline constexpr ColorRange Gamma{0.5f, 2.0f, 1.0f};
/// Clamped into the range; NaN gives the neutral value.
inline float ClampColor(const ColorRange& range, float value) {
    return value != value ? range.neutral
           : value < range.min ? range.min
           : value > range.max ? range.max
                               : value;
}
/// FSR RCAS attenuation for a strength: 0 is the sharpest, 2 the softest.
inline float RcasAttenuation(int strength) {
    return 2.0f * (1.0f - float(ParseRcasStrength(strength)) / 100.0f);
}
/// Whether the FSR pass runs: FSR 1 when the window is larger than the game's image, RCAS
/// alone when they are the same size. A smaller window is left to the regular scaling.
inline bool FsrPassRuns(bool fsr1, bool rcas, int in_w, int in_h, int out_w, int out_h) {
    const bool upscale = in_w < out_w && in_h < out_h;
    const bool same = in_w == out_w && in_h == out_h;
    return (fsr1 && upscale) || (rcas && same);
}

/// What the present limit really allows: the engine ceiling caps it.
inline int EffectiveFps(int limit, int engine_fps) {
    return limit == 0 || limit > engine_fps ? engine_fps : limit;
}

/// The present thread's frame limit: never above the engine rate the patches applied, since the
/// engine steps a fixed time per frame and faster flips speed the game up. 0 stays vblank paced.
inline int PresentLimit(int limit, int engine_fps) {
    return limit == 0 ? 0 : EffectiveFps(limit, engine_fps);
}

} // namespace TlgGraphics
