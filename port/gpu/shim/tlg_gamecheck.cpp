// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: the message when eboot.bin is not the game code of update 01.03 (probe.c require_game_code).
// Shown before the game window exists, so no launcher can start the game past it unseen. The texts
// are menu texts of the language pack (TR, langpack.py menu-scan reads this file too).
#include <cstdio>

#include <SDL3/SDL.h>

#include "tlg_lang.h"

#define TR(text) TlgLang::Tr(text)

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
