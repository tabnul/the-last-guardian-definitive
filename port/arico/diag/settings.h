// SPDX-License-Identifier: GPL-2.0-or-later
// The start settings the renderer reads more than once: each comes from its TLG_* switch (arico/diag/switch_names.inc) and is read one time.
#pragma once

#include <algorithm>
#include <cstdlib>

#include "arico/diag/switch_reader.h"
#include "base/types.h"

u32 TlgDisplayRefreshHz(); // tlggpu.cpp: the game display's refresh rate, 60 when unknown
u32 TlgGameDisplay();      // window.cpp: SDL_DisplayID the game opens on (TLG_DISPLAY, else the main one)
bool TlgHdrStartup();      // tlggpu.cpp: the HDR setting this launch started with

namespace Core::Settings {

/// A yes/no switch: 1, y or t at the front means yes.
inline bool Flag(Diag::Name name, bool fallback) {
    const char* text = Diag::Raw(name);
    return text ? (text[0] == '1' || text[0] == 'y' || text[0] == 't') : fallback;
}
inline long Number(Diag::Name name, long fallback) {
    const char* text = Diag::Raw(name);
    return text ? std::strtol(text, nullptr, 10) : fallback;
}

/// Which graphics card to use; -1 = the best one.
inline s32 CardIndex() { static const auto value = s32(Number("TLG_GPU_ID", -1)); return value; }
inline u32 ScreenWidth() { static const auto value = u32(Number("TLG_INTERNAL_WIDTH", 1920)); return value; }
inline u32 ScreenHeight() { static const auto value = u32(Number("TLG_INTERNAL_HEIGHT", 1080)); return value; }

/// TLG_VBLANK_HZ=0 (uncapped presets): vblank runs at 480 Hz so a finished frame is shown within ~2 ms instead of waiting for the next
/// display-rate vblank (below the display rate frames alternated 10/20 ms at 100 Hz: judder), and FrameLimit() caps the rate at the display
/// refresh, at most 120 (above ~120 FPS movement timing breaks: running slows). The launcher's unlocked mode (experimental) sets 1000 Hz and
/// engine rate 1000: that is its limit. An explicit TLG_VBLANK_HZ is used as given; above the engine rate (240 Hz, the launcher's 30/60 FPS default) the
/// present thread limits to TLG_ENGINE_FPS (output/screen.cpp).
inline u32 VblankRate() {
    static const u32 value = [] {
        const long hz = Number("TLG_VBLANK_HZ", 60);
        return hz > 0 ? u32(hz) : 480u;
    }();
    return value;
}
/// Frames per second the present thread lets through; 0 = no limit. TLG_FPS_LIMIT overrides.
inline u32 FrameLimit() {
    static const u32 value = [] {
        const long limit = Number("TLG_FPS_LIMIT", -1);
        if (limit >= 0) return u32(limit);
        return Number("TLG_VBLANK_HZ", 60) > 0 ? 0u : std::min<u32>(TlgDisplayRefreshHz(), 120);
    }();
    return value;
}

inline bool HdrAllowed() { static const bool value = TlgHdrStartup(); return value; }
/// Shaders that read memory through an address: changes the translated shaders, so it is part of the shader store's id.
inline bool DirectMemoryAccess() { static const bool value = Flag("TLG_DIRECT_MEMORY_ACCESS", false); return value; }
/// The translator writes what it reads and makes to files.
inline bool DumpShaders() { static const bool value = Flag("TLG_DUMP_SHADERS", false); return value; }
inline bool VulkanMarkers() { static const bool value = Flag("TLG_VK_MARKERS", false); return value; }
inline bool VulkanValidation() { static const bool value = Flag("TLG_VK_VALIDATION", false); return value; }
inline bool VulkanValidationSync() { static const bool value = Flag("TLG_VK_VALIDATION_SYNC", false); return value; }

} // namespace Core::Settings
