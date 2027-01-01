// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Modules": Trico's movement modules (0x0212b450, 17 of them one after another in his animation job) and what they wait for. Same results as the game's code.
//
// Bit 1 (/new_engine?modules=bits, live): errands. The game has one helper thread for the pose code ("PAWorker"). A job writes a function (PoseWorkerFunction) and its arguments
//   (PoseWorkerArguments), raises the start flag, goes on, and later fetches the result: raises the stop flag and waits for a semaphore. The helper sleeps between all of these, so every fetch
//   waits for two wake-ups, also when the work was done long ago. Users: the surfaces around Trico (0x02331149, fetched in avoidWall), the paws' rays
//   (0x021a194e), the bird head's rays (0x01a1b5e0), the pin channels (0x0161f13d). Ours: the errand goes to our workers; whoever fetches it either finds it done, waits awake for the
//   rest, or does it himself when nobody has begun. The same function with the same arguments between the same two points, only on another thread.
// Bit 2: Trico's variables that follow an animation clip (0x02336710). The game goes through all 391 of them for every clip that plays and searches each one's two names in the clip,
//   under the clip's lock; a clip has a handful. Ours remembers for each clip which variables it has and where. Remembered with a copy of the clip's name lists, compared at every use.
// Bit 4: the logarithm of a rotation (0x0201bac0) asks the C library four times for the same angle (once a lane, the last one thrown away). Ours asks once.
// Bit 8: the triangles of the world around a place, what the first of those errands does: surfaces.cpp.
// Bit 16: the four paws (0x0219b260). At its end the game looks for each toe's contact with the ground (0x021a2d10, 12 calls) and then poses each paw's toes
//   (0x021a5080, 4 calls). Each call touches only its own toe or paw. Ours notes the 12 calls and at the first pose does the four paws beside each other (on by default).

#include "arico/systems/new_engine/trico_modules.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#undef Yield
#else
#include "platform/native_linux.h"
#endif

#include "base/log.h"
#include "arico/binding/clip_variables.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/trico_paws.h"
#include "arico/systems/new_engine/surfaces.h"
#include "arico/systems/new_engine/workers.h"

#pragma clang fp contract(off) // (the game multiplies and adds in two steps)

namespace Core::NewEngine::Modules {
namespace {
using namespace Core::NativeGuest;

enum Bit : u32 { Errands = 1, Bindings = 2, QuatLog = 4, Around = 8, Paws = 16, AllBits = 31 };
// The switches, on a cache line of their own: nobody writes to it while the game runs
struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
    std::atomic<u32> bits{AllBits};
} switches;

// The counters: each thread its own (one writer, no lock, no line shared), summed up in Report
enum Counter : u32 { Checked, Differences, Sent, Fetched, DoneInTime, WaitedFor, OwnHands, WaitNs, WorkNs, BindCalls, BindFound, BindBuilt, BindLeft, Logs, PawsSplit, PawsLeft, Counters };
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
std::array<std::atomic<u64>, 4> first_different{}; ///< which bit, where, two words of it
std::atomic<bool> have_first{false};
void Different(u64 what, u64 where, u64 theirs, u64 ours) {
    Count(Differences);
    if (!have_first.exchange(true)) {
        first_different[0] = what, first_different[1] = where, first_different[2] = theirs, first_different[3] = ours;
    }
}
template <class Fn>
Fn Original(const char* name) {
    return reinterpret_cast<Fn>(GuestHooks::OriginalEntry(name));
}
u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// ---- bit 1: errands ----
/// Who the errands are: by the function the job wrote, up to eight of them (the report: which one a job waits for, and how long it works)
struct Kind {
    std::atomic<u64> function{0}, sent{0}, work_ns{0}, waited{0}, wait_ns{0};
};
Kind kinds[8];
Kind& KindOf(u64 function) {
    for (Kind& k : kinds) {
        u64 seen = k.function.load(std::memory_order_relaxed);
        if (seen == function || (seen == 0 && (k.function.compare_exchange_strong(seen, function) || seen == function))) {
            return k;
        }
    }
    return kinds[7];
}

/// One errand. Two hold it: the queue (until a worker takes it out, maybe long after it was done) and the job that sent it
struct Errand : Workers::Work {
    std::atomic<u32> users{1}, taken{0}, done{0};
    Kind* kind = nullptr;

    static void Do() {
        const u64 heap_at = ThreadAllocatorPlace(), before = R<u64>(heap_at); // (the helper thread's allocator: the engine's first one)
        W<u64>(heap_at, R<u64>(Global(Binding::At::Allocators)));
        const u64 from = NowNs();
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(Global(Binding::At::PoseWorkerFunction)))(Global(Binding::At::PoseWorkerArguments), 1);
        const u64 took = NowNs() - from;
        Count(WorkNs, took);
        KindOf(R<u64>(Global(Binding::At::PoseWorkerFunction))).work_ns.fetch_add(took, std::memory_order_relaxed);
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
std::atomic<Errand*> errand{nullptr}; ///< the one on its way: the game's own count (PinHelperUsers) lets out one at a time

void Send() {
    Count(Sent);
    auto* const e = new Errand;
    e->run = &Errand::Run, e->task = Workers::CurrentTask();
    e->kind = &KindOf(R<u64>(Global(Binding::At::PoseWorkerFunction))); // (written before the flag is set)
    e->kind->sent.fetch_add(1, std::memory_order_relaxed);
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
            if (Surfaces::Help()) {
                tries = 0;
            } else if (tries < 4000) {
                _mm_pause();
            } else {
                Workers::Yield(); // (the worker was put off its core in the middle)
            }
        }
        const u64 waited = NowNs() - from;
        Count(WaitNs, waited);
        e->kind->waited.fetch_add(1, std::memory_order_relaxed);
        e->kind->wait_ns.fetch_add(waited, std::memory_order_relaxed);
    }
    e->Leave();
}
using SetFlagFn = u64(PS4_SYSV_ABI*)(u64, u64);
using WaitSemaFn = u64(PS4_SYSV_ABI*)(u64, u64, u64);
SetFlagFn game_set_flag = nullptr;
WaitSemaFn game_wait_sema = nullptr;
/// In the place of the image's sceKernelSetEventFlag(flag, bits)
u64 PS4_SYSV_ABI SetFlag(u64 flag, u64 bits) {
    if (flag == R<u64>(Global(Binding::At::PoseWorkerStartFlag)) && Has(Errands) && (R<u32>(Global(Binding::At::PoseWorkerEnding)) & 1) == 0) { // (PoseWorkerEnding: the pose manager goes and wakes the helper for the last time)
        Send();
        return 0;
    }
    if (errand.load(std::memory_order_acquire) != nullptr && flag == R<u64>(Global(Binding::At::PoseWorkerStopFlag))) {
        return 0; // (the wait for the semaphore is right behind it)
    }
    return game_set_flag(flag, bits);
}
/// In the place of the image's sceKernelWaitSema(semaphore, how many, timeout)
u64 PS4_SYSV_ABI WaitSema(u64 sema, u64 need, u64 timeout) {
    if (Errand* const e = errand.load(std::memory_order_acquire); e != nullptr && sema == R<u64>(Global(Binding::At::PoseWorkerDoneSema))) {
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
    const u64 set_at = Global(Binding::At::SetEventFlagSlot), wait_at = Global(Binding::At::WaitSemaSlot), image = Global(Binding::At::ImageStart), image_end = Global(Binding::At::ImageEnd);
    const u64 set = R<u64>(set_at), wait = R<u64>(wait_at);
    if (set == 0 || wait == 0 || (set >= image && set < image_end) || (wait >= image && wait < image_end)) {
        LOG_ERROR(Core, "new engine, modules: the import slots hold {:#x} and {:#x}: errands stay the game's", set, wait);
        return false;
    }
    game_set_flag = reinterpret_cast<SetFlagFn>(set), game_wait_sema = reinterpret_cast<WaitSemaFn>(wait);
    return WriteSlot(wait_at, reinterpret_cast<u64>(&WaitSema)) && WriteSlot(set_at, reinterpret_cast<u64>(&SetFlag)); // (the wait first: it has to be there when the first errand goes out)
}
std::atomic<bool> installed{false};

// ---- bit 2: the variables that follow a clip ----
// (step's length, owner, mode, stamp, source). The records are in arico/binding/clip_variables.h: the owner's ClipVariables, their table of ClipVariable, the ClipBlend of a float, the
//   ClipSource and its MotionClip. The names' numbers are made once, when the first owner of the class is made.
//   mode 0: every float back to its default; 1: from a clip; 2: blend.
using BindFn = void(PS4_SYSV_ABI*)(float, u64, u64, u64, u64);
std::atomic<u32> names_made{1}; ///< raised whenever the game numbers a table's names anew
u64 PS4_SYSV_ABI NamesMade(u64, u64, u64, u64, u64, u64, u64, u64) {
    names_made.fetch_add(1);
    return 0;
}

struct BindTable { ///< one table of the game's image, read once
    u64 at = 0;
    u32 count = 0, names = 0;
    bool ours = false; ///< every entry in use lies in the block
    u32 end = 0;       ///< bytes of the block that its entries touch
    struct Float {
        s32 record, value;
    };
    std::vector<Float> floats;                    ///< in the table's order
    std::vector<std::pair<s32, u16>> by_channel; ///< the floats by their channel's name, for the curves
};
struct ClipPlan { ///< which entries of a table a clip has
    u32 names = 0;
    u64 table = 0;
    std::vector<u8> groups, ranges, channels; ///< the clip's name lists as they were
    struct Found {
        u16 entry;
        s32 channel;
    };
    std::vector<Found> found;
};
struct SpinGuard {
    std::atomic<u32>& word;
    explicit SpinGuard(std::atomic<u32>& w) : word{w} {
        u32 tries = 0;
        while (word.exchange(1, std::memory_order_acquire) != 0) {
            Backoff(tries);
        }
    }
    ~SpinGuard() {
        word.store(0, std::memory_order_release);
    }
};
std::atomic<u32> bind_lock{0};
std::vector<std::unique_ptr<BindTable>> bind_tables;            // (under bind_lock, like the next)
std::unordered_map<u64, std::unique_ptr<ClipPlan>> bind_clips; ///< by clip
constexpr std::size_t MostClips = 1024;

const BindTable& TableOf(u64 at, u32 count, u32 names) {
    for (auto& t : bind_tables) {
        if (t->at == at && t->count == count) {
            if (t->names == names) {
                return *t;
            }
            t = std::make_unique<BindTable>();
            break;
        }
    }
    auto t = std::make_unique<BindTable>();
    t->at = at, t->count = count, t->names = names, t->ours = true;
    for (u32 i = 0; i < count; ++i) {
        const u64 e = at + sizeof(Binding::ClipVariable) * i;
        if (R<u32>(e + offsetof(Binding::ClipVariable, out_of_use)) != 0) {
            continue;
        }
        if (R<u32>(e + offsetof(Binding::ClipVariable, outside_block)) != 0 || i > 0xffff) {
            t->ours = false;
            break;
        }
        const s32 value = R<s32>(e + offsetof(Binding::ClipVariable, value_place)), record = R<s32>(e + offsetof(Binding::ClipVariable, blend_place));
        const u32 kind = R<u32>(e);
        if (kind == 2) {
            t->floats.push_back({record, value});
            t->by_channel.emplace_back(R<s32>(R<u64>(e + offsetof(Binding::ClipVariable, channel_name))), static_cast<u16>(i));
            t->end = std::max({t->end, static_cast<u32>(record) + u32{sizeof(Binding::ClipBlend)}, static_cast<u32>(value) + 4});
        } else if (kind == 3 || kind == 4) {
            t->end = std::max(t->end, static_cast<u32>(value) + 4);
        }
    }
    std::stable_sort(t->by_channel.begin(), t->by_channel.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::erase_if(bind_tables, [&](const auto& o) { return o->at == 0; });
    return *bind_tables.emplace_back(std::move(t));
}
bool SameBytes(const std::vector<u8>& kept, u64 at, u64 bytes) {
    return kept.size() == bytes && std::memcmp(kept.data(), reinterpret_cast<const void*>(at), bytes) == 0;
}
/// 0x01ca16f0 for every entry of the table at once (the caller has the clip's lock and has seen that it has data)
void FindAll(ClipPlan& plan, u64 clip, const BindTable& table) {
    const u64 data = R<u64>(clip + offsetof(Binding::MotionClip, data)), groups = R<u64>(clip + offsetof(Binding::MotionClip, group_names)), ranges = data + R<u32>(data + offsetof(Binding::MotionData, ranges_place)), channels = R<u64>(clip + offsetof(Binding::MotionClip, channel_names));
    const u32 n = R<u32>(clip + offsetof(Binding::MotionClip, group_count));
    u32 last = 0;
    for (u32 g = 0; g < n; ++g) {
        if (const u32 many = R<u16>(ranges + sizeof(Binding::ChannelRange) * g + offsetof(Binding::ChannelRange, count)); many != 0) {
            last = std::max(last, u32{R<u16>(ranges + sizeof(Binding::ChannelRange) * g + offsetof(Binding::ChannelRange, first))} + many);
        }
    }
    const auto keep = [](std::vector<u8>& to, u64 at, u64 bytes) { to.assign(reinterpret_cast<const u8*>(at), reinterpret_cast<const u8*>(at) + bytes); };
    keep(plan.groups, groups, 4ull * n), keep(plan.ranges, ranges, sizeof(Binding::ChannelRange) * n), keep(plan.channels, channels, 4ull * last);
    plan.names = table.names, plan.table = table.at, plan.found.clear();
    for (u32 i = 0; i < table.count; ++i) {
        const u64 e = table.at + sizeof(Binding::ClipVariable) * i;
        if (const u32 kind = R<u32>(e); R<u32>(e + offsetof(Binding::ClipVariable, out_of_use)) != 0 || kind < 2 || kind > 4) {
            continue;
        }
        const s32 group = R<s32>(R<u64>(e + offsetof(Binding::ClipVariable, group_name))), channel = R<s32>(R<u64>(e + offsetof(Binding::ClipVariable, channel_name)));
        for (u32 g = 0; g < n; ++g) {
            if (R<s32>(groups + 4ull * g) != group) {
                continue;
            }
            const u32 first = R<u16>(ranges + sizeof(Binding::ChannelRange) * g + offsetof(Binding::ChannelRange, first)), many = R<u16>(ranges + sizeof(Binding::ChannelRange) * g + offsetof(Binding::ChannelRange, count));
            for (u32 k = 0; k < many; ++k) {
                if (R<s32>(channels + 4ull * (first + k)) == channel) {
                    plan.found.push_back({static_cast<u16>(i), static_cast<s32>(first + k)});
                    break;
                }
            }
            break; // (the first group of that name, found in it or not)
        }
    }
    Count(BindBuilt);
}
/// The clip's plan (nullptr: the clip has no data and so no channel). The clip's lock is held only for the comparison, as in the game
const ClipPlan* PlanOf(u64 clip, const BindTable& table) {
    if (R<u64>(clip + offsetof(Binding::MotionClip, data)) == 0) {
        return nullptr;
    }
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(clip + offsetof(Binding::MotionClip, lock)));
    u32 tries = 0;
    for (u32 open = 0; !lock.compare_exchange_strong(open, 1); open = 0) {
        Backoff(tries);
    }
    if (bind_clips.size() > MostClips) {
        bind_clips.clear();
    }
    auto& kept = bind_clips[clip];
    const u64 data = R<u64>(clip + offsetof(Binding::MotionClip, data));
    const u32 n = R<u32>(clip + offsetof(Binding::MotionClip, group_count));
    const ClipPlan* plan = nullptr;
    if (data != 0) {
        if (kept == nullptr) {
            kept = std::make_unique<ClipPlan>();
        }
        if (kept->names != table.names || kept->table != table.at || !SameBytes(kept->groups, R<u64>(clip + offsetof(Binding::MotionClip, group_names)), 4ull * n) || !SameBytes(kept->ranges, data + R<u32>(data + offsetof(Binding::MotionData, ranges_place)), sizeof(Binding::ChannelRange) * n) ||
            std::memcmp(kept->channels.data(), reinterpret_cast<const void*>(R<u64>(clip + offsetof(Binding::MotionClip, channel_names))), kept->channels.size()) != 0) {
            FindAll(*kept, clip, table);
        }
        plan = kept.get();
    }
    u32 held = 1;
    lock.compare_exchange_strong(held, 0);
    return plan;
}
/// One float's blend from its last value when the stamp has changed
void Blend(u64 record, u64 value_at, float step) {
    W<u32>(record + offsetof(Binding::ClipBlend, changed_now), 0);
    const u64 stamp = R<u64>(record + offsetof(Binding::ClipBlend, stamp)), last_stamp = R<u64>(record + offsetof(Binding::ClipBlend, last_stamp)), none = ~0ull;
    W<u32>(record + offsetof(Binding::ClipBlend, source_just_gone), stamp == none && last_stamp != none);
    const bool always = R<u32>(record + offsetof(Binding::ClipBlend, always_blend)) != 0;
    if (stamp == none && !always) {
        W<u32>(record, 0), W<u32>(record + offsetof(Binding::ClipBlend, last_value), 0), W<u64>(record + offsetof(Binding::ClipBlend, stamp), none), W<u64>(record + offsetof(Binding::ClipBlend, last_stamp), none), W<u32>(record + offsetof(Binding::ClipBlend, share), 0), W<u32>(record + offsetof(Binding::ClipBlend, changed_now), 0);
        const float time = R<float>(record + offsetof(Binding::ClipBlend, blend_time));
        W<float>(record + offsetof(Binding::ClipBlend, speed), time < 0.f || time > 0.f ? 1.f / time : 0.f);
        return;
    }
    if (last_stamp == none && !always) {
        W<float>(record + offsetof(Binding::ClipBlend, share), 1.f);
    } else {
        float share = R<float>(record + offsetof(Binding::ClipBlend, share));
        const bool changed = last_stamp != stamp;
        if (changed) {
            share = 0.f;
            W<float>(record + offsetof(Binding::ClipBlend, share), 0.f), W<u32>(record + offsetof(Binding::ClipBlend, changed_now), 1);
        }
        if (changed || share < 1.f) {
            const float speed = R<float>(record + offsetof(Binding::ClipBlend, speed));
            if (!(speed < 0.f || speed > 0.f)) {
                share = 1.f;
                W<float>(record + offsetof(Binding::ClipBlend, share), 1.f);
            } else if (!changed) {
                const float more = speed * step;
                share = more + share;
                share = share >= 0.f ? (share >= 1.f ? 1.f : share) : 0.f;
                W<float>(record + offsetof(Binding::ClipBlend, share), share);
            }
            const float before = (1.f - share) * R<float>(record + offsetof(Binding::ClipBlend, last_value)), now = share * R<float>(record);
            W<float>(record, before + now);
        }
    }
    W<u32>(value_at, R<u32>(record)), W<u32>(record + offsetof(Binding::ClipBlend, last_value), R<u32>(record)), W<u64>(record + offsetof(Binding::ClipBlend, last_stamp), R<u64>(record + offsetof(Binding::ClipBlend, stamp)));
}
/// Mode 1: what the clip (and the curves that go before it) says, into the block at `to` (the character's own is at `block`)
void FromClip(const BindTable& table, u64 to, u64 block, u64 stamp, u64 source) {
    const u64 clip = R<u64>(source + offsetof(Binding::ClipSource, clip));
    if (clip == 0) {
        return;
    }
    const ClipPlan* const plan = PlanOf(clip, table);
    static thread_local std::vector<std::pair<u16, u64>> curves; ///< entry, curve
    curves.clear();
    if (const u64 list = R<u64>(source + offsetof(Binding::ClipSource, curves)); list != 0) {
        for (u32 i = 0, n = R<u32>(list + offsetof(Binding::GameArray, count)); i < n; ++i) {
            const u64 item = R<u64>(R<u64>(list) + 8ull * i);
            const s32 name = R<s32>(item + offsetof(Binding::ClipCurve, name));
            for (auto it = std::lower_bound(table.by_channel.begin(), table.by_channel.end(), name, [](const auto& a, s32 b) { return a.first < b; });
                 it != table.by_channel.end() && it->first == name; ++it) {
                if (std::none_of(curves.begin(), curves.end(), [&](const auto& c) { return c.first == it->second; })) { // (the first one of that name counts)
                    curves.emplace_back(it->second, R<u64>(item + offsetof(Binding::ClipCurve, curve)));
                }
            }
        }
        std::sort(curves.begin(), curves.end());
    }
    float last;
    const u32 low = static_cast<u32>(block); // (what the game's variable holds before the first value: half a pointer)
    std::memcpy(&last, &low, 4);
    const float time = R<float>(source + offsetof(Binding::ClipSource, time));
    std::size_t c = 0, f = 0;
    const std::size_t many = plan != nullptr ? plan->found.size() : 0;
    while (c < curves.size() || f < many) {
        const bool curve = c < curves.size() && (f >= many || curves[c].first <= plan->found[f].entry);
        const u32 entry = curve ? curves[c].first : plan->found[f].entry;
        const u64 e = table.at + sizeof(Binding::ClipVariable) * entry;
        if (curve) {
            last = reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64)>(Global(Binding::At::ClipFloatAt))(time * 30.f, curves[c].second);
            f += f < many && plan->found[f].entry == entry;
            ++c;
        } else {
            const u64 info = R<u64>(clip + offsetof(Binding::MotionClip, timing)), data = R<u64>(clip + offsetof(Binding::MotionClip, data));
            const u32 channel = static_cast<u32>(plan->found[f++].channel), kind = R<u32>(e);
            const s32 frames = R<s32>(info + offsetof(Binding::MotionTiming, frames));
            const bool filled = frames > 0 && R<u32>(data + offsetof(Binding::MotionData, has_lines)) != 0;
            if (!filled && kind != 2) {
                continue;
            }
            if (filled) {
                const float at = static_cast<float>(R<s32>(info + offsetof(Binding::MotionTiming, frames_a_second))) * time;
                const u32 frame = static_cast<u32>(static_cast<u64>(_mm_cvttss_si64(_mm_set_ss(at)))), end = static_cast<u32>(frames) - 1;
                const u64 head = data + R<u32>(data + offsetof(Binding::MotionData, channels_place)) + sizeof(Binding::MotionChannel) * channel;
                const s64 offset = R<s16>(head + offsetof(Binding::MotionChannel, place_in_line)); // (below 0: one value for the whole clip, the channel's constant)
                const u64 lines = data + static_cast<u64>(offset) + R<u32>(data + offsetof(Binding::MotionData, lines_place));
                const u32 line = R<u32>(data + offsetof(Binding::MotionData, line_bytes));
                if (kind != 2) {
                    const s8 number = offset < 0 ? R<s8>(head + offsetof(Binding::MotionChannel, constant)) : R<s8>(lines + std::min(frame, end) * line);
                    W<s32>(to + static_cast<s64>(R<s32>(e + offsetof(Binding::ClipVariable, value_place))), number);
                    continue;
                }
                const float a = offset < 0 ? R<float>(head + offsetof(Binding::MotionChannel, constant)) : R<float>(lines + std::min(frame, end) * line);
                const float b = offset < 0 ? a : R<float>(lines + std::min(frame + 1, end) * line);
                const float part = at - static_cast<float>(static_cast<s64>(u64{frame}));
                const float way = (b - a) * part;
                last = way + a;
            }
        }
        const u64 record = to + static_cast<s64>(R<s32>(e + offsetof(Binding::ClipVariable, blend_place)));
        W<float>(record, last), W<u64>(record + offsetof(Binding::ClipBlend, stamp), stamp);
        Count(BindFound);
    }
}
void PS4_SYSV_ABI Bind(float step, u64 owner, u64 mode_at, u64 stamp, u64 source) {
    static const BindFn game = Original<BindFn>("TricoBindings");
    if (!Has(Bindings)) {
        return game(step, owner, mode_at, stamp, source);
    }
    const u64 variables = R<u64>(owner + offsetof(Binding::ClipVariableOwner, variables));
    const u32 count = R<u32>(variables + offsetof(Binding::ClipVariables, count)), mode = R<u32>(mode_at);
    if (count == 0) {
        return;
    }
    const u64 block = R<u64>(variables + offsetof(Binding::ClipVariables, block));
    std::unique_ptr<u8[]> copy; // (check: ours into a copy of the block, the game's into the block itself)
    u64 to = block;
    u32 bytes = 0;
    {
        const SpinGuard guard{bind_lock};
        const BindTable& table = TableOf(R<u64>(variables + offsetof(Binding::ClipVariables, table)), count, names_made.load());
        if (table.ours && mode <= 2) {
            Count(BindCalls);
            if (switches.check.load(std::memory_order_relaxed)) {
                bytes = table.end;
                copy = std::make_unique<u8[]>(bytes);
                std::memcpy(copy.get(), reinterpret_cast<const void*>(block), bytes);
                to = reinterpret_cast<u64>(copy.get());
            }
            if (mode == 1) {
                FromClip(table, to, block, stamp, source);
            } else {
                for (const BindTable::Float& f : table.floats) {
                    const u64 record = to + static_cast<s64>(f.record), value = to + static_cast<s64>(f.value);
                    if (mode == 0) {
                        W<u32>(record, R<u32>(value)), W<u64>(record + offsetof(Binding::ClipBlend, stamp), ~0ull);
                    } else {
                        Blend(record, value, step);
                    }
                }
            }
            if (copy == nullptr) {
                return;
            }
        } else {
            Count(BindLeft);
        }
    }
    game(step, owner, mode_at, stamp, source);
    if (copy != nullptr) {
        Count(Checked);
        for (u32 i = 0; i + 4 <= bytes; i += 4) {
            if (const u32 theirs = R<u32>(block + i), ours = R<u32>(to + i); theirs != ours) {
                Different(Bindings, u64{mode} << 32 | i, theirs, ours);
                break;
            }
        }
    }
}

// ---- bit 4: the logarithm of a rotation ----
using LogFn = void(PS4_SYSV_ABI*)(u64, u64);
/// (out, rotation): the vector part times (angle / length), the angle = atan2f(length, w), after the sign that makes w positive (each lane by its own zero in the image)
void Log(u64 out, u64 in) {
    const __m128 q = _mm_loadu_ps(reinterpret_cast<const float*>(in)), w = _mm_shuffle_ps(q, q, 0xff);
    const __m128 keep = _mm_cmpge_ps(w, _mm_loadu_ps(reinterpret_cast<const float*>(Global(Binding::At::QuatSignZero))));
    const __m128 v = _mm_xor_ps(q, _mm_andnot_ps(keep, _mm_set1_ps(-0.f)));
    const float x = R<float>(in), y = R<float>(Binding::ItemAt<float>(in, 1)), z = R<float>(Binding::ItemAt<float>(in, 2)), xx = x * x, yy = y * y, zz = z * z, xy = yy + xx, square = xy + zz;
    __m128 result = v;
    if (square > R<float>(Global(Binding::At::LeastTurnSquared))) {
        const __m128 s = _mm_max_ps(_mm_set1_ps(square), _mm_setzero_ps()), root = _mm_rsqrt_ps(s); // (one step of Newton behind the processor's approximation)
        const __m128 one = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_mul_ps(root, root), s), _mm_set1_ps(-3.f)), _mm_mul_ps(root, _mm_set1_ps(-.5f)));
        const float angle = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(R<u64>(Global(Binding::At::AtanFunctionSlot)))(_mm_cvtss_f32(one) * square, _mm_cvtss_f32(_mm_shuffle_ps(v, v, 0xff)));
        result = _mm_mul_ps(_mm_set1_ps(angle), _mm_mul_ps(v, one));
    }
    alignas(16) float r[4];
    _mm_store_ps(r, result);
    std::memcpy(reinterpret_cast<void*>(out), r, 3 * sizeof(float));
    W<u32>(Binding::ItemAt<u32>(out, 3), 0);
}
void PS4_SYSV_ABI RotationLog(u64 out, u64 in) {
    static const LogFn game = Original<LogFn>("QuatLog");
    if (!Has(QuatLog)) {
        return game(out, in);
    }
    if (switches.check.load(std::memory_order_relaxed)) {
        alignas(16) u32 ours[4];
        Log(reinterpret_cast<u64>(ours), in);
        game(out, in);
        Count(Checked), Count(Logs);
        for (u32 i = 0; i < 4; ++i) {
            if (const u32 theirs = R<u32>(out + 4ull * i); theirs != ours[i]) {
                Different(QuatLog, i, theirs, ours[i]);
                break;
            }
        }
        return;
    }
    Log(out, in);
}

// ---- bit 16: the paws ----
// The module's block (arico/binding/trico_paws.h): four paws of three toes each
using ContactFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u64);
using PoseFn = void(PS4_SYSV_ABI*)(u64);
constexpr u64 FirstPaw = offsetof(Binding::PawBlock, paws), PawSize = sizeof(Binding::TricoPaw), FirstToe = offsetof(Binding::TricoPaw, toes), ToeSize = sizeof(Binding::TricoToe);
struct PawsLater {
    struct Contact {
        u64 toe;
        alignas(16) std::array<u8, 32> paw; ///< (they lie on the caller's stack: copied)
        alignas(16) std::array<u8, 16> point;
        u64 surfaces;
    };
    std::array<Contact, 12> contacts;
    u32 count = 0;
    u64 posed = 0; ///< the block whose other three calls have nothing left to do
};
thread_local PawsLater t_paws;

void OnePaw(const PawsLater& p, u64 paw) {
    static const ContactFn contact = Original<ContactFn>("PawToeContact");
    static const PoseFn pose = Original<PoseFn>("PawPose");
    for (u32 i = 0; i < p.count; ++i) {
        if (const auto& c = p.contacts[i]; c.toe - paw < PawSize) {
            contact(c.toe, reinterpret_cast<u64>(c.paw.data()), reinterpret_cast<u64>(c.point.data()), c.surfaces);
        }
    }
    pose(paw);
}
void FourPaws(const PawsLater& p, u64 block) {
    const u64 mine = GuestTcb();
    const auto paw = [&](u32 i) {
        const u64 tcb = GuestTcb(), heap_at = ThreadAllocatorPlace(tcb), before = R<u64>(heap_at);
        if (tcb != mine) {
            W<u64>(heap_at, R<u64>(Global(Binding::At::Allocators))); // (a contact makes room for its cuts and gives it back: the engine's first allocator, as on every other thread)
        }
        OnePaw(p, block + FirstPaw + i * PawSize);
        W<u64>(heap_at, before);
    };
    Workers::Each(4, paw, 3);
}
/// No two toes share an array (they are made one by one when Trico is made)
bool Apart(u64 block) {
    std::array<u64, 24> seen;
    u32 n = 0;
    for (u32 p = 0; p < 4; ++p) {
        for (u32 t = 0; t < 3; ++t) {
            const u64 toe = block + FirstPaw + p * PawSize + FirstToe + t * ToeSize;
            for (const u64 at : {toe + offsetof(Binding::TricoToe, joints), toe + offsetof(Binding::TricoToe, planes)}) {
                const u64 v = R<u64>(at);
                if (v == 0 || std::find(seen.begin(), seen.begin() + n, v) != seen.begin() + n) {
                    return false;
                }
                seen[n++] = v;
            }
        }
    }
    return true;
}
/// What the calls write: the paws themselves, the toes' arrays, the toes' joints in the pose
std::vector<std::pair<u64, u32>> PawMemory(u64 block) {
    std::vector<std::pair<u64, u32>> m{{block + FirstPaw, static_cast<u32>(4 * PawSize)}};
    for (u32 p = 0; p < 4; ++p) {
        for (u32 t = 0; t < 3; ++t) {
            const u64 toe = block + FirstPaw + p * PawSize + FirstToe + t * ToeSize, pose = R<u64>(R<u64>(R<u64>(toe + offsetof(Binding::TricoToe, rig)) + offsetof(Binding::ToeRig, pose)) + offsetof(Binding::ToePose, joint_matrices));
            m.emplace_back(R<u64>(toe + offsetof(Binding::TricoToe, joints)), int{4 * sizeof(Binding::ToeJoint)}), m.emplace_back(R<u64>(toe + offsetof(Binding::TricoToe, planes)), int{3 * sizeof(float[4])});
            for (u32 j = 0; j < 4; ++j) {
                m.emplace_back(pose + s64{R<s32>(R<u64>(toe + offsetof(Binding::TricoToe, joint_numbers)) + 4ull * j)} * 0x40, 0x40);
            }
        }
    }
    return m;
}
void PawsCompared(const PawsLater& p, u64 block) {
    const auto memory = PawMemory(block);
    const auto save = [&] {
        std::vector<u8> all;
        for (const auto& [at, size] : memory) {
            all.insert(all.end(), reinterpret_cast<const u8*>(at), reinterpret_cast<const u8*>(at) + size);
        }
        return all;
    };
    const auto load = [&](const std::vector<u8>& all) {
        std::size_t from = 0;
        for (const auto& [at, size] : memory) {
            std::memcpy(reinterpret_cast<void*>(at), all.data() + from, size);
            from += size;
        }
    };
    const std::vector<u8> before = save();
    FourPaws(p, block);
    const std::vector<u8> ours = save();
    load(before);
    static const ContactFn contact = Original<ContactFn>("PawToeContact");
    static const PoseFn pose = Original<PoseFn>("PawPose");
    for (u32 i = 0; i < p.count; ++i) { // (the game's order)
        const auto& c = p.contacts[i];
        contact(c.toe, reinterpret_cast<u64>(c.paw.data()), reinterpret_cast<u64>(c.point.data()), c.surfaces);
    }
    for (u32 i = 0; i < 4; ++i) {
        pose(block + FirstPaw + i * PawSize);
    }
    const std::vector<u8> theirs = save();
    Count(Checked);
    for (std::size_t i = 0; i + 4 <= ours.size(); i += 4) {
        if (std::memcmp(ours.data() + i, theirs.data() + i, 4) != 0) {
            u32 a, b;
            std::memcpy(&a, theirs.data() + i, 4), std::memcpy(&b, ours.data() + i, 4);
            Different(Paws, i, a, b);
            break;
        }
    }
}
void PS4_SYSV_ABI ToeContact(u64 toe, u64 paw, u64 point, u64 surfaces) {
    static const ContactFn game = Original<ContactFn>("PawToeContact");
    PawsLater& p = t_paws;
    if (!Has(Paws) || p.count == p.contacts.size()) { // (never more than 12)
        return game(toe, paw, point, surfaces);
    }
    auto& c = p.contacts[p.count++];
    c.toe = toe, c.surfaces = surfaces;
    std::memcpy(c.paw.data(), reinterpret_cast<const void*>(paw), sizeof(c.paw)), std::memcpy(c.point.data(), reinterpret_cast<const void*>(point), sizeof(c.point));
}
void PS4_SYSV_ABI PawPose(u64 paw) {
    static const PoseFn game = Original<PoseFn>("PawPose");
    PawsLater& p = t_paws;
    if (p.count == 0) {
        if (p.posed != 0) {
            const u64 which = paw - p.posed - FirstPaw;
            if (which == 3 * PawSize) {
                p.posed = 0;
            }
            if (which <= 3 * PawSize) {
                return; // (done with the first one)
            }
        }
        return game(paw);
    }
    const u64 block = paw - FirstPaw; // (right behind the loop with the 12 contacts: the first of the four)
    p.posed = block;
    if (!Apart(block)) {
        Count(PawsLeft);
        for (u32 i = 0; i < p.count; ++i) {
            const auto& c = p.contacts[i];
            reinterpret_cast<ContactFn>(GuestHooks::OriginalEntry("PawToeContact"))(c.toe, reinterpret_cast<u64>(c.paw.data()), reinterpret_cast<u64>(c.point.data()), c.surfaces);
        }
        for (u32 i = 0; i < 4; ++i) {
            game(block + FirstPaw + i * PawSize);
        }
    } else if (switches.check.load(std::memory_order_relaxed)) {
        PawsCompared(p, block);
    } else {
        Count(PawsSplit);
        FourPaws(p, block);
    }
    p.count = 0;
}
} // namespace

static void TellSurfaces() {
    Surfaces::Switch(Has(Around), switches.check.load(std::memory_order_relaxed));
}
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
    TellSurfaces();
}
void SetCheck(bool wanted) {
    switches.check.store(wanted);
    TellSurfaces();
}
void SetBits(u32 wanted) {
    switches.bits.store(wanted & AllBits);
    TellSurfaces();
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    return n == "new_engine_modules_bind"    ? reinterpret_cast<u64>(&Bind)
           : n == "new_engine_modules_names" ? reinterpret_cast<u64>(&NamesMade)
           : n == "new_engine_modules_log"   ? reinterpret_cast<u64>(&RotationLog)
           : n == "new_engine_modules_contact" ? reinterpret_cast<u64>(&ToeContact)
           : n == "new_engine_modules_paw"   ? reinterpret_cast<u64>(&PawPose)
                                             : Surfaces::FindHandler(name);
}
nlohmann::json Report() {
    const u64 sent = Sum(Sent), waited = Sum(WaitedFor);
    nlohmann::json who = nlohmann::json::object();
    for (const Kind& k : kinds) {
        const u64 function = k.function.load(), count = k.sent.load(), late = k.waited.load();
        if (function == 0 || count == 0) {
            continue;
        }
        char name[24];
        std::snprintf(name, sizeof(name), "%08llx", static_cast<unsigned long long>(Binding::GameAddressOf(function))); // (the address as in the game's image)
        who[name] = {{"sent", count},
                     {"work_us_each", static_cast<double>(k.work_ns.load()) / 1000. / static_cast<double>(count)},
                     {"waited_for", late},
                     {"wait_us_each", late != 0 ? static_cast<double>(k.wait_ns.load()) / 1000. / static_cast<double>(late) : 0.}};
    }
    return {{"by_function", who}, {"on", switches.on.load()}, {"bits", switches.bits.load()}, {"checking", switches.check.load()}, {"checked", Sum(Checked)}, {"different", Sum(Differences)},
            {"errands",
             {{"installed", installed.load()}, {"sent", sent}, {"fetched", Sum(Fetched)}, {"done_in_time", Sum(DoneInTime)}, {"waited_for", waited}, {"own_hands", Sum(OwnHands)},
              {"wait_us_each", waited != 0 ? static_cast<double>(Sum(WaitNs)) / 1000. / static_cast<double>(waited) : 0.},
              {"work_us_each", sent != 0 ? static_cast<double>(Sum(WorkNs)) / 1000. / static_cast<double>(sent) : 0.}}},
            {"bindings", {{"calls", Sum(BindCalls)}, {"values", Sum(BindFound)}, {"clips_read", Sum(BindBuilt)}, {"left_to_the_game", Sum(BindLeft)}}},
            {"logs_checked", Sum(Logs)}, {"paws", {{"split", Sum(PawsSplit)}, {"left_to_the_game", Sum(PawsLeft)}}}, {"surfaces", Surfaces::Report()},
            {"first_different", {first_different[0].load(), first_different[1].load(), first_different[2].load(), first_different[3].load()}}};
}

} // namespace Core::NewEngine::Modules
