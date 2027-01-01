// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/device.h"

#include <atomic>

#include "arico/diag/trims.h"

namespace Core::Device {

namespace {
struct alignas(64) Counter { // a cache line each: draws are counted from several threads
    Core::Trims::Tally done{0}; ///< (each thread counts for itself)
    std::atomic<u64> failed{0}, not_built{0}, nothing{0};
};
Counter counters[static_cast<u32>(Call::Count_)];

constexpr const char* Names[] = {
#define X(name) #name,
    TLG_DEVICE_CALLS(X)
#undef X
};
static_assert(sizeof(Names) / sizeof(Names[0]) == static_cast<u32>(Call::Count_));
} // namespace

CallCounts Counts(Call call) {
    const Counter& c = counters[static_cast<u32>(call)];
    return {Names[static_cast<u32>(call)], c.done.load(std::memory_order_relaxed), c.failed.load(std::memory_order_relaxed), c.not_built.load(std::memory_order_relaxed),
            c.nothing.load(std::memory_order_relaxed)};
}

void Note(Call call, Result result) noexcept {
    Counter& c = counters[static_cast<u32>(call)];
    if (result == Result::Done) {
        c.done.fetch_add(1);
        return;
    }
    (result == Result::Failed ? c.failed : result == Result::Nothing ? c.nothing : c.not_built).fetch_add(1, std::memory_order_relaxed);
}

} // namespace Core::Device
