// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine: switches, the hook on the game's graph run, the report. See engine.h.

#include "native/new_engine/engine.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_capture.h"
#include "native/native_debug_server.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/bodies.h"
#include "native/new_engine/node_walks.h"
#include "native/new_engine/plan.h"
#include "native/new_engine/positions.h"
#include "native/new_engine/scripts.h"
#include "native/new_engine/workers.h"

namespace Core::NewEngine {
namespace {
using namespace Core::NativeGuest;

u32 Number(const char* name, u32 otherwise) {
    const char* e = std::getenv(name);
    return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : otherwise;
}
Order OrderFrom(std::string_view text) {
    return text == "new" ? Order::New : text == "safe" ? Order::Safe : Order::Game;
}
std::atomic<Order> wanted_order{[] { const char* e = std::getenv("TLG_NE_ORDER"); return OrderFrom(e != nullptr ? e : ""); }()};
std::atomic<u32> wanted_parts{Number("TLG_NE_PARTS", UsualParts)}, parts{0}; ///< asked for; in force (taken over between two steps)
std::atomic<bool> in_step{false};
std::atomic<u32> body_helpers{330};
std::atomic<u64> c_game_runs{0};

/// 0x01e4a040 (job system): one run of the task graph, called by the app's frame update on the main thread
u64 PS4_SYSV_ABI RunGraph(u64 system, u64, u64, u64, u64, u64, u64, u64) {
    if (!On() || system != R<u64>(Global(JobPool)) || R<u32>(system + 0x104) != 0) { // (+ 0x104: the game's start-up phase runs every task on this thread first)
        c_game_runs.fetch_add(1, std::memory_order_relaxed);
        if (On() && system == R<u64>(Global(JobPool))) {
            Plan::HandOver(system);
        }
        return 0;
    }
    parts.store(wanted_parts.load(std::memory_order_relaxed), std::memory_order_release);
    Scripts::Switch(Has(Part::Scripts));
    in_step.store(true, std::memory_order_seq_cst);
    Plan::Begin(system);
    Workers::HelpUntil(system, Plan::Over);
    in_step.store(false, std::memory_order_seq_cst);
    Plan::End(system);
    return 1ull << 63;
}
/// Mid hook 0x01254248 in DelayPrepareTick: the characters' locks (+ 0x8c) are open now, their animation jobs may run
u64 PS4_SYSV_ABI LocksOpened(GuestHooks::MidContext*) {
    if (On()) {
        Workers::Told();
    }
    return 0;
}
} // namespace

bool Asked() {
    static const bool asked = Number("TLG_NEW_ENGINE", 0) != 0;
    return asked;
}

bool On() {
    static const bool on = [] {
        const bool asked = Asked();
        if (asked) {
            LOG_WARNING(Core, "NEW ENGINE: our scheduler and our plan run the game step (TLG_NEW_ENGINE=1; an experiment, expect mistakes)");
        }
        if (std::getenv("TLG_NEW_ENGINE") != nullptr) { // (also with 0: the page's picture command, to compare with the game's way)
            DebugServer::Register("/new_engine", "the new engine for the game step: report; ?order=game|safe|new, ?parts=bits (1 places, 4 slices, 8 main thread works, 32 bodies around the physics, 64 scripts), ?spin=us, ?step=1 (the tasks of the last step with their times), ?open=1 (every task with something open), ?check=1 (compare objects at rest; 2: ask the game for every animation answer as well), ?script_check=1 (compare every read of the scripts with the game's own), ?shot=path (the next picture)", [](const DebugServer::Params& p) {
                if (const auto it = p.find("order"); it != p.end()) {
                    wanted_order.store(OrderFrom(it->second));
                }
                if (const auto it = p.find("parts"); it != p.end()) {
                    wanted_parts.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 0)) & AllParts);
                }
                if (const auto it = p.find("body_helpers"); it != p.end()) {
                    body_helpers.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
                }
                if (const auto it = p.find("spin"); it != p.end()) {
                    Workers::SetSpin(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
                }
                if (const auto it = p.find("check"); it != p.end()) {
                    Positions::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("script_check"); it != p.end()) {
                    Scripts::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("shot"); it != p.end()) {
                    TlgCapture::RequestScreenshotTo(it->second); // (the next picture shown, for comparing)
                }
                return p.contains("open") ? Plan::OpenTasks() : p.contains("step") ? Plan::LastStep() : Report();
            });
        }
        return asked;
    }();
    return on;
}
bool Has(Part part) {
    return On() && (parts.load(std::memory_order_acquire) & static_cast<u32>(part)) != 0;
}
u32 BodyHelpers(u32 task) {
    const u32 three = body_helpers.load(std::memory_order_relaxed);
    return task == 0 ? three / 100 % 10 : task == 1 ? three / 10 % 10 : three % 10;
}
Order WantedOrder() {
    return wanted_order.load(std::memory_order_relaxed);
}
bool InStep() {
    return in_step.load(std::memory_order_acquire);
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "new_engine_graph") {
        return reinterpret_cast<u64>(&RunGraph);
    }
    if (const u64 h = Bodies::FindHandler(name); h != 0) {
        return h;
    }
    if (n == "new_engine_locks_opened") {
        return reinterpret_cast<u64>(&LocksOpened);
    }
    if (const u64 h = NodeWalks::FindHandler(name); h != 0) {
        return h;
    }
    if (const u64 h = Scripts::FindHandler(name); h != 0) {
        return h;
    }
    return Positions::FindHandler(name);
}
nlohmann::json Report() {
    nlohmann::json j;
    j["on"] = On();
    const Order o = WantedOrder();
    j["order"] = o == Order::Game ? "game" : o == Order::Safe ? "safe" : "new";
    j["parts"] = parts.load(), j["parts_wanted"] = wanted_parts.load(), j["runs_left_to_the_game"] = c_game_runs.load();
    j["plan"] = Plan::Report(), j["workers"] = Workers::Report(), j["positions"] = Positions::Report(), j["bodies"] = Bodies::Report(), j["scripts"] = Scripts::Report();
    return j;
}

} // namespace Core::NewEngine
