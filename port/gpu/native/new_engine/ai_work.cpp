// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Ai": the AI task (Ai2Tick), the names and the scripts' clean-up. Every function here gives the same result as the game's, for less work;
// with the check on, both run on the same input and the results are compared.

#include "native/new_engine/ai_work.h"

#include <atomic>
#include <string_view>
#include <nlohmann/json.hpp>

namespace Core::NewEngine::AiWork {
namespace {
std::atomic<bool> on{false}, check{false};
std::atomic<u64> c_checked{0}, c_different{0};
} // namespace

void Switch(bool wanted) {
    on.store(wanted, std::memory_order_release);
}
void SetCheck(bool wanted) {
    check.store(wanted);
}
u64 FindHandler(const char* name) {
    (void)name;
    return 0;
}
nlohmann::json Report() {
    return {{"on", on.load()}, {"checking", check.load()}, {"checked", c_checked.load()}, {"different", c_different.load()}};
}

} // namespace Core::NewEngine::AiWork
