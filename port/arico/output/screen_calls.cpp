// SPDX-License-Identifier: GPL-2.0-or-later
// The functions of the console's screen library that the game links to: fourteen of them, each a thin door to output/screen.cpp.
#include <cstring>

#include "arico/device/native_frame_events.h"
#include "arico/output/native_vkb_aa.h"
#include "arico/output/screen.h"
#include "arico/output/vkb_presenter.h"
#include "base/check.h"
#include "base/game.h"
#include "base/log.h"
#include "core/libraries/libs.h"

namespace Core::Screen {
namespace {

s32 Checked(s32 screen, bool open = true) {
    return screen == TheScreen && (!open || IsOpen()) ? Ok : WrongScreen;
}

s32 PS4_SYSV_ABI OpenScreen(s32, s32 output, s32 number, const void*) {
    ASSERT_MSG(output == 0, "the game opens a screen output that does not exist: {}", output);
    return number == 0 ? Open() : WrongValue;
}
s32 PS4_SYSV_ABI CloseScreen(s32 screen) {
    if (Checked(screen, false) != Ok) {
        return WrongScreen;
    }
    Close();
    return Ok;
}
s32 PS4_SYSV_ABI GetSize(s32 screen, ScreenSize* out) {
    if (Checked(screen) != Ok) {
        return WrongScreen;
    }
    *out = Size();
    return Ok;
}

void PS4_SYSV_ABI FillSettings(BufferSettings* out, u32 texels, u32 order, u32 shape, u32 width, u32 height, u32 pitch) {
    *out = {.texels = static_cast<Texels>(texels), .order = static_cast<s32>(order), .shape = static_cast<s32>(shape), .width = width, .height = height,
            .pitch = pitch, .option = 0, .spare0 = 0, .spare1 = 0};
}
s32 PS4_SYSV_ABI RegisterBuffers(s32 screen, s32 first, const void* const* addresses, s32 count, const BufferSettings* settings) {
    if (!addresses || !settings) {
        return WrongAddress;
    }
    return Checked(screen) == Ok ? AddBuffers(first, addresses, count, *settings) : WrongScreen;
}
s32 PS4_SYSV_ABI UnregisterBuffers(s32 screen, s32 set) {
    return Checked(screen) == Ok ? RemoveBuffers(set) : WrongScreen;
}
s32 PS4_SYSV_ABI ChangeSettings(s32 screen, s32 set, const BufferSettings* settings) {
    if (!settings) {
        return WrongAddress;
    }
    return Checked(screen) == Ok ? ChangeBuffers(set, *settings) : WrongScreen;
}

s32 PS4_SYSV_ABI SetRate(s32 screen, s32 every) {
    if (Checked(screen, false) != Ok) {
        return WrongScreen;
    }
    SetFlipRate(every);
    return Ok;
}
s32 PS4_SYSV_ABI AddFlipEvent(s64 queue, s32 screen, void* user_data) {
    return Checked(screen, false) == Ok ? TellQueue(queue, user_data) : WrongScreen;
}
s32 PS4_SYSV_ABI SubmitFlip(s32 screen, s32 buffer, s32 mode, s64 argument) {
    if (Checked(screen, false) != Ok) {
        return WrongScreen;
    }
    if (mode != 1) {
        LOG_WARNING(Lib_VideoOut, "a flip in mode {}: shown at a refresh like the others", mode);
    }
    return Show(buffer, argument);
}
s32 PS4_SYSV_ABI GetFlips(s32 screen, FlipState* out) {
    if (!out) {
        return WrongAddress;
    }
    if (Checked(screen, false) != Ok) {
        return WrongScreen;
    }
    *out = Flips();
    return Ok;
}

s32 PS4_SYSV_ABI GetAbilities(s32, u64* out) {
    *out = VkbVulkan::g_presenter->IsHDRSupported() && Base::game_supports_hdr ? CanShowHdr : 0;
    return Ok;
}
void PS4_SYSV_ABI FillAnyMode(OutputMode* mode, u32 bytes) {
    std::memset(mode, 0xff, bytes);
    mode->bytes = bytes;
}
s32 PS4_SYSV_ABI SetMode(s32 screen, u32 spare, const OutputMode* mode, const void*, u32, u32) {
    if (Checked(screen, false) != Ok) {
        return WrongScreen;
    }
    if (spare != 0 || (mode->colours != OutputColours::Any && mode->colours != OutputColours::Hdr)) {
        return WrongValue;
    }
    const bool hdr = mode->colours == OutputColours::Hdr && Base::game_supports_hdr;
    SetHdr(hdr);
    Core::Vkb::Aa::NoteGameHdr(hdr); // issue 347: from now on the game draws its HDR output (its interface goes into the HDR frame), or not
    return Ok;
}

} // namespace

void Register(Loader::SymbolsResolver* symbols) {
    const auto add = [&](const char* id, auto* function) {
        symbols->AddSymbol(id, "libSceVideoOut", "libSceVideoOut", Loader::SymbolType::Function, reinterpret_cast<u64>(function));
    };
    add("Up36PTk687E", &OpenScreen);        // sceVideoOutOpen
    add("uquVH4-Du78", &CloseScreen);       // sceVideoOutClose
    add("6kPnj51T62Y", &GetSize);           // sceVideoOutGetResolutionStatus
    add("i6-sR91Wt-4", &FillSettings);      // sceVideoOutSetBufferAttribute
    add("w3BY+tAEiQY", &RegisterBuffers);   // sceVideoOutRegisterBuffers
    add("N5KDtkIjjJ4", &UnregisterBuffers); // sceVideoOutUnregisterBuffers
    add("IOdgHlCGU-k", &ChangeSettings);    // sceVideoOutSubmitChangeBufferAttribute
    add("CBiu4mCE1DA", &SetRate);           // sceVideoOutSetFlipRate
    add("HXzjK9yI30k", &AddFlipEvent);      // sceVideoOutAddFlipEvent
    add("U46NwOiJpys", &SubmitFlip);        // sceVideoOutSubmitFlip
    add("SbU3dwp80lQ", &GetFlips);          // sceVideoOutGetFlipStatus
    add("kGVLc3htQE8", &GetAbilities);      // sceVideoOutGetDeviceCapabilityInfo_
    add("pjkDsgxli6c", &FillAnyMode);       // sceVideoOutModeSetAny_
    add("N1bEoJ4SRw4", &SetMode);           // sceVideoOutConfigureOutputMode_
}

} // namespace Core::Screen
