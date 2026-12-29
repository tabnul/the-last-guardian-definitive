// SPDX-License-Identifier: GPL-2.0-or-later
// The dev keys (arico/diag/native_dev_keys.h) must not take the player's F8, F9, F12 and Print Screen by default.
#include <cassert>
#include <cstdio>
#include "arico/diag/native_dev_keys.h"

int main() {
    using Core::DevKeys::Enabled;
    // Arico Engine without the switch: the keys are the player's, as with the other renderer
    assert(!Enabled(true, nullptr));
    assert(!Enabled(true, ""));
    assert(!Enabled(true, "0"));
    // with the switch: the dev tools
    assert(Enabled(true, "1"));
    // the other renderer has no dev tools: the switch changes nothing
    assert(!Enabled(false, nullptr));
    assert(!Enabled(false, "1"));
    std::puts("dev keys: ok");
}
