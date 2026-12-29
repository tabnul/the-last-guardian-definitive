// SPDX-License-Identifier: GPL-2.0-or-later
// The items of the performance overlay as bits: tlg.ini keeps them, the in-game menu ticks them and the overlay draws them.
#pragma once

namespace TlgPerfStats {

/// Overlay items (TlgSettings::Values::overlay_items).
enum Item : unsigned {
    Fps = 1u << 0,
    FrameTime = 1u << 1,
    Upscaler = 1u << 2,
    Gpu = 1u << 3,
    Cpu = 1u << 4,
    Ram = 1u << 5,
    Vram = 1u << 6,
    Low1 = 1u << 7, ///< 1% low: the frame rate of the slowest 1% of the frames in the last 10 s
    AllItems = (1u << 8) - 1,
};
// tlg: the game renders natively (no upscaler), so the defaults show GPU load and VRAM instead.
inline constexpr unsigned DefaultItems = Fps | Low1 | FrameTime | Gpu | Vram;
/// The overlay's order of the items (the menu's checkboxes and the text)
inline constexpr unsigned ItemOrder[] = {Fps, Low1, FrameTime, Upscaler, Gpu, Cpu, Ram, Vram};

} // namespace TlgPerfStats
