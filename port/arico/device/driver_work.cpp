// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/driver_work.h"

#include <map>
#include <mutex>
#include <string_view>
#include <tuple>
#include <utility>

namespace Core::Device::DriverWork {
namespace {

constinit thread_local Promise* t_promise = nullptr;

std::mutex mutex;
Counts counts;
std::map<std::tuple<std::string_view, u64, bool>, u64> places;
Reporter reporter = nullptr;

bool IsPowerOfTen(u64 value) {
    while (value % 10 == 0) {
        value /= 10;
    }
    return value == 1;
}

/// The call itself is in `counts.calls` already.
void Close(const Call& call, bool lost) {
    Reporter tell = nullptr;
    u64 calls = 0;
    {
        const std::scoped_lock lock{mutex};
        ++(lost ? counts.lost : counts.done_by_us);
        calls = ++places[{call.kind, call.place, lost}];
        tell = reporter;
    }
    if (tell != nullptr && IsPowerOfTen(calls)) {
        tell(call, lost, calls);
    }
}

} // namespace

Promise::Promise() : outer{std::exchange(t_promise, this)} {}

Promise::~Promise() {
    t_promise = outer;
    Settle(held, false);
}

Held Promise::Take() {
    return std::exchange(held, {});
}

void Note(const char* kind, u64 place) {
    {
        const std::scoped_lock lock{mutex};
        ++counts.calls;
    }
    if (t_promise != nullptr && t_promise->held.count < Held::Most) {
        Held& held = t_promise->held;
        held.calls[held.count++] = {kind, place};
        return;
    }
    Close({kind, place}, true);
}

void Settle(const Held& held, bool done) {
    for (u32 i = 0; i < held.count; ++i) {
        Close(held.calls[i], !done);
    }
}

Counts Total() {
    const std::scoped_lock lock{mutex};
    return counts;
}

void ReportTo(Reporter to) {
    const std::scoped_lock lock{mutex};
    reporter = to;
}

} // namespace Core::Device::DriverWork
