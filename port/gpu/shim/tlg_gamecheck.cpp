// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: the message when eboot.bin is not the game code of update 01.03 (probe.c require_game_code).
// Shown before the game window exists, so no launcher can start the game past it unseen. Also the
// question when the Arico Engine cannot run with this game (#179). The texts
// are menu texts of the language pack (TR, langpack.py menu-scan reads this file too).
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include <SDL3/SDL.h>

#include "tlg_lang.h"

#define TR(text) TlgLang::Tr(text)

namespace {
/// Percent-encodes a text for a web address.
std::string UrlText(std::string_view text) {
    static constexpr char Hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.') {
            out += static_cast<char>(c);
        } else {
            out += {'%', Hex[c >> 4], Hex[c & 15]};
        }
    }
    return out;
}

/// Hides the game window: a fullscreen one covers the message box (the player sees a black screen).
void SDLCALL HideGameWindows(void*) {
    int count = 0;
    if (SDL_Window** windows = SDL_GetWindows(&count)) {
        for (int i = 0; i < count; ++i) {
            SDL_SetWindowMouseGrab(windows[i], false);
            SDL_SetWindowRelativeMouseMode(windows[i], false);
            SDL_HideWindow(windows[i]);
        }
        SDL_free(windows);
    }
}
} // namespace

// #179: never switch the engine unseen, and lead the player to a report. True: start again with the
// Classic Engine; false: quit. The report button opens a filled-in issue form in the browser (the
// player sends it, or not) and asks again.
bool tlg_ask_classic_engine(const std::string& game) {
    // Steam's Game Mode (gamescope): a message box may not take the controller, and the player would be stuck. The notice in the
    // game tells it there (tlggpu_install_hooks).
    const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (std::getenv("GAMESCOPE_WAYLAND_DISPLAY") != nullptr || (desktop != nullptr && std::string_view{desktop} == "gamescope")) {
        std::printf("Arico Engine: Game Mode, no message box: the notice in the game tells it\n");
        return true;
    }
    const char* title = TR("The Arico Engine cannot start");
    const char* text = TR("The Arico Engine cannot run with this version of the game.\n\n"
                          "You can play with the Classic Engine this time. Your renderer setting stays "
                          "as it is. To always use the Classic Engine, choose it on the "
                          "launcher's Video page.\n\n"
                          "Please report this, so it can be fixed: the button below opens a form on GitHub.");
    // SDL cuts off texts wider than its fixed button (88 pixels): 16 letters at most (tests/test_arico_discs.py)
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, TR("Quit game")},
        {0, 2, TR("Report")},
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, TR("Classic Engine")},
    };
    const SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING, nullptr, title, text, 3, buttons, nullptr};
    const std::string url = "https://github.com/tabnul/the-last-guardian-definitive/issues/new?title=" +
                            UrlText("Arico Engine cannot run with " + game) + "&body=" +
                            UrlText("The Arico Engine cannot run with this game: its code does not match (no engine hooks installed).\n\n"
                                    "- Game: " + game + "\n\n"
                                    "Please attach the zip file with the log and the disc check: in the launcher, click "
                                    "\"Report a problem on GitHub\". The zip is then in the logs folder.\n");
    // The game window belongs to the thread that made it. Not waited for: a thread that does not answer must not hang the start.
    SDL_RunOnMainThread(HideGameWindows, nullptr, false);
    SDL_Delay(500);
    for (;;) {
        int button = 0;
        if (!SDL_ShowMessageBox(&box, &button)) {
            // no window possible: the notice in the game tells it (tlggpu_install_hooks)
            std::fprintf(stderr, "Arico Engine: no message box (%s)\n", SDL_GetError());
            return true;
        }
        if (button != 2) {
            return button == 1;
        }
        std::printf("Arico Engine: report form: %s\n", url.c_str());
        if (!SDL_OpenURL(url.c_str())) {
            std::fprintf(stderr, "Arico Engine: cannot open the browser (%s)\n", SDL_GetError());
        }
    }
}

extern "C" void tlg_wrong_game_code() {
    const char* title = TR("The game cannot start");
    const char* text = TR("This copy of The Last Guardian does not have update 01.03.\n\n"
                          "The port is made for the game code of update 01.03. With any other "
                          "version the frame rate settings and the port's fixes cannot work.\n\n"
                          "Install update 01.03 on top of the base game, in the same folder, "
                          "then start the game again.");
    std::fprintf(stderr, "%s\n", text);
    if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, text, nullptr)) {
        std::fprintf(stderr, "Game code: no message box (%s)\n", SDL_GetError());
    }
}
