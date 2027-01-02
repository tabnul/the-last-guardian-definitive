// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: graphics options of the in-game menu (Insert / R3+L2), kept in tlg.ini. The live ones
// apply on the next frame; the startup ones (patches) are read by tlg_run.py and
// apply through "Apply and restart". The launcher reads and writes the same keys.
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <string>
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

/// A width and height the player typed (public issue 234).
struct CustomSize {
    int width = 0;
    int height = 0;
    bool operator==(const CustomSize&) const = default;
};
/// The place after the listed sizes: the player's own width and height.
inline constexpr int CustomResolution = int(OutputSizes.size());
/// The limits of a custom size, the same in tlg_run.custom_size (tests/test_ingame_resolution.py): no more pixels than the
/// largest listed size, a shape from 5:4 to 3.6:1, both sides even (the engine halves its pictures).
inline constexpr int CustomMinWidth = 640, CustomMaxWidth = 7680, CustomMinHeight = 480, CustomMaxPixels = 7680 * 2160;
/// The nearest allowed size: the width is kept inside its limits first, then the height follows its shape.
constexpr CustomSize ClampCustomSize(int width, int height) {
    width = std::clamp(width, CustomMinWidth, CustomMaxWidth) / 2 * 2;
    const int low = std::max(CustomMinHeight, (width * 5 + 17) / 18);
    const int high = std::min(width * 4 / 5, CustomMaxPixels / width);
    return {width, std::clamp(height, (low + 1) / 2 * 2, high / 2 * 2) / 2 * 2};
}
/// "WxH" as a custom size; {0, 0} for other text or a size outside the limits.
inline CustomSize ParseCustomSize(std::string_view text) {
    const char* const end = text.data() + text.size();
    int width = 0, height = 0;
    const auto first = std::from_chars(text.data(), end, width);
    if (first.ec != std::errc{} || first.ptr == end || *first.ptr != 'x') {
        return {};
    }
    const auto second = std::from_chars(first.ptr + 1, end, height);
    if (second.ec != std::errc{} || second.ptr != end) {
        return {};
    }
    const CustomSize even{width / 2 * 2, height / 2 * 2};
    return ClampCustomSize(width, height) == even ? even : CustomSize{};
}
inline std::string SizeText(CustomSize size) {
    return std::to_string(size.width) + "x" + std::to_string(size.height);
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
/// What the present limit really allows: the engine ceiling caps it.
inline int EffectiveFps(int limit, int engine_fps) {
    return limit == 0 || limit > engine_fps ? engine_fps : limit;
}

/// The present thread's frame limit: never above the engine rate the patches applied, since the
/// engine steps a fixed time per frame and faster flips speed the game up. 0 stays vblank paced.
inline int PresentLimit(int limit, int engine_fps) {
    return limit == 0 ? 0 : EffectiveFps(limit, engine_fps);
}

/// The present thread's frame limit when the menu says "Unlimited": the engine rate if the refresh ticks faster, else 0 (vblank paced).
/// Unlocked ticks at its own engine rate (both 1000) and still gets a limit: with 0 a finished frame waits for the next tick.
inline int UnlimitedPresentLimit(int engine_fps, int vblank_hz) {
    const bool unlocked = engine_fps == UncappedEngineFps && vblank_hz >= engine_fps;
    return unlocked || vblank_hz > engine_fps ? engine_fps : 0;
}

} // namespace TlgGraphics
