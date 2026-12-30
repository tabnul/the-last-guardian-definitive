// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/output/screen_rules.h"

namespace Core::Loader {
class SymbolsResolver;
}
namespace Core::Device {
struct GameScreen;
}

/// The screen as the game sees it: its display buffers, the flips it asks for, and the thread that shows them at the right moment.
///
/// A flip is prepared on the thread that asks for it and waits in the presenter's queue (device/native_presenter.h). The screen thread runs once per screen refresh
/// (the vblank setting), takes a flip at a slot of the frame limit, hands the picture to the present thread and tells the game. The present thread does what can
/// block (acquire, draw, present), so a busy graphics card never delays the refresh the game's timing follows.
namespace Core::Screen {

using namespace ScreenRules;

/// Starts the threads. The screen has `width` x `height` pixels for the game.
void Start(u32 width, u32 height);
/// Gives the game the functions it links to (output/screen_calls.cpp).
void Register(Loader::SymbolsResolver* symbols);

// ---- what the game asks for (the answers are ScreenRules numbers) ------------------------------------------------------------------------
/// The handle, or an error when the screen is open already.
[[nodiscard]] s32 Open();
void Close();
[[nodiscard]] bool IsOpen();
[[nodiscard]] ScreenSize Size();
/// `count` display buffers at `addresses`, numbered from `first` on; the number of their set, or an error.
[[nodiscard]] s32 AddBuffers(s32 first, const void* const* addresses, s32 count, const BufferSettings& settings);
[[nodiscard]] s32 RemoveBuffers(s32 set);
[[nodiscard]] s32 ChangeBuffers(s32 set, const BufferSettings& settings);
/// Every `every` + 1st refresh may show a flip.
void SetFlipRate(s32 every);
/// The game's event queue `queue` is told about every flip that is shown.
[[nodiscard]] s32 TellQueue(s64 queue, void* user_data);
[[nodiscard]] FlipState Flips();
/// Shows display buffer `buffer` next (-1: a black picture).
[[nodiscard]] s32 Show(s32 buffer, s64 argument);
void SetHdr(bool hdr);

// ---- for the engine ----------------------------------------------------------------------------------------------------------------------
/// The screen as the graphics driver and the frame code see it (device/game_screen.h). RegisterRenderFeatures (app/tlggpu.cpp) hands it out.
[[nodiscard]] Device::GameScreen& ForEngine();

} // namespace Core::Screen
