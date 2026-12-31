// SPDX-License-Identifier: GPL-2.0-or-later
// See waits.h.

#include "arico/systems/new_engine/waits.h"

#include <nlohmann/json.hpp>

namespace Core::NewEngine::Waits {

void Switch(bool wanted) {
    if (on.load(std::memory_order_relaxed) != wanted) {
        on.store(wanted, std::memory_order_relaxed);
    }
}
void SetFirst(u32 ns) {
    first_ns.store(std::clamp(ns, 100u, 100'000u));
}
nlohmann::json Report() {
    return {{"on", on.load()}, {"first_ns", first_ns.load()}, {"lock_sleeps", retries.load()}, {"shortened", shortened.load()},
            {"ms_saved_at_most", saved_ns.load() / 1'000'000}};
}

} // namespace Core::NewEngine::Waits
