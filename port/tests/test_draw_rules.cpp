// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/tracker/draw_rules.h"

#include <cassert>
#include <cstdio>

using namespace Core::Tracker;

int main() {
    // half a pixel to the right and a quarter down, in a viewport that counts upwards
    const auto shift = ClipShift({0.5f, 0.25f}, 100.f, -50.f);
    assert(shift[0] == 0.01f && shift[1] == -0.01f);
    assert((ClipShift({1.f, 1.f}, 0.f, 0.f) == std::array{0.f, 0.f}));

    Steps steps;
    u64 offset = 7;
    assert(!steps.Take(1, offset) && offset == 7); // no memory yet
    steps.Restart(3 * Steps::Step);
    assert(steps.Take(1, offset) && offset == 0);
    assert(steps.Take(Steps::Step + 1, offset) && offset == Steps::Step); // two steps
    assert(!steps.Take(1, offset));
    steps.Restart(Steps::Step);
    assert(steps.Take(Steps::Step, offset) && offset == 0);
    std::puts("draw rules: ok");
}
