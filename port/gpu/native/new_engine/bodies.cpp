// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's walk over all bodies at the end of the physics step: see bodies.h.
//
// The physics step (0x01f84b70) ends with a walk through the linked list of all physics objects (manager + 0x40; some 600 in the cave, 3,000 with soldiers), looking for the one or two that must
// be tested against what they hit; each gets a job (0x01dbab80). The game looks at the owner first, which lies elsewhere in memory. Here the object's own marks come first, the owner only when they
// say yes, and the next one is fetched meanwhile. The jobs are still made by the game's code: the hook stands at the head of the loop (0x01f84ee0) and goes on behind the game's tests
// (0x01f84f1c) with the next object that passes all of them, or behind the loop (0x01f85110) when none is left.

#include "native/new_engine/bodies.h"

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

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/engine.h"

namespace Core::NewEngine::Bodies {
namespace {
using namespace Core::NativeGuest;

std::atomic<u64> c_walks{0}, c_seen{0}, c_tests{0};

/// The first object from `o` on (next: + 0x38) that needs the test: + 0x60 bit 5, + 0x58 not 0, + 0x50 is 1, and its owner (+ 0x28) lives (+ 0x24 bit 0). 0: none
u64 NeedsTest(u64 o, u64& seen) {
    while (o != 0) {
        const u64 next = R<u64>(o + 0x38);
        if (next != 0) {
            _mm_prefetch(reinterpret_cast<const char*>(next + 0x38), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(next + 0x60), _MM_HINT_T0);
        }
        ++seen;
        if ((R<u8>(o + 0x60) & 0x20) != 0 && R<s32>(o + 0x58) != 0 && R<s32>(o + 0x50) == 1) {
            if (const u64 owner = R<u64>(o + 0x28); owner != 0 && (R<u8>(owner + 0x24) & 1) != 0) {
                return o;
            }
        }
        o = next;
    }
    return 0;
}
/// Part "step list": the same walk, but the objects a few places ahead are asked for before it gets there. Where they are is taken from the last
/// walk: the list is linked (next: + 0x38), so a plain walk learns each address only from the object before it, and half its time is waiting for
/// memory. The real link of every object is still the only thing followed; the remembered list is used for asking ahead and put right where it
/// differs, so what is found and in which order cannot differ. One physics step runs at a time: no lock.
std::vector<u64> listed;
std::size_t listed_at = 0; ///< where in it the walk goes on
std::atomic<u64> c_fixes{0}, c_list_checked{0}, c_list_different{0}, c_tail_ns{0}, c_tail_walks{0};
std::atomic<bool> list_check{false};
constexpr std::size_t Ahead = 16;
/// Place i of the remembered list holds something else than o, the object really there
void Put(std::size_t i, u64 o) {
    c_fixes.fetch_add(1, std::memory_order_relaxed);
    const std::size_t to = std::min(listed.size(), i + Ahead);
    for (std::size_t k = i + 1; k < to; ++k) {
        if (listed[k] == o) { // (those before it left the list)
            listed.erase(listed.begin() + static_cast<std::ptrdiff_t>(i), listed.begin() + static_cast<std::ptrdiff_t>(k));
            return;
        }
    }
    listed.insert(listed.begin() + static_cast<std::ptrdiff_t>(i), o); // (a new one)
}
u64 NeedsTestListed(u64 o, u64& seen) {
    if (o == 0) {
        return 0;
    }
    std::size_t i = 0; // the head of the list, or the object behind the last one found
    if (listed_at + 1 < listed.size() && listed[listed_at + 1] == o) {
        i = listed_at + 1;
    } else if (!listed.empty() && listed[0] != o) {
        const auto found = std::find(listed.begin(), listed.end(), o);
        i = found != listed.end() ? static_cast<std::size_t>(found - listed.begin()) : 0;
    }
    u32 wrong = 0;
    for (; o != 0; ++i) {
        if (i == listed.size()) {
            listed.push_back(o);
        } else if (listed[i] != o) {
            if (++wrong > 32) { // (another list altogether: write it anew from here)
                listed.resize(i);
                listed.push_back(o);
            } else {
                Put(i, o);
            }
        }
        if (i + Ahead < listed.size()) { // (asking for an address that is gone does no harm)
            _mm_prefetch(reinterpret_cast<const char*>(listed[i + Ahead] + 0x38), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(listed[i + Ahead] + 0x60), _MM_HINT_T0);
        }
        ++seen;
        const u64 next = R<u64>(o + 0x38);
        if ((R<u8>(o + 0x60) & 0x20) != 0 && R<s32>(o + 0x58) != 0 && R<s32>(o + 0x50) == 1) {
            if (const u64 owner = R<u64>(o + 0x28); owner != 0 && (R<u8>(owner + 0x24) & 1) != 0) {
                listed_at = i;
                return o;
            }
        }
        o = next;
    }
    listed.resize(i), listed_at = 0; // (what was behind the end has left the list)
    return 0;
}
/// The next object to test from o on, the game's way or with the list
u64 Next(u64 o, u64& seen) {
    if (!Has(Part::StepList)) {
        return NeedsTest(o, seen);
    }
    const u64 mine = NeedsTestListed(o, seen);
    if (list_check.load(std::memory_order_relaxed)) {
        u64 again = 0;
        const u64 plain = NeedsTest(o, again);
        c_list_checked.fetch_add(1, std::memory_order_relaxed);
        if (plain != mine) {
            c_list_different.fetch_add(1, std::memory_order_relaxed);
            return plain;
        }
    }
    return mine;
}
/// 0x01f84ee0, the head of the loop; r13: the object to look at
u64 PS4_SYSV_ABI LoopHead(GuestHooks::MidContext* c) {
    if (!Has(Part::Places)) {
        return 0;
    }
    u64 seen = 0;
    const auto from = std::chrono::steady_clock::now();
    const u64 o = Next(c->r13, seen);
    const auto took = [from] { c_tail_ns.fetch_add(static_cast<u64>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed); };
    if (o == 0) {
        took(), c_tail_walks.fetch_add(1, std::memory_order_relaxed);
        c->r13 = 0;
        c_walks.fetch_add(1, std::memory_order_relaxed), c_seen.fetch_add(seen, std::memory_order_relaxed);
        return Global(0x01f85110);
    }
    c->rbx = o, c->rax = R<u64>(o + 0x28);
    c->r13 = Next(R<u64>(o + 0x38), seen); // (the game too reads the next one before it makes the job)
    took(), c_tail_walks.fetch_add(c->r13 == 0 ? 1 : 0, std::memory_order_relaxed);
    c_tests.fetch_add(1, std::memory_order_relaxed), c_seen.fetch_add(seen, std::memory_order_relaxed);
    c_walks.fetch_add(c->r13 == 0 ? 1 : 0, std::memory_order_relaxed);
    return Global(0x01f84f1c);
}

/// How often the world is collided and solved in one step (0x01f84b70). The game: always twice, each time for half of the step's units of 1/360 s, and Havok's solver makes one small step a
/// unit. At its 30 pictures a second that is 6 units, 1/60 s, a round. At 220 a second there are 2 units in all, and the second round is the same work again for 2 ms; above 240 there is
/// 1 unit, and the second round gets none at all. With TLG_PHYSICS_ROUNDS=1 a step of up to 6 units is one round of all of them: the solver's small steps stay the same in number and
/// length, and contacts are looked for at least every 1/60 s of game time, as in the game itself. A longer step stays as it is, and so does slow
/// motion (steps of a fraction of a unit; how a limp boy falls there scatters too much from try to try to prove that it is the same).
std::atomic<u32> rounds{[] { const char* e = std::getenv("TLG_PHYSICS_ROUNDS"); return e != nullptr && e[0] == '1' ? 1u : 2u; }()};
std::atomic<u64> c_one_round{0}, c_two_rounds{0};
std::atomic<bool> one_round{false}; ///< this step has one round (set at its start, read before its second round)
constexpr u32 UnitsOfARound = 6; ///< the game's own, at 30 pictures a second
/// (test) Where every object of the physics is, asked for by /new_engine?bodies=1 and written down here, between two steps of the world, while nothing moves
struct Place {
    u64 object;
    std::array<float, 4> at; ///< the last row of its owner's matrix (owner + 0xb0)
};
std::mutex places_mutex;
std::vector<Place> places;
std::atomic<u32> places_wanted{0}, places_made{0};
void WriteDownPlaces(u64 manager) {
    std::scoped_lock lock{places_mutex};
    places.clear();
    for (u64 o = R<u64>(manager + 0x40); o != 0 && places.size() < 20000; o = R<u64>(o + 0x38)) {
        if (const u64 owner = R<u64>(o + 0x28); owner != 0) {
            places.push_back({o, R<std::array<float, 4>>(owner + 0xe0)});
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
    const u64 app = R<u64>(Global(0x069a1b40));
    const float speed = R<float>(app + 0x1b0) * R<float>(app + 0x1b8); // the game's speed, its two scales: 1, less in slow motion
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
    return one_round.load(std::memory_order_relaxed) && static_cast<u32>(c->r15) + static_cast<u32>(c->rbx) == 0 ? Global(0x01f84e91) : 0;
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
void SetWalkCheck(bool on) {
    list_check.store(on, std::memory_order_relaxed);
}
void SetRounds(u32 n) {
    rounds.store(n == 1 ? 1 : 2, std::memory_order_relaxed);
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    return n == "new_engine_step_tail" ? reinterpret_cast<u64>(&LoopHead) : n == "physics_rounds" ? reinterpret_cast<u64>(&RoundsHalved) : n == "physics_second_round" ? reinterpret_cast<u64>(&SecondRound) : 0;
}
nlohmann::json Report() {
    return {{"step_list", {{"on", Has(Part::StepList)}, {"walk_ns", c_tail_ns.load()}, {"walks", c_tail_walks.load()}, {"objects", listed.size()}, {"places_put_right", c_fixes.load()}, {"check", list_check.load()}, {"checked", c_list_checked.load()}, {"different", c_list_different.load()}}},
            {"walks", c_walks.load()}, {"objects_seen", c_seen.load()}, {"tests", c_tests.load()}, {"rounds", rounds.load()}, {"steps_of_one_round", c_one_round.load()}, {"steps_of_two_rounds", c_two_rounds.load()}};
}

} // namespace Core::NewEngine::Bodies
