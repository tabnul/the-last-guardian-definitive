// SPDX-License-Identifier: GPL-2.0-or-later
// What the frame code and the graphics driver ask the screen: show a display buffer when the work before it has ended, or once more. The screen itself lives in
// arico/output/ and hands itself in here.
#pragma once

#include "base/types.h"

namespace Core::Device {

/// As it stands: no screen is open, so nothing can be shown
struct GameScreen {
    /// The answers the driver looks at (the numbers the game may compare with; the others are in arico/output/screen_rules.h)
    static constexpr s32 Ok = 0;
    static constexpr s32 WrongScreen = static_cast<s32>(0x8029000Bu);
    static constexpr s32 TooManyFlips = static_cast<s32>(0x80290012u);

    virtual ~GameScreen() = default;
    /// Shows `buffer` once the graphics work before it has ended (the flip at the end of a frame's work)
    [[nodiscard]] virtual s32 ShowAfterWork(s32 /*screen*/, u32 /*buffer*/, s64 /*argument*/) { return WrongScreen; }
    /// The word that is 1 while `buffer` waits for the screen or is on it
    [[nodiscard]] virtual u64 LabelAddress(u32 /*buffer*/) { return 0; }
    /// Shows a display buffer once more, between the game's flips and without telling the game; false when the screen is not open
    [[nodiscard]] virtual bool ShowAgain(s32 /*buffer*/) { return false; }
};

/// Set once before the game's threads run; null puts the "nothing" object back. The object must live as long as the game runs
void SetGameScreen(GameScreen* screen);

namespace Detail {
extern GameScreen* game_screen;
}
[[nodiscard]] inline GameScreen& Screen() { return *Detail::game_screen; }

} // namespace Core::Device
