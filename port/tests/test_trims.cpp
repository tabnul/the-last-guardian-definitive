// SPDX-License-Identifier: GPL-2.0-or-later
// trims.h without the game: nothing gets lost when many threads count while the switch changes; the lock wait lets one thread in at a time and never hangs. With "times": what a count
// and a lock wait cost with the savings off and on.
// clang++ -std=c++23 -O2 -I. -Iplatform tests/test_trims.cpp -o test_trims && ./test_trims [times]   (Linux: add -fsanitize=thread)
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include "arico/diag/trims.h"
using namespace Core::Trims;
namespace {
Tally counts[4];
template <class F>
double Run(unsigned threads, F f) { // seconds
    std::vector<std::thread> t;
    std::atomic<bool> go{false};
    for (unsigned i = 0; i < threads; ++i) {
        t.emplace_back([&, i] { while (!go.load()) { std::this_thread::yield(); } f(i); });
    }
    const auto t0 = std::chrono::steady_clock::now();
    go = true;
    for (auto& x : t) { x.join(); }
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}
void Lock(std::atomic<std::uint32_t>& w) {
    LockWait wait{Place::Scripts};
    for (std::uint32_t e = 0; !w.compare_exchange_strong(e, 1); e = 0) { wait.Step(); }
}
} // namespace
int main(int argc, char** argv) {
    int bad = 0;
    const auto check = [&bad](bool ok, const char* what) { std::printf("%s: %s\n", ok ? "ok" : "WRONG", what); bad += ok ? 0 : 1; };
    // (first: the 100 threads below use up the rows)
    if (argc > 1 && std::strcmp(argv[1], "times") == 0) {
        for (const unsigned threads : {1u, 4u, 8u}) {
            for (const std::uint32_t mode : {0u, std::uint32_t{All}}) {
                bits.store(mode);
                const double s = Run(threads, [](unsigned) { for (int n = 0; n < 3000000; ++n) { counts[n % 4].fetch_add(1); } });
                std::printf("count, %u threads, %s: %.1f ns each\n", threads, mode == 0 ? "one place" : "own rows ", 1e9 * s / 3e6);
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 200; ++i) { std::this_thread::sleep_for(std::chrono::microseconds(100)); }
        std::printf("a sleep of 100 us lasts %.0f us here\n", 1e6 * std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / 200);
    }
    std::uint64_t want = counts[0].load() + counts[1].load() + counts[2].load() + counts[3].load();
    for (int round = 0; round < 10; ++round) { // 100 threads in all: more than there are rows
        std::atomic<bool> stop{false};
        std::thread flip([&] { for (unsigned n = 0; !stop.load(); ++n) { bits.store(n % 2 != 0 ? std::uint32_t{All} : 0u); std::this_thread::yield(); } });
        Run(10, [](unsigned i) { for (int n = 0; n < 200000; ++n) { counts[(i + static_cast<unsigned>(n)) % 4].fetch_add(1 + static_cast<unsigned>(n) % 3); } });
        stop = true, flip.join();
        for (int n = 0; n < 200000; ++n) { want += 10ull * (1 + static_cast<unsigned>(n) % 3); }
    }
    check(counts[0].load() + counts[1].load() + counts[2].load() + counts[3].load() == want, "no count lost: 100 threads, the switch changing");
    for (const std::uint32_t mode : {0u, std::uint32_t{All}}) {
        bits.store(mode);
        std::atomic<std::uint32_t> word{0};
        std::uint64_t plain = 0;
        std::atomic<int> inside{0};
        std::atomic<bool> two{false};
        const int each = mode == 0 ? 300 : 20000;
        const double s = Run(8, [&](unsigned) { for (int n = 0; n < each; ++n) { Lock(word); if (inside.fetch_add(1) != 0) { two = true; } ++plain; inside.fetch_sub(1); word.store(0); } });
        check(plain == 8ull * each && !two, mode == 0 ? "lock wait with sleeps: one at a time, none lost" : "lock wait with pauses: one at a time, none lost");
        if (argc > 1) { std::printf("   %.0f ns a lock (8 threads after the same one)\n", 1e9 * s / (8.0 * each)); }
    }
    return bad;
}
