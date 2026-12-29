// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's walk over all bodies at the end of the physics step: see bodies.h.
//
// The physics step (0x01f84b70) ends with a walk through the linked list of all physics objects (manager + 0x40; some 600 in the cave, 3,000 with soldiers), looking for the one or two that must
// be tested against what they hit; each gets a job (0x01dbab80). The game looks at the owner first, which lies elsewhere in memory. Here the object's own marks come first, the owner only when they
// say yes, and the next one is fetched meanwhile. The jobs are still made by the game's code: the hook stands at the head of the loop (0x01f84ee0) and goes on behind the game's tests
// (0x01f84f1c) with the next object that passes all of them, or behind the loop (0x01f85110) when none is left.

#include "native/new_engine/bodies.h"

#include <atomic>
#include <string_view>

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
        return Global(0x01f85110);
    }
    c->rbx = o, c->rax = R<u64>(o + 0x28);
    c->r13 = NeedsTest(R<u64>(o + 0x38), seen); // (the game too reads the next one before it makes the job)
    c_tests.fetch_add(1, std::memory_order_relaxed), c_seen.fetch_add(seen, std::memory_order_relaxed);
    c_walks.fetch_add(c->r13 == 0 ? 1 : 0, std::memory_order_relaxed);
    return Global(0x01f84f1c);
}
} // namespace

u64 FindHandler(const char* name) {
    return std::string_view{name} == "new_engine_step_tail" ? reinterpret_cast<u64>(&LoopHead) : 0;
}
nlohmann::json Report() {
    return {{"walks", c_walks.load()}, {"objects_seen", c_seen.load()}, {"tests", c_tests.load()}};
}

} // namespace Core::NewEngine::Bodies
