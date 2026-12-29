// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: the message when eboot.bin is not the game code of update 01.03 (probe.c require_game_code).
// Shown before the game window exists, so no launcher can start the game past it unseen. Also the
// message when the Arico Engine cannot run with this game (#179). The texts
// are menu texts of the language pack (TR, langpack.py menu-scan reads this file too).
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include <SDL3/SDL.h>

#include "arico/diag/switch_reader.h"
#include "base/game.h"
#include "tlggpu.h"
#include "ui/tlg_lang.h"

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

// The last release that still has the Classic Engine, which runs a game the Arico Engine does not know.
#define LAST_CLASSIC_RELEASE "v0.99.3"

// #179: the engine cannot hook this game. Names the problem, points to the last release that can still run the game and leads the
// player to a report; tlggpu_engine_cannot_run then ends the game. The buttons open a page in the browser (the report is a filled-in issue form:
// the player sends it, or not) and the message comes back.
static void tlg_engine_cannot_run(const std::string& game) {
    // Steam's Game Mode (gamescope): a message box may not take the controller, and the player would be stuck. The log tells it.
    const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (std::getenv("GAMESCOPE_WAYLAND_DISPLAY") != nullptr || (desktop != nullptr && std::string_view{desktop} == "gamescope")) {
        std::printf("Arico Engine: Game Mode, no message box. The last release with the Classic Engine: " LAST_CLASSIC_RELEASE "\n");
        return;
    }
    const char* title = TR("The game cannot start");
    char text[1024];
    std::snprintf(text, sizeof(text),
                  TR("The Arico Engine cannot run with this version of the game.\n\n"
                     "Until this is fixed you can play with an older release: %s is the last one with the "
                     "Classic Engine.\n\n"
                     "Please report this, so it can be fixed: the Report button opens a form on GitHub."),
                  LAST_CLASSIC_RELEASE);
    // SDL cuts off texts wider than its fixed button (88 pixels): 16 letters at most (tests/test_arico_discs.py)
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, TR("Quit game")},
        {0, 1, TR("Older release")},
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 2, TR("Report")},
    };
    const SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING, nullptr, title, text, 3, buttons, nullptr};
    const std::string project = "https://github.com/tabnul/the-last-guardian-definitive";
    const std::string release = project + "/releases/tag/" LAST_CLASSIC_RELEASE "-release";
    const std::string report = project + "/issues/new?title=" + UrlText("Arico Engine cannot run with " + game) + "&body=" +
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
            std::fprintf(stderr, "Arico Engine: no message box (%s)\n%s\n", SDL_GetError(), text);
            return;
        }
        if (button != 1 && button != 2) {
            return;
        }
        const std::string& url = button == 1 ? release : report;
        std::printf("Arico Engine: opening %s\n", url.c_str());
        if (!SDL_OpenURL(url.c_str())) {
            std::fprintf(stderr, "Arico Engine: cannot open the browser (%s)\n", SDL_GetError());
        }
    }
}

extern "C" void tlggpu_engine_cannot_run() {
    // #179: without its hooks the engine gives up at start and asks for a restart, forever. Say so and end instead.
    std::printf("STOP: the Arico Engine cannot run with this game code\n");
    std::fflush(stdout);
    const char* restart = Core::Diag::Raw("TLG_RESTART_COMMAND");
    if (restart == nullptr || restart[0] == '\0') { // a run without a player (benchmark): no window that waits for a click
        std::_Exit(1);
    }
    tlg_engine_cannot_run(Base::game_serial);
    std::fflush(stdout);
    std::_Exit(0);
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
