// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine: switches, the hook on the game's graph run, the report. See engine.h.

#include "arico/diag/switch_reader.h"
#include "arico/systems/new_engine/engine.h"
#include "platform/settings/engine_preset.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/output/native_capture.h"
#include "arico/diag/native_debug_server.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/frame/native_scene_draw.h"
#include "arico/systems/new_engine/ai_work.h"
#include "arico/systems/new_engine/after_physics.h"
#include "arico/systems/new_engine/anim_work.h"
#include "arico/systems/new_engine/waits.h"
#include "arico/systems/new_engine/late_tasks.h"
#include "arico/systems/new_engine/bodies.h"
#include "arico/systems/new_engine/materials.h"
#include "arico/systems/new_engine/node_walks.h"
#include "arico/systems/new_engine/plan.h"
#include "arico/systems/new_engine/positions.h"
#include "arico/systems/new_engine/script_machine.h"
#include "arico/systems/new_engine/scripts.h"
#include "arico/systems/new_engine/trico_modules.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NewEngine {
namespace {
using namespace Core::NativeGuest;

u32 Number(Diag::Name name, u32 otherwise) {
    const char* e = Diag::Raw(name);
    return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : otherwise;
}
std::atomic<u32> wanted_parts{Number("TLG_NE_PARTS", UsualParts)}, parts{0}; ///< asked for; in force (taken over between two steps)
std::atomic<bool> in_step{false};
std::atomic<u32> body_helpers{330};
std::atomic<u64> c_game_runs{0};

u64 StepNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// 0x01e4a040 (job system): one run of the task graph, called by the app's frame update on the main thread
/// The last steps' lengths, us, the same clock and the same place for the game's way and ours (one writer: the main thread)
std::array<std::atomic<u32>, 512> lengths{};
std::atomic<u32> lengths_at{0};
void NoteLength(u64 from) {
    lengths[lengths_at.fetch_add(1, std::memory_order_relaxed) % lengths.size()].store(static_cast<u32>((StepNs() - from) / 1000), std::memory_order_relaxed);
}
nlohmann::json LengthsReport(bool fresh) {
    std::vector<u32> v;
    for (std::atomic<u32>& l : lengths) {
        if (const u32 us = fresh ? l.exchange(0) : l.load(); us != 0) {
            v.push_back(us);
        }
    }
    std::sort(v.begin(), v.end());
    const auto at = [&](double p) { return v.empty() ? 0u : v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))]; };
    return {{"steps", v.size()}, {"middle_us", at(.5)}, {"fastest_tenth_us", at(.1)}, {"slowest_tenth_us", at(.9)}, {"new_engine", On()}, {"parts", parts.load()}};
}
u64 PS4_SYSV_ABI RunGraph(u64 system, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64) {
    if (!On() && TimesSteps() && system == R<u64>(Global(Binding::At::JobSystem)) && R<u32>(system + 0x104) == 0) { // the game's own run, timed
        static const u64 original = GuestHooks::OriginalEntry("GraphRunNew");
        const u64 from = StepNs();
        const u64 result = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(original)(system, a1, a2, a3, a4, a5, a6);
        NoteLength(from);
        return (1ull << 63) | result;
    }
    if (!On() || system != R<u64>(Global(Binding::At::JobSystem)) || R<u32>(system + 0x104) != 0) { // (+ 0x104: the game's start-up phase runs every task on this thread first)
        c_game_runs.fetch_add(1, std::memory_order_relaxed);
        if (On() && system == R<u64>(Global(Binding::At::JobSystem))) {
            Plan::HandOver(system);
        }
        return 0;
    }
    parts.store(wanted_parts.load(std::memory_order_relaxed), std::memory_order_release);
    Scripts::Switch(Has(Part::Scripts));
    Machine::Switch(Has(Part::Machine));
    AiWork::Switch(Has(Part::Ai));
    AnimWork::Switch(Has(Part::Anim));
    Waits::Switch(Has(Part::Waits));
    Modules::Switch(Has(Part::Modules));
    Late::Switch(Has(Part::Late));
    AfterPhysics::Switch(Has(Part::AfterPhysics));
    const u64 from = StepNs();
    in_step.store(true, std::memory_order_seq_cst);
    Plan::Begin(system);
    Workers::HelpUntil(system, Plan::Over);
    in_step.store(false, std::memory_order_seq_cst);
    Plan::End(system);
    NoteLength(from);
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

bool TimesSteps() {
    static const bool on = Number("TLG_NE_STEP_TIME", 0) != 0;
    return on;
}
Piece::Piece(const char* what_, u64 object_, u32 stage_, u32 flags_) : what{what_}, object{object_}, from{TimesSteps() ? Plan::PieceNow() : 0}, stage{stage_}, flags{flags_} {}
Piece::~Piece() {
    if (from != 0) {
        Plan::NotePiece(what, object, stage, flags, from);
    }
}
bool Asked() {
    return EnginePreset::NewEngine();
}

bool On() {
    static const bool on = [] {
        const bool asked = Asked();
        if (asked) {
            LOG_INFO(Core, "our scheduler and our plan run the game step");
        } else if (!EnginePreset::ProcessorFits()) {
            LOG_INFO(Core, "the new engine needs a processor with AVX2 and BMI1: the game's own order runs");
        }
        { // (also when it is off: the page's picture command, to compare with the game's way)
            DebugServer::Register("/new_engine", "the new engine for the game step: report; ?parts=bits (1 places, 4 slices, 32 bodies around the physics, 64 scripts, 128 the draw batches of SceneDraw), ?spin=us, ?main_spin=us (the main thread's seat alone), ?lengths=1 (how long the last 512 steps took; 0: and forget them), ?scene=1 (the counts of SceneDraw), ?step=1 (the tasks of the last step with their times), ?open=1 (every task with something open), ?check=1 (compare objects at rest; 2: ask the game for every animation answer as well), ?scene_check=1 (make the draw batches both ways and compare them), ?script_check=1 (compare every read of the scripts with the game's own), ?machine_count=1 (part 1048576: count the scripts' commands), ?machine_check=1 (every command of our loop, then the game's on the same input), ?shot=path (the next picture)", [](const DebugServer::Params& p) {
                if (const auto it = p.find("parts"); it != p.end()) {
                    wanted_parts.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 0)) & AllParts);
                }
                if (const auto it = p.find("body_helpers"); it != p.end()) {
                    body_helpers.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
                }
                if (const auto it = p.find("spin"); it != p.end()) {
                    Workers::SetSpin(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
                }
                if (const auto it = p.find("rounds"); it != p.end()) {
                    Bodies::SetRounds(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 0)));
                }
                if (const auto it = p.find("gc_rest_kb"); it != p.end()) {
                    AiWork::SetGcRest(std::atoi(it->second.c_str()));
                }
                if (p.contains("bodies")) {
                    return Bodies::Places();
                }
                if (const auto it = p.find("main_spin"); it != p.end()) {
                    Workers::SetMainSpin(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
                }
                if (const auto it = p.find("check"); it != p.end()) {
                    Positions::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("scene_check"); it != p.end()) {
                    NativeSceneDraw::SetBatchCheck(it->second == "1");
                }
                if (const auto it = p.find("script_check"); it != p.end()) {
                    Scripts::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("machine_count"); it != p.end()) {
                    Machine::SetCount(it->second == "1");
                }
                if (const auto it = p.find("machine_check"); it != p.end()) {
                    Machine::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("ai_check"); it != p.end()) {
                    AiWork::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("ai_work"); it != p.end()) {
                    AiWork::SetWork(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
                }
                if (const auto it = p.find("retry_first_ns"); it != p.end()) {
                    Waits::SetFirst(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
                }
                if (const auto it = p.find("anim_work"); it != p.end()) {
                    AnimWork::SetBits(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 0)));
                }
                if (const auto it = p.find("anim_check"); it != p.end()) {
                    AnimWork::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("modules"); it != p.end()) {
                    Modules::SetBits(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 0)));
                }
                if (const auto it = p.find("modules_check"); it != p.end()) {
                    Modules::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("late"); it != p.end()) {
                    Late::SetBits(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 0)));
                }
                if (const auto it = p.find("late_check"); it != p.end()) {
                    Late::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("after"); it != p.end()) {
                    AfterPhysics::SetBits(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 0)));
                }
                if (const auto it = p.find("after_check"); it != p.end()) {
                    AfterPhysics::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("material_check"); it != p.end()) {
                    Materials::SetCheck(it->second == "1");
                }
                if (const auto it = p.find("shot"); it != p.end()) {
                    TlgCapture::RequestScreenshotTo(it->second); // (the next picture shown, for comparing)
                }
                if (const auto it = p.find("lengths"); it != p.end()) {
                    return LengthsReport(it->second == "0");
                }
                if (p.contains("scene")) {
                    return NativeSceneDraw::Report();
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
    if (const u64 h = Machine::FindHandler(name); h != 0) {
        return h;
    }
    if (const u64 h = AiWork::FindHandler(name); h != 0) {
        return h;
    }
    if (const u64 h = AnimWork::FindHandler(name); h != 0) {
        return h;
    }
    if (const u64 h = Modules::FindHandler(name); h != 0) {
        return h;
    }
    if (const u64 h = Late::FindHandler(name); h != 0) {
        return h;
    }
    if (const u64 h = AfterPhysics::FindHandler(name); h != 0) {
        return h;
    }
    return Positions::FindHandler(name);
}
nlohmann::json Report() {
    nlohmann::json j;
    j["on"] = On();
    j["parts"] = parts.load(), j["parts_wanted"] = wanted_parts.load(), j["runs_left_to_the_game"] = c_game_runs.load();
    j["plan"] = Plan::Report(), j["workers"] = Workers::Report(), j["positions"] = Positions::Report(), j["bodies"] = Bodies::Report(), j["scripts"] = Scripts::Report(), j["machine"] = Machine::Report();
    j["waits"] = Waits::Report();
    j["ai"] = AiWork::Report();
    j["animation"] = AnimWork::Report();
    j["materials"] = Materials::Report();
    j["modules"] = Modules::Report();
    j["late"] = Late::Report();
    j["after_physics"] = AfterPhysics::Report();
    return j;
}

} // namespace Core::NewEngine
