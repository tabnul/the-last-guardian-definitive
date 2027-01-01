// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/work_counters.h"

#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "base/log.h"

namespace Core::NativeDraw {

namespace Vkb {
Core::Trims::Tally draws{0}, inline_draws{0}, dispatches{0}, indirect_dispatches{0};
} // namespace Vkb

LiveCounters& Live() {
    static LiveCounters counters;
    return counters;
}

std::pair<u64, u64> DrawAndDispatchCounts() {
    return {Vkb::draws.load(std::memory_order_relaxed) + Vkb::inline_draws.load(std::memory_order_relaxed),
            Vkb::dispatches.load(std::memory_order_relaxed) + Vkb::indirect_dispatches.load(std::memory_order_relaxed)};
}

u64 EmptyCall() {
    Live().empty_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 NothingToDo(const char* call, u64 ret) {
    static std::atomic<u32> told{0};
    Live().calls_with_nothing_to_do.fetch_add(1, std::memory_order_relaxed);
    if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render_Vulkan, "{} from {:#x} cannot be done: an object or an address it needs is missing", call, Binding::GameAddressOf(ret));
    }
    return 1;
}

} // namespace Core::NativeDraw

namespace Core::Vkb {

std::array<std::atomic<u64>, static_cast<size_t>(EngineCall::Count)> engine_calls_skipped{};
void NoteEngineCallSkipped(EngineCall call) {
    engine_calls_skipped[static_cast<size_t>(call)].fetch_add(1, std::memory_order_relaxed);
}
nlohmann::json EngineCallsSkipped() {
    static constexpr const char* names[] = {"clear_rtv", "clear_dsv", "copy_texture", "target_eliminate", "clear_quad", "htile_clear", "fast_clear_eliminate"};
    nlohmann::json j = nlohmann::json::object();
    for (size_t i = 0; i < engine_calls_skipped.size(); ++i) {
        j[names[i]] = engine_calls_skipped[i].load(std::memory_order_relaxed);
    }
    return j;
}

} // namespace Core::Vkb
