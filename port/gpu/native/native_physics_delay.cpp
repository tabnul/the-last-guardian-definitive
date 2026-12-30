// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A15, the delayed post-physics tasks: see native_physics_delay.h. Written from the engine's code (0x01254880, 0x01255570,
// 0x012558a0, 0x01255c50, 0x01256850; argument registers from the asm).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/picks.h"
#include "native/native_answer_trace.h"
#include "native/native_c_path.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_physics_delay.h"
#include "native/native_vkb_stream.h"

namespace Core::NativePhysicsDelay {
using namespace Core::NativeGuest;
namespace {

constexpr u64 Handled = 1ull << 63;
// engine helpers
constexpr u64 ListClear = 0x01728d30, PushSkinned = 0x01729920, PushHeld = 0x017299f0, PushExtension = 0x01729ac0, FindAround = 0x017f3e00,
              SkinRoot = 0x01e2bf40, Refresh = 0x01d1c3b0, MarkSkin = 0x01e2c040, AddSkinJob = 0x01e08200, CollectJob = 0x01729b90,
              JobRecordVtable = 0x026d7090, SkinnedClass = 0x069b1e28, PostPhysics = 0x06832568;

bool Listed(const char* env, const char* name) {
    const char* v = Core::Picks::EnvOnce(env);
    if (v == nullptr) {
        return false;
    }
    const std::string list = std::string(",") + v + ",";
    return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool Off(const char* name) {
    static const bool legacy = [] { const char* e = std::getenv("TLG_LEGACY_PHYSICS"); return e != nullptr && e[0] == '1'; }();
    return legacy || Listed("TLG_PHYSICS_OFF", "delay") || Listed("TLG_PHYSICS_OFF", name);
}
bool Verify(const char* name) {
    return Listed("TLG_PHYSICS_VERIFY", name);
}

std::atomic<u64> gather_runs{0}, gather_flagged{0}, frame_runs{0}, collect_runs{0}, anim_runs{0}, anim_calls{0}, proxy_runs{0}, proxy_calls{0},
    debug_sleeps{0}, engine_runs{0}, null_entries{0};
std::atomic<u64> verify_same{0}, verify_differ{0};
std::mutex note_mutex;
std::string first_diff;

u64 Block() {
    return R<u64>(R<u64>(Global(PostPhysics)) + 0x98);
}
/// The world's read lock around one call (App + 0x108).
template <class F>
void UnderWorldRead(F f) {
    WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
    f();
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
}
/// The tasks' debug wait (+ 0x13c / + 0x140, in ms; 0 in play): the engine waits min(ms * 1000, 999999) us on a PS4 timer.
void DebugSleep(u32 ms) {
    if (ms == 0) {
        return;
    }
    const u32 us = ms * 1000;
    std::this_thread::sleep_for(std::chrono::microseconds(us < 100 ? 100 : std::min<u32>(us, 999999)));
    debug_sleeps.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a15_delay_debug_wait", "delayed task debug wait {} ms", ms);
}

// ----- 0x01254880 (Task:DelayPostPhysicsComputeGather) -----
/// Which entries of the three source lists the gather puts on its lock lists, by its flags (+ 0x134: bit 2 skips the skinned list + 0x88,
/// bit 4 the held list + 0xb8, bit 8 the extension list + 0x58).
struct Gathered {
    std::vector<u64> skinned, held, extensions;
};
std::vector<u64> Entries(u64 at) {
    std::vector<u64> out;
    for (u32 i = 0; i < R<u32>(at + 8); ++i) {
        out.push_back(R<u64>(R<u64>(at) + 8ll * static_cast<s32>(i)));
    }
    return out;
}
Gathered Predict(u64 d) {
    Gathered g;
    const u32 flags = R<u32>(d + 0x134);
    if ((flags & 2) == 0) {
        g.skinned = Entries(d + 0x88);
    }
    if ((flags & 4) == 0) {
        g.held = Entries(d + 0xb8);
    }
    if ((flags & 8) == 0) {
        g.extensions = Entries(d + 0x58);
    }
    return g;
}
/// An entry put on a lock list by the list's push helper (it takes its own reference; the engine's extra reference around it nets to 0).
void Push(u64 helper, u64 list, u64 entry) {
    u64 ref = entry;
    AddRef(entry);
    CallA(helper, list, reinterpret_cast<u64>(&ref));
    Release(entry);
}
/// Flag bit 0x10 clear: each pending skin entry (+ 0x118, count + 0x120) without a job yet (+ 0x20 == 0) has its root refreshed (+ 0x10,
/// 0x01d1c3b0 under the world read lock) and, when its object (+ 8) has a skin (+ 0xf8), the skin marked (+ 0x194 = 0, 0x01e2c040); then the
/// object's skin job added to the frame (+ 0x28, 0x01e08200). Bit 0x10 set: the skinned objects around (0x017f3e00) instead, each root
/// refreshed once, then each skinned object with a skin marked and its job added.
void GatherSkins(u64 d) {
    if ((R<u8>(d + 0x134) & 0x10) == 0) {
        for (u32 i = 0; i < R<u32>(d + 0x120); ++i) {
            const u64 e = R<u64>(R<u64>(d + 0x118) + 8ll * static_cast<s32>(i));
            if (R<u64>(e + 0x20) == 0) {
                const u64 root = R<u64>(e + 0x10);
                UnderWorldRead([root] { CallA(Refresh, root); });
                const u64 o = R<u64>(e + 8);
                if (R<u64>(o + 0xf8) != 0) {
                    W<u32>(o + 0x194, 0);
                    CallA(MarkSkin, o, u64{1});
                }
            }
            CallA(AddSkinJob, R<u64>(d + 0x28), R<u64>(e + 8), u64{1});
        }
        return;
    }
    gather_flagged.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a15_delay_gather_flagged", "gather flag 0x10 branch");
    struct alignas(8) List {
        u64 data;
        u32 count, capacity, allocator, zero;
    } around{0, 0, 0, ThreadAllocatorIndex(), 0};
    alignas(16) u8 box[16];
    std::memcpy(box, reinterpret_cast<const void*>(Global(0x02507a80)), sizeof(box));
    reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64, u64)>(Global(FindAround))(R<float>(Global(0x024eb08c)), reinterpret_cast<u64>(&around),
                                                                                 reinterpret_cast<u64>(box));
    const u32 n = around.count;
    if (n != 0) {
        std::vector<u64> roots; // each root once, in first-seen order
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(around.data + 8ull * i);
            if (o == 0 || !IsClass(o, SkinnedClass)) {
                continue;
            }
            const u64 root = CallA(SkinRoot, o);
            if (root != 0 && std::find(roots.begin(), roots.end(), root) == roots.end()) {
                roots.push_back(root);
            }
        }
        for (const u64 root : roots) {
            UnderWorldRead([root] { CallA(Refresh, root); });
        }
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(around.data + 8ull * i);
            if (IsClass(o, SkinnedClass) && R<u64>(o + 0xf8) != 0) {
                W<u32>(o + 0x194, 0);
                CallA(MarkSkin, o, u64{1});
                CallA(AddSkinJob, R<u64>(d + 0x28), o, u64{1});
            }
        }
        for (u32 i = 0; i < n; ++i) {
            const u64 slot = around.data + 8ull * i;
            if (const u64 o = R<u64>(slot); o != 0) {
                W<u64>(slot, 0);
                Release(o);
            }
        }
    }
    FreeBlock(around.data);
}
/// The gather's lock lists rebuilt (0x01728d30 empties them and clears the marks): skinned entries marked (+ 0x40 bit 0), held entries
/// (+ 0x440 = 1) and extensions (+ 0x4c bit 1) locked (+ 0x448 / + 0x8c, released by DelayPrepareTick), each put on its list.
void GatherLists(u64 d) {
    CallA(ListClear, d);
    u32 flags = R<u32>(d + 0x134);
    if ((flags & 2) == 0 && R<u32>(d + 0x90) != 0) {
        for (u32 i = 0; i < R<u32>(d + 0x90); ++i) {
            const u64 e = R<u64>(R<u64>(d + 0x88) + 8ll * static_cast<s32>(i));
            if (e == 0) {
                null_entries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            W<u32>(e + 0x40, R<u32>(e + 0x40) | 1);
            Push(PushSkinned, d + 0xd0, e);
        }
        flags = R<u32>(d + 0x134);
    }
    if ((flags & 4) == 0 && R<u32>(d + 0xc0) != 0) {
        for (u32 i = 0; i < R<u32>(d + 0xc0); ++i) {
            const u64 e = R<u64>(R<u64>(d + 0xb8) + 8ll * static_cast<s32>(i));
            if (e == 0) {
                null_entries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            W<u32>(e + 0x440, 1);
            SpinLock(e + 0x448);
            Push(PushHeld, d + 0xe8, e);
        }
        flags = R<u32>(d + 0x134);
    }
    if ((flags & 8) == 0 && R<u32>(d + 0x60) != 0) {
        for (u32 i = 0; i < R<u32>(d + 0x60); ++i) {
            const u64 e = R<u64>(R<u64>(d + 0x58) + 8ll * static_cast<s32>(i));
            if (e == 0) {
                null_entries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            W<u32>(e + 0x4c, R<u32>(e + 0x4c) | 2);
            SpinLock(e + 0x8c);
            Push(PushExtension, d + 0x100, e);
        }
    }
}
void Note(const std::string& why) {
    std::scoped_lock lock{note_mutex};
    if (first_diff.empty()) {
        first_diff = why;
    }
}
/// Verify: our prediction of the three lock lists, then the engine's gather, then its lists and marks compared.
void VerifyGather(u64 d) {
    const Gathered want = Predict(d);
    reinterpret_cast<void(PS4_SYSV_ABI*)()>(GuestHooks::OriginalEntry("PhysDelayGather"))();
    bool same = true;
    const auto check = [&](const char* what, u64 at, const std::vector<u64>& expected, auto mark) {
        const std::vector<u64> got = Entries(at);
        if (got != expected) {
            same = false;
            Note(fmt::format("{}: engine {} entries, ours {}", what, got.size(), expected.size()));
            return;
        }
        for (const u64 e : got) {
            if (!mark(e)) {
                same = false;
                Note(fmt::format("{}: entry {:#x} not marked / locked", what, e));
                return;
            }
        }
    };
    check("skinned", d + 0xd0, want.skinned, [](u64 e) { return (R<u32>(e + 0x40) & 1) != 0; });
    check("held", d + 0xe8, want.held, [](u64 e) { return R<u32>(e + 0x440) == 1 && R<u32>(e + 0x448) == 1; });
    check("extensions", d + 0x100, want.extensions, [](u64 e) { return (R<u32>(e + 0x4c) & 2) != 0 && R<u32>(e + 0x8c) == 1; });
    (same ? verify_same : verify_differ).fetch_add(1, std::memory_order_relaxed);
}

// ----- the tasks under the block's spin lock (+ 0x38) -----
/// 0x01255570 (Task:DelayPostPhysicsComputeFrame): the frame's compute work told (App + 0x48, virtual + 0x18: the block's work + 0x28, 1);
/// then the gather side's lock (+ 0x130) released.
void ComputeFrame(u64 d) {
    SpinLock(d + 0x38);
    Core::AnswerTrace::Ask* ask = nullptr;
    if (Core::AnswerTrace::On()) [[unlikely]] {
        ask = &Core::AnswerTrace::asks[Core::AnswerTrace::ask_count.fetch_add(1) % Core::AnswerTrace::asks.size()];
        ask->end.store(0), ask->ours.store(0), ask->dispatches.store(0), ask->begin.store(Core::AnswerTrace::NowNs());
        Core::AnswerTrace::t_ask = ask;
    }
    Core::Vkb::Stream::QuestionSoon();
    const u64 compute = R<u64>(R<u64>(Global(App)) + 0x48);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(compute, 0x18))(compute, R<u64>(d + 0x28), 1);
    if (ask != nullptr) [[unlikely]] {
        ask->end.store(Core::AnswerTrace::NowNs());
        Core::AnswerTrace::t_ask = nullptr;
    }
    SpinUnlock(d + 0x130);
    SpinUnlock(d + 0x38);
}
/// 0x012558a0 (Task:DelayPostPhysicsCollectComputeResults): one job (0x01729b90, its data *(0x0689eed8) + 0x2c0, last word 1) made and handed
/// to the pool.
void CollectResults(u64 d) {
    if (Core::AnswerTrace::On()) [[unlikely]] {
        Core::AnswerTrace::collect_at.store(Core::AnswerTrace::NowNs());
    }
    SpinLock(d + 0x38);
    struct alignas(8) Description {
        u64 function;
        u32 kind, pad;
        u64 zero, data;
        u32 one, pad2;
    } description{Global(CollectJob), 0, 0, 0, R<u64>(R<u64>(Global(0x0689eed8)) + 0x2c0), 1, 0};
    const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&description));
    W<u64>(job + 0x30, Global(JobRecordVtable));
    W<u64>(job + 0x38, 0);
    const u64 owner = R<u64>(job + 0x10);
    W<u64>(job + 0x38, owner != 0 ? (u64{R<u32>(owner + 0x1c)} << 32) | R<u32>(owner + 0x20) : 0);
    SubmitJob(job);
    SpinUnlock(d + 0x38);
}
/// 0x01255c50 (Task:DelayAnimPostPhysicsTick): after the debug wait (+ 0x13c), each extension (+ 0x58, count read once) with + 0x30 set told
/// the late post-physics step (virtual + 0x50, the step time + 0x24), held by a reference meanwhile.
void AnimPost(u64 d) {
    SpinLock(d + 0x38);
    const float step = R<float>(d + 0x24);
    DebugSleep(R<u32>(d + 0x13c));
    const u64 data = R<u64>(d + 0x58);
    const u32 n = R<u32>(d + 0x60);
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(data + 8ull * i);
        if (e == 0) {
            null_entries.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if ((R<u32>(e + 0x4c) & 4) == 0) {
            continue; // issue 37: listed for the query order only (a soldier, LockList); its post-physics step already ran in PostPhysicsTick
        }
        AddRef(e);
        if (R<u32>(e + 0x30) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(e, 0x50))(e, step);
            anim_calls.fetch_add(1, std::memory_order_relaxed);
        }
        Release(e);
    }
    SpinUnlock(d + 0x38);
}
/// 0x01256850 (Task:DelayProxyPostPhysicsTick): after the debug wait (+ 0x140), each proxy (+ 0x70, count + 0x78 read again after a call)
/// whose info (+ 0x28) is active (+ 0x24 bit 0) told the late step (virtual + 0x68, the step time + 0x24).
void ProxyPost(u64 d) {
    SpinLock(d + 0x38);
    const float step = R<float>(d + 0x24);
    DebugSleep(R<u32>(d + 0x140));
    u32 n = R<u32>(d + 0x78);
    for (u32 i = 0; i < n; ++i) {
        const u64 p = R<u64>(R<u64>(d + 0x70) + 8ll * static_cast<s32>(i));
        const u64 info = R<u64>(p + 0x28);
        if (info != 0 && (R<u8>(info + 0x24) & 1) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(p, 0x68))(p, step);
            proxy_calls.fetch_add(1, std::memory_order_relaxed);
            n = R<u32>(d + 0x78);
        }
    }
    SpinUnlock(d + 0x38);
}

// The engine's task functions return whatever rax holds (the stack guard); the job runner does not read it. Ours: 1.
template <class F>
u64 Own(const char* part, std::atomic<u64>& counter, F f) {
    if (Off(part)) {
        engine_runs.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    f(Block());
    counter.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}
u64 PS4_SYSV_ABI GatherHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("delay_gather", gather_runs, [](u64 d) {
        if (Verify("delay_gather")) {
            VerifyGather(d);
            return;
        }
        GatherSkins(d);
        GatherLists(d);
    });
}
u64 PS4_SYSV_ABI FrameHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("delay_frame", frame_runs, [](u64 d) { ComputeFrame(d); });
}
u64 PS4_SYSV_ABI CollectHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("delay_collect", collect_runs, [](u64 d) { CollectResults(d); });
}
u64 PS4_SYSV_ABI AnimHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("delay_anim", anim_runs, [](u64 d) { AnimPost(d); });
}
u64 PS4_SYSV_ABI ProxyHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("delay_proxy", proxy_runs, [](u64 d) { ProxyPost(d); });
}
} // namespace

u64 FindHandler(const char* name) {
    const std::string n = name;
    if (n == "phys_delay_gather") {
        return reinterpret_cast<u64>(&GatherHook);
    }
    if (n == "phys_delay_frame") {
        return reinterpret_cast<u64>(&FrameHook);
    }
    if (n == "phys_delay_collect") {
        return reinterpret_cast<u64>(&CollectHook);
    }
    if (n == "phys_delay_anim") {
        return reinterpret_cast<u64>(&AnimHook);
    }
    if (n == "phys_delay_proxy") {
        return reinterpret_cast<u64>(&ProxyHook);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    out["ours"] = {{"gather", gather_runs.load()},   {"gather_flagged", gather_flagged.load()}, {"frame", frame_runs.load()},
                   {"collect", collect_runs.load()}, {"anim", anim_runs.load()},                {"anim_calls", anim_calls.load()},
                   {"proxy", proxy_runs.load()},     {"proxy_calls", proxy_calls.load()},       {"debug_sleeps", debug_sleeps.load()},
                   {"null_entries", null_entries.load()}};
    out["engine"] = engine_runs.load();
    out["verify_gather"] = {{"same", verify_same.load()}, {"differ", verify_differ.load()}};
    std::scoped_lock lock{note_mutex};
    out["first_diff"] = first_diff;
    return out;
}

} // namespace Core::NativePhysicsDelay
