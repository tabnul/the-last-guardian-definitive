// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's walk over all bodies at the end of the physics step: see bodies.h.
//
// The physics step (0x01f84b70) ends with a walk through the linked list of all physics objects (the first roster of the PhysicsManager; hundreds to thousands), looking for the one or two that must
// be tested against what they hit; each gets a job (0x01dbab80). The game looks at the owner first, which lies elsewhere in memory. Here the object's own marks come first, the owner only when they
// say yes, and the next one is fetched meanwhile. The jobs are still made by the game's code: the hook stands at the head of the loop (0x01f84ee0) and goes on behind the game's tests
// (At::BodyJobStart) with the next object that passes all of them, or behind the loop (At::AfterBodyLoop) when none is left.

#include "arico/diag/switch_reader.h"
#include "arico/systems/new_engine/bodies.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_app.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/scene_node.h"
#include "arico/systems/new_engine/engine.h"

namespace Core::NewEngine::Bodies {
namespace {
using namespace Core::NativeGuest;
using namespace Core::Binding;

std::atomic<u64> c_walks{0}, c_seen{0}, c_tests{0};

/// The first HitTestEntry from `o` on that needs the test: test_bits bit 5, target_mask not 0, test_state 1, and its owner lives (state_flags bit 0). 0: none
u64 NeedsTest(u64 o, u64& seen) {
    while (o != 0) {
        const u64 next = R<u64>(o + offsetof(HitTestEntry, link.next));
        if (next != 0) {
            _mm_prefetch(reinterpret_cast<const char*>(next + offsetof(HitTestEntry, link.next)), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(next + offsetof(HitTestEntry, test_bits)), _MM_HINT_T0);
        }
        ++seen;
        if ((R<u8>(o + offsetof(HitTestEntry, test_bits)) & 0x20) != 0 && R<s32>(o + offsetof(HitTestEntry, target_mask)) != 0 && R<s32>(o + offsetof(HitTestEntry, test_state)) == 1) {
            if (const u64 owner = R<u64>(o + offsetof(HitTestEntry, owner)); owner != 0 && (R<u8>(owner + offsetof(SceneNode, state_flags)) & 1) != 0) {
                return o;
            }
        }
        o = next;
    }
    return 0;
}
/// 0x01f84ee0, the head of the loop; r13: the object to look at
u64 PS4_SYSV_ABI LoopHead(GuestHooks::MidContext* c) {
    if (!Has(Part::Places)) {
        return 0;
    }
    u64 seen = 0;
    const u64 o = NeedsTest(c->r13, seen);
    if (o == 0) {
        c->r13 = 0;
        c_walks.fetch_add(1, std::memory_order_relaxed), c_seen.fetch_add(seen, std::memory_order_relaxed);
        return Global(At::AfterBodyLoop);
    }
    c->rbx = o, c->rax = R<u64>(o + offsetof(HitTestEntry, owner));
    c->r13 = NeedsTest(R<u64>(o + offsetof(HitTestEntry, link.next)), seen); // (the game too reads the next one before it makes the job)
    c_tests.fetch_add(1, std::memory_order_relaxed), c_seen.fetch_add(seen, std::memory_order_relaxed);
    c_walks.fetch_add(c->r13 == 0 ? 1 : 0, std::memory_order_relaxed);
    return Global(At::BodyJobStart);
}

/// How often the world is collided and solved in one step (0x01f84b70). The game: always twice, each time for half of the step's units of 1/360 s, and Havok's solver makes one small step a
/// unit. At its 30 pictures a second that is 6 units, 1/60 s, a round. At higher rates there are fewer units, and the second round costs as much as the first; with
/// 1 unit the second round gets none at all. With TLG_PHYSICS_ROUNDS=1 a step of up to 6 units is one round of all of them: the solver's small steps stay the same in number and
/// length, and contacts are looked for at least every 1/60 s of game time, as in the game itself. A longer step stays as it is, and so does slow
/// motion (steps of a fraction of a unit; how a limp boy falls there scatters too much from try to try to prove that it is the same).
std::atomic<u32> rounds{[] { const char* e = Core::Diag::Raw("TLG_PHYSICS_ROUNDS"); return e != nullptr && e[0] == '1' ? 1u : 2u; }()};
std::atomic<u64> c_one_round{0}, c_two_rounds{0};
std::atomic<bool> one_round{false}; ///< this step has one round (set at its start, read before its second round)
constexpr u32 UnitsOfARound = 6; ///< the game's own, at 30 pictures a second
/// (test) Where every object of the physics is, asked for by /new_engine?bodies=1 and written down here, between two steps of the world, while nothing moves
struct Place {
    u64 object;
    std::array<float, 4> at; ///< the last row of its owner's world_to_local
};
std::mutex places_mutex;
std::vector<Place> places;
std::atomic<u32> places_wanted{0}, places_made{0};
void WriteDownPlaces(u64 manager) {
    std::scoped_lock lock{places_mutex};
    places.clear();
    for (u64 o = R<u64>(manager + offsetof(PhysicsManager, rosters[0].kept)); o != 0 && places.size() < 20000; o = R<u64>(o + offsetof(HitTestEntry, link.next))) {
        if (const u64 owner = R<u64>(o + offsetof(HitTestEntry, owner)); owner != 0) {
            places.push_back({o, R<std::array<float, 4>>(owner + offsetof(SceneNode, world_to_local[12]))});
        }
    }
}
/// 0x01f84c83, behind the halving; r15d: the units of the step, ebx: those of the first round
u64 PS4_SYSV_ABI RoundsHalved(GuestHooks::MidContext* c) {
    if (const u32 wanted = places_wanted.load(std::memory_order_acquire); wanted != places_made.load(std::memory_order_relaxed)) {
        WriteDownPlaces(c->r14);
        places_made.store(wanted, std::memory_order_release);
    }
    const u32 units = static_cast<u32>(c->r15);
    const u64 app = R<u64>(Global(At::App));
    const float speed = R<float>(app + offsetof(GameApp, time_scale)) * R<float>(app + offsetof(GameApp, second_time_scale)); // the game's speed, its two scales: 1, less in slow motion
    const bool one = rounds.load(std::memory_order_relaxed) == 1 && units - 1 < UnitsOfARound && speed > 0.99f;
    one_round.store(one, std::memory_order_relaxed);
    if (one) {
        c->rbx = units;
    }
    (one ? c_one_round : c_two_rounds).fetch_add(1, std::memory_order_relaxed);
    return 0;
}
/// 0x01f84d8e, before the second round (its units: r15d + ebx, the game adds them here): none left, on behind it. Nothing in a register is used there before it is written
u64 PS4_SYSV_ABI SecondRound(GuestHooks::MidContext* c) {
    return one_round.load(std::memory_order_relaxed) && static_cast<u32>(c->r15) + static_cast<u32>(c->rbx) == 0 ? Global(At::AfterSecondRound) : 0;
}
} // namespace

nlohmann::json Places() {
    const u32 mine = places_wanted.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (int i = 0; i < 500 && static_cast<s32>(places_made.load(std::memory_order_acquire) - mine) < 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::scoped_lock lock{places_mutex};
    nlohmann::json j = nlohmann::json::array();
    for (const Place& p : places) {
        j.push_back({p.object, p.at[0], p.at[1], p.at[2], p.at[3]});
    }
    return {{"rounds", rounds.load()}, {"places", j}};
}
void SetRounds(u32 n) {
    rounds.store(n == 1 ? 1 : 2, std::memory_order_relaxed);
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    return n == "new_engine_step_tail" ? reinterpret_cast<u64>(&LoopHead) : n == "physics_rounds" ? reinterpret_cast<u64>(&RoundsHalved) : n == "physics_second_round" ? reinterpret_cast<u64>(&SecondRound) : 0;
}
nlohmann::json Report() {
    return {{"walks", c_walks.load()}, {"objects_seen", c_seen.load()}, {"tests", c_tests.load()}, {"rounds", rounds.load()}, {"steps_of_one_round", c_one_round.load()}, {"steps_of_two_rounds", c_two_rounds.load()}};
}

} // namespace Core::NewEngine::Bodies
