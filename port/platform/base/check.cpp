// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <cstdlib>

#include "base/check.h"

namespace Base {

void Stop(int code) {
    std::fflush(stdout);
    std::fprintf(stderr, "STOP: GPU library assertion failed, exit code %d (%s; see GPU log above)\n", code,
                 code == StopOutOfMemory ? "out of memory" : code == StopCardLost ? "GPU device lost" : "graphics check");
    std::_Exit(code); // no exit handlers: another thread may hold what they need
}

} // namespace Base
