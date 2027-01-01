// SPDX-License-Identifier: GPL-2.0-or-later
// See waits.h.

#include "arico/systems/new_engine/waits.h"

#include <algorithm>
#include <array>

#include <nlohmann/json.hpp>

#include "arico/binding/native_guest.h"
#include "arico/binding/short_sleeps.h"
#include "platform/core/libraries/kernel/lock_retry.h"

namespace Core::NewEngine::Waits {

namespace LockRetry = Libraries::Kernel::LockRetry;

void Switch(bool wanted) {
    if (LockRetry::on.load(std::memory_order_relaxed) == wanted) {
        return;
    }
    static const auto without_a_lock = [] {
        auto places = Binding::At::AfterSleepsWithoutALock;
        std::ranges::transform(places, places.begin(), NativeGuest::Global);
        return places;
    }();
    if (LockRetry::other_waits.empty()) {
        LockRetry::other_waits = without_a_lock;
    }
    LockRetry::on.store(wanted, std::memory_order_release);
}
void SetFirst(u32 ns) {
    LockRetry::first_ns.store(std::clamp(ns, 100u, 100'000u));
}
nlohmann::json Report() {
    return {{"on", LockRetry::on.load()}, {"first_ns", LockRetry::first_ns.load()}, {"lock_sleeps", LockRetry::lock_sleeps.load()}, {"shortened", LockRetry::shortened.load()},
            {"other_sleeps", LockRetry::other_sleeps.load()}, {"ms_saved_at_most", LockRetry::saved_ns.load() / 1'000'000}};
}

} // namespace Core::NewEngine::Waits
