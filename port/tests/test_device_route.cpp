// SPDX-License-Identifier: GPL-2.0-or-later
// How a hook makes a device call (arico/device/device.h): the call runs once, only "done" counts as taken, and every outcome is counted.
#include "arico/device/device.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace Core::Device;

int main() {
    int calls = 0;
    const auto run = [&](Result answer) {
        calls = 0;
        const bool taken = Route(Call::ClearColor, [&] { return ++calls, answer; });
        assert(calls == 1);
        return taken;
    };
    assert(run(Result::Done));
    assert(!run(Result::Failed) && !run(Result::Nothing) && !run(Result::NotBuilt) && !run(Result::NotBuilt));
    const CallCounts c = Counts(Call::ClearColor);
    assert(std::strcmp(c.name, "ClearColor") == 0 && c.done == 1 && c.failed == 1 && c.not_built == 2 && c.nothing == 1);
    assert(std::strcmp(Counts(Call::Present).name, "Present") == 0 && Counts(Call::Present).done == 0);
    std::puts("device route: ok");
    return 0;
}
