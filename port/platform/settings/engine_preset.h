// SPDX-License-Identifier: GPL-2.0-or-later
// The engine preset: which kind of machine the engine's own settings are for. A card of its own wants more side by side and threads that stay awake; graphics inside the
// processor share its power and its memory: less work in total, threads that sleep. Never what the picture looks like, never the order of the game's work.
// The player may choose the other one: launcher "Engine mode", tlg.ini engine_preset = auto (default: by the card in use) | dedicated | integrated, or TLG_ENGINE_PRESET; from the next start.
// A single switch set by hand always wins over the preset. In force: /engine_preset, and a line in the log.
//
// What differs:                                                                                                dedicated            integrated
//   scans of the depth passes side by side (TLG_TRIMS bit 8, trims.h): needs spare processor power               on                   off
//   the physics question on a queue of its own (TLG_VKB_QUESTION_WAYS): needs a second queue that runs beside    on                   off
//   a thread looks for its answer and passes open runs (same): the answer is there sooner, costs a thread        12 threads and more  off
//   Havok's threads stay awake between the parts of a step (AwakeWaits, native_test_delay.cpp): costs power      12 threads and more  off
//   the game's workers sleep while all that is left waits for others (TLG_JOB_BLOCKED_SLEEP): saves power,       off                  on
//     and Trico's questions then keep their order (TLG_SR2_EDGE). Not with the new engine
//   lanes on the card (TLG_CARD_LANES): a graphics chip that is busy anyway gains nothing from them               by the load          not made
#pragma once
#include <atomic>
#include "platform/switches.h"
namespace Core::EnginePreset {
enum class Kind : int { Unknown, Dedicated, Integrated };
inline std::atomic<Kind> in_force{Kind::Unknown};
inline std::atomic<bool> by_hand{false};
/// The graphics card is chosen: settles the preset. `asked`: the player's setting (0 by the card, 1 dedicated, 2 integrated). True: the integrated one
inline bool CardKnown(bool inside_the_processor, int asked) {
    by_hand.store(asked == 1 || asked == 2);
    const bool integrated = by_hand.load() ? asked == 2 : inside_the_processor;
    in_force.store(integrated ? Kind::Integrated : Kind::Dedicated);
    return integrated;
}
/// Parts of the new engine are compiled for AVX2 and BMI1. The game itself runs without them (src/cpu_check.c), so such a processor keeps the game's own order
[[nodiscard]] inline bool ProcessorFits() {
    static const bool fits = [] {
        __builtin_cpu_init(); // (this may be asked before main)
        return __builtin_cpu_supports("avx2") != 0 && __builtin_cpu_supports("bmi") != 0;
    }();
    return fits;
}
/// Our scheduler and our plan run the game step (arico/systems/new_engine). TLG_NEW_ENGINE=0 runs it the game's own way, to find a fault
[[nodiscard]] inline bool NewEngine() {
    static const char* const e = switch_raw(TLG_NEW_ENGINE);
    return (e == nullptr || *e != '0') && ProcessorFits();
}
[[nodiscard]] inline bool Integrated() { return in_force.load(std::memory_order_relaxed) == Kind::Integrated; }
/// The game's workers sleep while the only jobs left wait for other jobs (the new engine has its own workers: it means nothing there)
[[nodiscard]] inline bool WorkersSleep() {
    static const char* const e = switch_raw(TLG_JOB_BLOCKED_SLEEP);
    return e != nullptr && *e != 0 ? *e == '1' : Integrated();
}
/// Workers that sleep move the tasks against each other: Trico's questions then need their order written down
[[nodiscard]] inline bool TricoOrder() {
    static const char *const e = switch_raw(TLG_SR2_EDGE);
    return e != nullptr && *e != 0 ? *e == '1' : WorkersSleep() && !NewEngine();
}
[[nodiscard]] inline const char* Name() {
    const Kind k = in_force.load(std::memory_order_relaxed);
    return k == Kind::Integrated ? "integrated" : k == Kind::Dedicated ? "dedicated" : "not chosen yet";
}
} // namespace Core::EnginePreset
