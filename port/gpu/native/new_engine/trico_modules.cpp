// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Modules": Trico's movement modules (0x0212b450, 17 of them one after another in his animation job) and what they wait for. Same results as the game's code.
//
// Bit 1 (/new_engine?modules=bits, live): errands. The game has one helper thread for the pose code ("PAWorker", 0x01a70780). A job writes a function (0x0688c5b8) and its arguments
//   (0x0688c5c0), raises the start flag, goes on, and later fetches the result: raises the stop flag and waits for a semaphore. The helper sleeps between all of these, so every fetch
//   waits for two wake-ups (40 to 110 us on Windows), also when the work was done long ago. Users: the surfaces around Trico (0x02331149, fetched in avoidWall), the paws' rays
//   (0x021a194e), the bird head's rays (0x01a1b5e0), the pin channels (0x0161f13d). Ours: the errand goes to our workers; whoever fetches it either finds it done, waits awake for the
//   rest, or does it himself when nobody has begun. The same function with the same arguments between the same two points, only on another thread.

#include "native/new_engine/trico_modules.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string_view>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#undef Yield
#else
#include "native/native_linux.h"
#endif

#include "common/logging/log.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/workers.h"

namespace Core::NewEngine::Modules {
namespace {
using namespace Core::NativeGuest;

enum Bit : u32 { Errands = 1, AllBits = 1 };
// The switches, on a cache line of their own: nobody writes to it while the game runs
struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
    std::atomic<u32> bits{AllBits};
} switches;

// The counters: each thread its own (one writer, no lock, no line shared), summed up in Report
enum Counter : u32 { Checked, Differences, Sent, Fetched, DoneInTime, WaitedFor, OwnHands, WaitNs, WorkNs, Counters };
struct alignas(64) Counts {
    std::array<std::atomic<u64>, Counters> n{};
};
std::array<Counts, 128> counts{}; ///< (the last one is shared by whoever comes after 127 threads)
std::atomic<u32> n_counts{0};
thread_local Counts* t_counts = nullptr;
void Count(Counter what, u64 more = 1) {
    if (t_counts == nullptr) {
        t_counts = &counts[std::min<u32>(n_counts.fetch_add(1), counts.size() - 1)];
    }
    auto& n = t_counts->n[what];
    n.store(n.load(std::memory_order_relaxed) + more, std::memory_order_relaxed);
}
u64 Sum(Counter what) {
    u64 sum = 0;
    for (const Counts& c : counts) {
        sum += c.n[what].load(std::memory_order_relaxed);
    }
    return sum;
}
bool Has(Bit bit) {
    return switches.on.load(std::memory_order_acquire) && (switches.bits.load(std::memory_order_relaxed) & bit) != 0;
}
u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// ---- bit 1: errands ----
constexpr u64 StartFlag = 0x0688b348, StopFlag = 0x0688b358, DoneSema = 0x0688b368, Ending = 0x0688b340, Function = 0x0688c5b8, Arguments = 0x0688c5c0, Heaps = 0x069ac2c0;
constexpr u64 SetFlagSlot = 0x02701340, WaitSemaSlot = 0x02701380; ///< the image's import slots of sceKernelSetEventFlag and sceKernelWaitSema

/// One errand. Two hold it: the queue (until a worker takes it out, maybe long after it was done) and the job that sent it
struct Errand : Workers::Work {
    std::atomic<u32> users{1}, taken{0}, done{0};

    static void Do() {
        const u64 heap_at = GuestTcb() - 0x40, before = R<u64>(heap_at); // (the helper thread's allocator: the engine's first one)
        W<u64>(heap_at, R<u64>(Global(Heaps)));
        const u64 from = NowNs();
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(Global(Function)))(Global(Arguments), 1);
        Count(WorkNs, NowNs() - from);
        W<u64>(heap_at, before);
    }
    void Leave() {
        if (users.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
    static void Run(Work* work) {
        Errand* const e = static_cast<Errand*>(work);
        if (e->taken.exchange(1, std::memory_order_acq_rel) == 0) {
            Do();
            e->done.store(1, std::memory_order_release);
        }
        e->Leave();
    }
};
std::atomic<Errand*> errand{nullptr}; ///< the one on its way: the game's own count (0x0688c6d0) lets out one at a time

void Send() {
    Count(Sent);
    auto* const e = new Errand;
    e->run = &Errand::Run, e->task = Workers::CurrentTask();
    if (Workers::Open()) {
        e->users.store(2, std::memory_order_relaxed);
        errand.store(e, std::memory_order_release);
        Workers::Put(e);
    } else { // (nobody there: whoever fetches it does it)
        errand.store(e, std::memory_order_release);
    }
}
void Fetch(Errand* e) {
    Count(Fetched);
    errand.store(nullptr, std::memory_order_release); // (before the game lowers its count: the next one may be sent then)
    if (e->taken.exchange(1, std::memory_order_acq_rel) == 0) {
        Count(OwnHands);
        Errand::Do();
    } else if (e->done.load(std::memory_order_acquire) != 0) {
        Count(DoneInTime);
    } else {
        Count(WaitedFor);
        const u64 from = NowNs();
        for (u32 tries = 0; e->done.load(std::memory_order_acquire) == 0; ++tries) {
            if (tries < 4000) {
                _mm_pause();
            } else {
                Workers::Yield(); // (the worker was put off its core in the middle)
            }
        }
        Count(WaitNs, NowNs() - from);
    }
    e->Leave();
}
using SetFlagFn = u64(PS4_SYSV_ABI*)(u64, u64);
using WaitSemaFn = u64(PS4_SYSV_ABI*)(u64, u64, u64);
SetFlagFn game_set_flag = nullptr;
WaitSemaFn game_wait_sema = nullptr;
/// In the place of the image's sceKernelSetEventFlag(flag, bits)
u64 PS4_SYSV_ABI SetFlag(u64 flag, u64 bits) {
    if (flag == R<u64>(Global(StartFlag)) && Has(Errands) && (R<u32>(Global(Ending)) & 1) == 0) { // (Ending: the pose manager goes and wakes the helper for the last time)
        Send();
        return 0;
    }
    if (errand.load(std::memory_order_acquire) != nullptr && flag == R<u64>(Global(StopFlag))) {
        return 0; // (the wait for the semaphore is right behind it)
    }
    return game_set_flag(flag, bits);
}
/// In the place of the image's sceKernelWaitSema(semaphore, how many, timeout)
u64 PS4_SYSV_ABI WaitSema(u64 sema, u64 need, u64 timeout) {
    if (Errand* const e = errand.load(std::memory_order_acquire); e != nullptr && sema == R<u64>(Global(DoneSema))) {
        Fetch(e);
        return 0;
    }
    return game_wait_sema(sema, need, timeout);
}
bool WriteSlot(u64 slot, u64 value) { // (the table is read only after the start)
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(slot), 8, PAGE_READWRITE, &old)) {
        return false;
    }
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).store(value);
    VirtualProtect(reinterpret_cast<void*>(slot), 8, old, &old);
    return true;
#else
    return WriteProtectedSlot(reinterpret_cast<void*>(slot), value);
#endif
}
/// The two import slots, once, when the part is on for the first time (main thread, between two steps). They stay: with the switch off everything goes on to the game's functions
bool Install() {
    const u64 set_at = Global(SetFlagSlot), wait_at = Global(WaitSemaSlot), image = Global(0x1000000), image_end = Global(0x06b10000);
    const u64 set = R<u64>(set_at), wait = R<u64>(wait_at);
    if (set == 0 || wait == 0 || (set >= image && set < image_end) || (wait >= image && wait < image_end)) {
        LOG_ERROR(Core, "new engine, modules: the import slots hold {:#x} and {:#x}: errands stay the game's", set, wait);
        return false;
    }
    game_set_flag = reinterpret_cast<SetFlagFn>(set), game_wait_sema = reinterpret_cast<WaitSemaFn>(wait);
    return WriteSlot(wait_at, reinterpret_cast<u64>(&WaitSema)) && WriteSlot(set_at, reinterpret_cast<u64>(&SetFlag)); // (the wait first: it has to be there when the first errand goes out)
}
std::atomic<bool> installed{false};
} // namespace

void Switch(bool wanted) {
    if (switches.on.load(std::memory_order_relaxed) == wanted) { // (no write when nothing changes: every worker reads this line)
        return;
    }
    static const bool once = [] {
        const bool ok = Install();
        installed.store(ok);
        return ok;
    }();
    (void)once;
    switches.on.store(wanted, std::memory_order_release);
}
void SetCheck(bool wanted) {
    switches.check.store(wanted);
}
void SetBits(u32 wanted) {
    switches.bits.store(wanted & AllBits);
}
u64 FindHandler(const char*) {
    return 0;
}
nlohmann::json Report() {
    const u64 sent = Sum(Sent), waited = Sum(WaitedFor);
    return {{"on", switches.on.load()}, {"bits", switches.bits.load()}, {"checking", switches.check.load()}, {"checked", Sum(Checked)}, {"different", Sum(Differences)},
            {"errands",
             {{"installed", installed.load()}, {"sent", sent}, {"fetched", Sum(Fetched)}, {"done_in_time", Sum(DoneInTime)}, {"waited_for", waited}, {"own_hands", Sum(OwnHands)},
              {"wait_us_each", waited != 0 ? static_cast<double>(Sum(WaitNs)) / 1000. / static_cast<double>(waited) : 0.},
              {"work_us_each", sent != 0 ? static_cast<double>(Sum(WorkNs)) / 1000. / static_cast<double>(sent) : 0.}}}};
}

} // namespace Core::NewEngine::Modules
