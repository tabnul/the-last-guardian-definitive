// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Core::Loader {
class SymbolsResolver;
}

/// The console's graphics driver as far as the game still calls it: the functions the game links, no others (a call to any other one stops the program with its name).
/// The game's draws and copies are taken at its own device functions; what arrives here is the end of a piece of work (submit, flip, compute queue kick), the wait for a
/// free display buffer, the event queue, and many small calls that only want their answer. Nothing is written into the game's command buffers.
namespace Core::GraphicsDriver {

void Register(Loader::SymbolsResolver* symbols);
/// `note` is called at every frame the game submits, on the submitting thread, before the frame is looked at. Set once before the game's threads run.
void AtEachFrame(void (*note)());

} // namespace Core::GraphicsDriver
