// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/systems/simulation_rate.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>

#include "arico/binding/simulation_constants.h"
#include "arico/diag/switch_reader.h"
#include "arico/systems/native_game_time.h"

namespace Core::SimulationRate {

namespace {

struct Seen {
    std::atomic<bool> used{false};
    std::atomic<s64> last_line{0}; ///< seconds
};

void Note(Seen& seen, const char* name, u32 number, bool log, float step, u32 extra_runs, float factor) {
    if (!seen.used.exchange(true, std::memory_order_relaxed)) {
        std::printf("Frame counts: %s program %u corrected for the frame rate (first step %.5f s, factor %.3f)\n", name, number, step, factor);
    }
    if (!log) {
        return;
    }
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (s64 last = seen.last_line.load(std::memory_order_relaxed); now != last && seen.last_line.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        std::printf("Frame counts: %s program %u: step %.5f s, factor %.3f, extra runs %u\n", name, number, step, factor, extra_runs);
    }
}

} // namespace

float ForFeathers(u32 number, u64 constants, u64 bytes) {
    static std::array<Seen, 4> seen;
    static const bool log = Diag::Text("TLG_FUR_RATE_STEP", "") == "log";
    if (constants == 0 || bytes < sizeof(Binding::FeatherConstants) || number - 1 >= seen.size()) {
        return 1.0f;
    }
    const auto& block = *reinterpret_cast<const Binding::FeatherConstants*>(constants);
    const float factor = block.extra_runs != 0 ? 1.0f : NativeGameTime::RateFactor();
    Note(seen[number - 1], "feather", number, log, block.step, block.extra_runs, factor);
    return factor;
}

float ForGrass(u64 constants, u64 bytes) {
    static Seen seen;
    static const bool log = Diag::Text("TLG_GRASS_RATE_STEP", "") == "log";
    if (constants == 0 || bytes < sizeof(Binding::GrassConstants)) {
        return 1.0f;
    }
    const float factor = NativeGameTime::RateFactor();
    Note(seen, "grass", 1, log, reinterpret_cast<const Binding::GrassConstants*>(constants)->step, 0, factor);
    return factor;
}

} // namespace Core::SimulationRate
