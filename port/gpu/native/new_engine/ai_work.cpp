// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Ai": the AI task (Ai2Tick), the names and the scripts' clean-up. Every function here gives the same result as the game's, for less work;
// with the check on, both run on the same input and the results are compared. One bit each (/new_engine?ai_work=bits):
//   1  a name asked for before is found again without its list (0x01e45240). The game takes a lock and walks a chain of names with a text compare at each; we keep
//      hash -> id, take a reference only on a name that is alive, and then compare hash, length and every byte. Anything else goes the game's way.
//   2  the scripts' garbage collector (0x01d12950) rests after a whole round until the heap is 4 MB larger or 5 s have passed. The game goes round without end.
//      Nothing to compare: what is freed is freed later.

#include "native/new_engine/ai_work.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"

namespace Core::NewEngine::AiWork {
namespace {
using namespace Core::NativeGuest;

enum : u32 { Names = 1, GcRest = 2, AllWork = 3 };
std::atomic<bool> on{false}, check{false};
std::atomic<u32> work{AllWork};
std::atomic<u64> c_checked{0}, c_different{0};
[[nodiscard]] bool Active(u32 bit) {
    return on.load(std::memory_order_relaxed) && (work.load(std::memory_order_relaxed) & bit) != 0;
}

// ---- names ----
constexpr u64 NameTable = 0x02716230, NameFree = 0x01e45a60;
std::array<std::atomic<u64>, 8192> known_names{}; ///< hash in the upper half, id in the lower
std::atomic<u64> c_name_quick{0}, c_name_game{0}, c_name_undone{0}, c_name_first_different{0};

void NameDrop(u32 id) {
    std::atomic_ref<s32> refs(*reinterpret_cast<s32*>(Global(NameTable) + 0x20ull * id + 0x10));
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        CallA(NameFree, u64{id});
    }
}
/// The id of the live name `text`, with one more reference (as the game's function gives it), or 0: not known here
u32 QuickName(const char* text, u32 hash, u32 length, u64 known) {
    const u32 id = static_cast<u32>(known);
    if (id == 0 || static_cast<u32>(known >> 32) != hash) {
        return 0;
    }
    const u64 entry = Global(NameTable) + 0x20ull * id;
    if (R<u32>(entry + 8) != hash) {
        return 0;
    }
    std::atomic_ref<s32> refs(*reinterpret_cast<s32*>(entry + 0x10));
    s32 have = refs.load(std::memory_order_relaxed);
    do {
        if (have <= 0) {
            return 0; // (on its way out: the game's code knows how to bring it back)
        }
    } while (!refs.compare_exchange_weak(have, have + 1, std::memory_order_acq_rel, std::memory_order_relaxed));
    // our reference holds the record: now it can be read
    if (R<u32>(entry + 8) == hash && R<u16>(entry + 0x14) == length && std::memcmp(reinterpret_cast<const void*>(R<u64>(entry)), text, length) == 0) {
        return id;
    }
    c_name_undone.fetch_add(1, std::memory_order_relaxed);
    NameDrop(id);
    return 0;
}

u64 PS4_SYSV_ABI NameIntern(u64 text, u64 hash, u64 length, u64 keep) {
    static const u64 original = GuestHooks::OriginalEntry("NameIntern");
    const auto game = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(original)(text, hash, length, keep); };
    if (!Active(Names) || text == 0 || R<u8>(text) == 0) {
        return game();
    }
    const u32 h = static_cast<u32>(hash);
    auto& place = known_names[(h ^ h >> 13) & (known_names.size() - 1)];
    const u32 quick = QuickName(reinterpret_cast<const char*>(text), h, static_cast<u32>(length), place.load(std::memory_order_relaxed));
    const bool checking = check.load(std::memory_order_relaxed);
    if (quick != 0 && !checking) {
        c_name_quick.fetch_add(1, std::memory_order_relaxed);
        return quick;
    }
    const u64 result = game();
    const u32 id = static_cast<u32>(result);
    if (quick != 0) {
        c_checked.fetch_add(1, std::memory_order_relaxed);
        if (quick != id) {
            c_different.fetch_add(1, std::memory_order_relaxed);
            c_name_first_different.store(u64{quick} << 32 | id, std::memory_order_relaxed);
        }
        NameDrop(quick); // (the game's own reference stays)
    } else {
        c_name_game.fetch_add(1, std::memory_order_relaxed);
    }
    if (id != 0) {
        place.store(u64{h} << 32 | id, std::memory_order_relaxed);
    }
    return result;
}

// ---- the scripts' clean-up (called under the scripts' lock) ----
s32 rest_until_kb = 0;
std::chrono::steady_clock::time_point rested_since{};
std::atomic<u64> c_gc_rests{0}, c_gc_rounds{0};
} // namespace

bool GcRests(s32 heap_kb) {
    if (!Active(GcRest) || heap_kb >= rest_until_kb || std::chrono::steady_clock::now() - rested_since >= std::chrono::seconds(5)) {
        return false;
    }
    c_gc_rests.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void GcRan(bool finished, s32 heap_kb) {
    rest_until_kb = finished ? heap_kb + 4096 : 0;
    if (finished) {
        rested_since = std::chrono::steady_clock::now();
        c_gc_rounds.fetch_add(1, std::memory_order_relaxed);
    }
}
void Switch(bool wanted) {
    on.store(wanted, std::memory_order_release);
}
void SetCheck(bool wanted) {
    check.store(wanted);
}
void SetWork(u32 bits) {
    work.store(bits);
}
u64 FindHandler(const char* name) {
    if (std::string_view{name} == "new_engine_ai_name_intern") {
        return reinterpret_cast<u64>(&NameIntern);
    }
    return 0;
}
nlohmann::json Report() {
    return {{"on", on.load()}, {"work", work.load()}, {"checking", check.load()}, {"checked", c_checked.load()}, {"different", c_different.load()},
            {"names", {{"quick", c_name_quick.load()}, {"game", c_name_game.load()}, {"undone", c_name_undone.load()}, {"first_different_ours_game", c_name_first_different.load()}}},
            {"gc", {{"rests", c_gc_rests.load()}, {"rounds", c_gc_rounds.load()}}}};
}

} // namespace Core::NewEngine::AiWork
