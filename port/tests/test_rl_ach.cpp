// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: the RecompLauncher achievements link (tlg_rl_ach.cpp) against a stand-in launcher:
//   python tests/rl_ach_fake_launcher.py <this exe>
// The stand-in sets RL_SESSION, puts restored trophy 1000 in the store first (an earlier unlock) and
// checks the lines: hello, 1000 earlier, then 1001 as a new unlock, and that "quiet" arrived.
#include <chrono>
#include <cstdio>
#include <thread>

#include "tlg_rl_ach.h"
#include "tlg_trophy.h"

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: rl-ach-test <trophies.txt>\n");
        return 2;
    }
    TlgTrophy::Setup({}, {}, argv[1], 1);
    TlgRlAch::Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const bool fresh = TlgTrophy::Unlock(TlgTrophy::Nekojarashi);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    std::printf("unlock=%d quiet=%d\n", fresh ? 1 : 0, TlgRlAch::Quiet() ? 1 : 0);
    std::fflush(stdout);
    return 0;
}
