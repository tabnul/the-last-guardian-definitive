// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <string_view>

#include "base/types.h"

/// The records and answers of the console's screen interface, as far as the game uses them. Plain rules without any state: output/screen.cpp and
/// output/screen_calls.cpp work with them, tests/test_screen_rules.cpp checks them.
namespace Core::ScreenRules {

constexpr u32 MaxBuffers = 16;
constexpr u32 MaxSets = 4; ///< sets of display buffers that share their settings
constexpr s32 TheScreen = 1; ///< the handle of the one screen there is
constexpr s32 MostWaiting = 16; ///< flips that may wait at a time

/// The answers the game may compare with.
constexpr s32 Ok = 0;
constexpr s32 WrongValue = static_cast<s32>(0x80290001u);
constexpr s32 WrongAddress = static_cast<s32>(0x80290002u);
constexpr s32 WrongPitch = static_cast<s32>(0x80290004u);
constexpr s32 WrongOrder = static_cast<s32>(0x80290007u);
constexpr s32 WrongShape = static_cast<s32>(0x80290008u);
constexpr s32 InUse = static_cast<s32>(0x80290009u);
constexpr s32 WrongBuffer = static_cast<s32>(0x8029000Au);
constexpr s32 WrongScreen = static_cast<s32>(0x8029000Bu);
constexpr s32 WrongQueue = static_cast<s32>(0x8029000Cu);
constexpr s32 NoFreeSet = static_cast<s32>(0x8029000Fu);
constexpr s32 BufferTaken = static_cast<s32>(0x80290010u);
constexpr s32 TooManyFlips = static_cast<s32>(0x80290012u);

/// How the texels of a display buffer are stored (the console's numbers).
enum class Texels : u32 {
    Bgra8Srgb = 0x80000000,
    Rgba8Srgb = 0x80002200,
    Rgb10 = 0x88060000,
    Rgb10Srgb = 0x88000000,
    Rgb10Hdr = 0x88740000, ///< the HDR10 curve in the wide colour space
    Rgba16Float = 0xC1060000,
};

[[nodiscard]] constexpr std::string_view NameOf(Texels texels) {
    switch (texels) {
    case Texels::Bgra8Srgb: return "BGRA8 sRGB";
    case Texels::Rgba8Srgb: return "RGBA8 sRGB";
    case Texels::Rgb10: return "RGB10";
    case Texels::Rgb10Srgb: return "RGB10 sRGB";
    case Texels::Rgb10Hdr: return "RGB10 HDR10";
    case Texels::Rgba16Float: return "RGBA16 float";
    }
    return "unknown";
}
[[nodiscard]] constexpr bool ReadAsSrgb(Texels texels) { return texels == Texels::Bgra8Srgb || texels == Texels::Rgba8Srgb; }

/// What the game says about a set of display buffers.
struct BufferSettings {
    Texels texels;
    s32 order; ///< 0 in tiles, 1 in lines
    s32 shape; ///< always 0 (16:9)
    u32 width;
    u32 height;
    u32 pitch; ///< texels from one line to the next
    u32 option;
    u32 spare0;
    u64 spare1;
};
static_assert(sizeof(BufferSettings) == 0x28 && offsetof(BufferSettings, pitch) == 0x14);

[[nodiscard]] constexpr s32 Check(const BufferSettings& settings) {
    if (settings.spare0 != 0 || settings.spare1 != 0) {
        return WrongValue;
    }
    if (settings.shape != 0) {
        return WrongShape;
    }
    if (settings.width > settings.pitch) {
        return WrongPitch;
    }
    return settings.order == 0 || settings.order == 1 ? Ok : WrongOrder;
}

/// `count` buffers from number `first` on fit into the table.
[[nodiscard]] constexpr bool Fits(s32 first, s32 count) {
    return first >= 0 && count >= 0 && first <= static_cast<s32>(MaxBuffers) && count <= static_cast<s32>(MaxBuffers) - first;
}

/// What the game reads about its flips.
struct FlipState {
    u64 shown{};
    u64 shown_at_us{};
    u64 shown_at_clock{};
    s64 argument{-1}; ///< of the flip that is on screen
    u64 asked_at_clock{};
    u64 spare0{};
    s32 waiting_for_card{};
    s32 waiting{};
    s32 buffer{-1}; ///< on screen, -1 none
    u32 spare1{};
};
static_assert(sizeof(FlipState) == 0x40 && offsetof(FlipState, waiting) == 0x34);

/// What the game reads about the screen.
struct ScreenSize {
    s32 width;
    s32 height;
    s32 pane_width;
    s32 pane_height;
    u64 refresh_rate{3}; ///< the console's number for 59.94 Hz
    float inches{50};
    u16 flags{};
    u16 spare0{};
    u32 spare1[3]{};
};
static_assert(sizeof(ScreenSize) == 0x30 && offsetof(ScreenSize, inches) == 0x18);

constexpr u64 CanShowHdr = 0x80; ///< bit of what the screen can do

/// The output mode the game asks for.
struct OutputMode {
    u32 bytes;
    u8 encoding;
    u8 range;
    u8 colours; ///< OutputColours
    u8 depth;
    u64 refresh_rate;
    u64 resolution;
    u8 spare[8];
};
static_assert(sizeof(OutputMode) == 0x20 && offsetof(OutputMode, colours) == 6);
enum OutputColours : u8 { Hdr = 12, Any = 0xff };

constexpr u64 FlipEvent = 6; ///< the event number of "a flip was shown" in the game's event queue
/// What the event queue is told with a flip: the event's number and the flip's argument.
[[nodiscard]] constexpr u64 FlipNews(s64 argument) { return FlipEvent | (static_cast<u64>(argument) << 16); }

} // namespace Core::ScreenRules
