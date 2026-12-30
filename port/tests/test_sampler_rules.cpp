// SPDX-License-Identifier: GPL-2.0-or-later
// How the game's sampler numbers read (arico/tracker/sampler_rules.h)
#include <cassert>
#include <cstdio>

#include "arico/tracker/sampler_rules.h"

using namespace Core::Tracker;

int main() {
    assert(!FilterOf(0).MinLinear() && FilterOf(0).magnify == Filter::Point && !FilterOf(0).mip_linear);
    assert(FilterOf(2).magnify == Filter::Linear && !FilterOf(2).MinLinear()); // only when it magnifies
    assert(FilterOf(5).magnify == Filter::Point && FilterOf(5).MinLinear() && FilterOf(5).mip_linear);
    assert(FilterOf(7).MinLinear() && FilterOf(7).mip_linear);
    assert(FilterOf(8).magnify == Filter::Anisotropic && FilterOf(8).MinLinear());
    for (u32 i = 0; i < 9; ++i) { // the comparison filters are the same nine
        assert(FilterOf(i).magnify == FilterOf(i + 9).magnify && FilterOf(i).minify == FilterOf(i + 9).minify && FilterOf(i).mip_linear == FilterOf(i + 9).mip_linear);
    }
    assert(AnisotropyLevel(0) == 1 && AnisotropyLevel(2) == 2 && AnisotropyLevel(3) == 4 && AnisotropyLevel(7) == 8 && AnisotropyLevel(9) == 16);
    // no two uses of a sampler share a number, and values past the range stay inside it
    assert(SamplerKey(5, false, 0, 0) != SamplerKey(5, true, 0, 0) && SamplerKey(5, false, -4, 0) != SamplerKey(5, false, 0, 0));
    assert(SamplerKey(5, false, 0, 16) != SamplerKey(5, false, 0, 0) && SamplerKey(5, true, 31, 31) != SamplerKey(6, false, -32, 0));
    assert(SamplerKey(5, false, 100, 99) == SamplerKey(5, false, 31, 31));
    std::puts("sampler-rules-test: ok");
}
