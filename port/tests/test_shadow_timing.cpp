// SPDX-License-Identifier: GPL-2.0-or-later
// Shadow timing: which sun shadow maps may keep the picture of an earlier frame (arico/frame/shadow_timing.h).

#include <cassert>
#include <cstdio>

#include "arico/frame/shadow_timing.h"

using namespace Core::ShadowTiming;

namespace {

constexpr u32 Rates[4] = {1, 2, 3, 3};

// A map the level holds still is asked for in one frame only: it is drawn whatever that frame is.
void TestDrawnOnce() {
    for (u32 cascade = 2; cascade < 4; ++cascade) {
        for (u64 frame = 0; frame < 12; ++frame) {
            assert(!Keep(true, true, cascade, frame, Rates[cascade]));
            assert(!Keep(false, true, cascade, frame, Rates[cascade]));
        }
    }
}

// The other maps are drawn once in every `rate` frames and kept in between.
void TestRates() {
    for (u32 cascade = 0; cascade < 4; ++cascade) {
        u32 drawn = 0;
        for (u64 frame = 0; frame < 12; ++frame) {
            drawn += Keep(true, false, cascade, frame, Rates[cascade]) ? 0 : 1;
        }
        assert(drawn == 12 / Rates[cascade]);
    }
}

// A map without a picture of its own is always drawn.
void TestNothingToKeep() {
    for (u32 cascade = 0; cascade < 4; ++cascade) {
        for (u64 frame = 0; frame < 12; ++frame) {
            assert(!Keep(false, false, cascade, frame, Rates[cascade]));
        }
    }
}

} // namespace

int main() {
    TestDrawnOnce();
    TestRates();
    TestNothingToKeep();
    std::puts("shadow timing: ok");
}
