// SPDX-License-Identifier: GPL-2.0-or-later
// The delayed post-physics tasks: see native_physics_delay.h. Written from the engine's code
// (argument registers from the asm).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/binding/delayed_tasks.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/job.h"
#include "arico/binding/render_device.h"
#include "arico/binding/skeleton.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/system_functions.h"
#include "arico/systems/native_physics_delay.h"
#include "arico/diag/picks.h"
#include "arico/diag/native_answer_trace.h"

namespace Core::NativePhysicsDelay {
using namespace Core::NativeGuest;
using namespace Core::Binding;
namespace {

constexpr u64 Handled = 1ull << 63;

bool Listed(Core::Diag::Name env, const char* name) {
    const char* v = Core::Diag::Raw(env);
    if (v == nullptr) {
        return false;
    }
    const std::string list = std::string(",") + v + ",";
    return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool Verify(const char* name) {
    return Listed("TLG_PHYSICS_VERIFY", name);
}

std::atomic<u64> gather_runs{0}, gather_flagged{0}, frame_runs{0}, collect_runs{0}, anim_runs{0}, anim_calls{0}, proxy_runs{0}, proxy_calls{0},
    debug_sleeps{0}, null_entries{0};
std::atomic<u64> verify_same{0}, verify_differ{0};
std::mutex note_mutex;
std::string first_diff;

u64 Block() {
    return R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, delayed_tasks));
}
/// The world's read lock around one call (App + 0x108).
template <class F>
void UnderWorldRead(F f) {
    WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    f();
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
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

// ----- Task:DelayPostPhysicsComputeGather -----
/// Which entries of the three source lists the gather puts on its lock lists, by its flags (+ 0x134: bit 2 skips the skinned list + 0x88,
/// bit 4 the held list + 0xb8, bit 8 the extension list + 0x58).
struct Gathered {
    std::vector<u64> skinned, held, extensions;
};
std::vector<u64> Entries(u64 at) {
    std::vector<u64> out;
    for (u32 i = 0; i < R<u32>(at + offsetof(GameArray, count)); ++i) {
        out.push_back(R<u64>(R<u64>(at) + 8ll * static_cast<s32>(i)));
    }
    return out;
}
Gathered Predict(u64 d) {
    Gathered g;
    const u32 flags = R<u32>(d + offsetof(DelayedTasks, gather_flags));
    if ((flags & 2) == 0) {
        g.skinned = Entries(d + offsetof(DelayedTasks, sensors));
    }
    if ((flags & 4) == 0) {
        g.held = Entries(d + offsetof(DelayedTasks, held));
    }
    if ((flags & 8) == 0) {
        g.extensions = Entries(d + offsetof(DelayedTasks, extensions));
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
/// Refresh under the world read lock) and, when its object (+ 8) has a skin (+ 0xf8), the skin marked (+ 0x194 = 0, MarkSkin); then the
/// object's skin job added to the frame (+ 0x28, AddSkinJob). Bit 0x10 set: the skinned objects around (FindAround) instead, each root
/// refreshed once, then each skinned object with a skin marked and its job added.
void GatherSkins(u64 d) {
    if ((R<u8>(d + offsetof(DelayedTasks, gather_flags)) & 0x10) == 0) {
        for (u32 i = 0; i < R<u32>(d + offsetof(DelayedTasks, pending_skins.count)); ++i) {
            const u64 e = R<u64>(R<u64>(d + offsetof(DelayedTasks, pending_skins.data)) + 8ll * static_cast<s32>(i));
            if (R<u64>(e + offsetof(PendingSkin, job)) == 0) {
                const u64 root = R<u64>(e + offsetof(PendingSkin, root));
                UnderWorldRead([root] { CallA(At::Refresh, root); });
                const u64 o = R<u64>(e + offsetof(PendingSkin, object));
                if (R<u64>(o + offsetof(SkinnedObject, skin)) != 0) {
                    W<u32>(o + offsetof(SkinnedObject, skin_word), 0);
                    CallA(At::MarkSkin, o, u64{1});
                }
            }
            CallA(At::AddSkinJob, R<u64>(d + offsetof(DelayedTasks, current_view)), R<u64>(e + offsetof(PendingSkin, object)), u64{1});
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
    std::memcpy(box, reinterpret_cast<const void*>(Global(At::DelayBoxDefault)), sizeof(box));
    reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64, u64)>(Global(At::FindAround))(R<float>(Global(At::NumberMinus1_3)), reinterpret_cast<u64>(&around),
                                                                                 reinterpret_cast<u64>(box));
    const u32 n = around.count;
    if (n != 0) {
        std::vector<u64> roots; // each root once, in first-seen order
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(around.data + 8ull * i);
            if (o == 0 || !IsClass(o, At::SkinnedClass)) {
                continue;
            }
            const u64 root = CallA(At::SkinRoot, o);
            if (root != 0 && std::find(roots.begin(), roots.end(), root) == roots.end()) {
                roots.push_back(root);
            }
        }
        for (const u64 root : roots) {
            UnderWorldRead([root] { CallA(At::Refresh, root); });
        }
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(around.data + 8ull * i);
            if (IsClass(o, At::SkinnedClass) && R<u64>(o + offsetof(SkinnedObject, skin)) != 0) {
                W<u32>(o + offsetof(SkinnedObject, skin_word), 0);
                CallA(At::MarkSkin, o, u64{1});
                CallA(At::AddSkinJob, R<u64>(d + offsetof(DelayedTasks, current_view)), o, u64{1});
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
/// The gather's lock lists rebuilt (ListClear empties them and clears the marks): skinned entries marked (+ 0x40 bit 0), held entries
/// (+ 0x440 = 1) and extensions (+ 0x4c bit 1) locked (+ 0x448 / + 0x8c, released by DelayPrepareTick), each put on its list.
void GatherLists(u64 d) {
    CallA(At::ListClear, d);
    u32 flags = R<u32>(d + offsetof(DelayedTasks, gather_flags));
    if ((flags & 2) == 0 && R<u32>(d + offsetof(DelayedTasks, sensors.count)) != 0) {
        for (u32 i = 0; i < R<u32>(d + offsetof(DelayedTasks, sensors.count)); ++i) {
            const u64 e = R<u64>(R<u64>(d + offsetof(DelayedTasks, sensors.data)) + 8ll * static_cast<s32>(i));
            if (e == 0) {
                null_entries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            W<u32>(e + offsetof(Sensor, gather_marks), R<u32>(e + offsetof(Sensor, gather_marks)) | 1);
            Push(At::PushSkinned, d + offsetof(DelayedTasks, marked_sensors), e);
        }
        flags = R<u32>(d + offsetof(DelayedTasks, gather_flags));
    }
    if ((flags & 4) == 0 && R<u32>(d + offsetof(DelayedTasks, held.count)) != 0) {
        for (u32 i = 0; i < R<u32>(d + offsetof(DelayedTasks, held.count)); ++i) {
            const u64 e = R<u64>(R<u64>(d + offsetof(DelayedTasks, held.data)) + 8ll * static_cast<s32>(i));
            if (e == 0) {
                null_entries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            W<u32>(e + offsetof(HeldEntry, taken), 1);
            SpinLock(e + offsetof(HeldEntry, lock));
            Push(At::PushHeld, d + offsetof(DelayedTasks, locked_held), e);
        }
        flags = R<u32>(d + offsetof(DelayedTasks, gather_flags));
    }
    if ((flags & 8) == 0 && R<u32>(d + offsetof(DelayedTasks, extensions.count)) != 0) {
        for (u32 i = 0; i < R<u32>(d + offsetof(DelayedTasks, extensions.count)); ++i) {
            const u64 e = R<u64>(R<u64>(d + offsetof(DelayedTasks, extensions.data)) + 8ll * static_cast<s32>(i));
            if (e == 0) {
                null_entries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            W<u32>(e + offsetof(PhysicsExtension, gather_marks), R<u32>(e + offsetof(PhysicsExtension, gather_marks)) | 2);
            SpinLock(e + offsetof(PhysicsExtension, lock));
            Push(At::PushExtension, d + offsetof(DelayedTasks, locked_extensions), e);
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
    check("skinned", d + offsetof(DelayedTasks, marked_sensors), want.skinned, [](u64 e) { return (R<u32>(e + offsetof(Sensor, gather_marks)) & 1) != 0; });
    check("held", d + offsetof(DelayedTasks, locked_held), want.held, [](u64 e) { return R<u32>(e + offsetof(HeldEntry, taken)) == 1 && R<u32>(e + offsetof(HeldEntry, lock)) == 1; });
    check("extensions", d + offsetof(DelayedTasks, locked_extensions), want.extensions, [](u64 e) { return (R<u32>(e + offsetof(PhysicsExtension, gather_marks)) & 2) != 0 && R<u32>(e + offsetof(PhysicsExtension, lock)) == 1; });
    (same ? verify_same : verify_differ).fetch_add(1, std::memory_order_relaxed);
}

// ----- the tasks under the block's spin lock (+ 0x38) -----
/// Task:DelayPostPhysicsComputeFrame: the frame's compute work told (App + 0x48, virtual + 0x18: the block's work + 0x28, 1);
/// then the gather side's lock (+ 0x130) released.
void ComputeFrame(u64 d) {
    SpinLock(d + offsetof(DelayedTasks, tasks_lock));
    Core::AnswerTrace::Ask* ask = nullptr;
    if (Core::AnswerTrace::On()) [[unlikely]] {
        ask = &Core::AnswerTrace::asks[Core::AnswerTrace::ask_count.fetch_add(1) % Core::AnswerTrace::asks.size()];
        ask->end.store(0), ask->ours.store(0), ask->dispatches.store(0), ask->begin.store(Core::AnswerTrace::NowNs());
        Core::AnswerTrace::t_ask = ask;
    }
    const u64 compute = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(compute, offsetof(GraphicsFunctions, compute_work)))(compute, R<u64>(d + offsetof(DelayedTasks, current_view)), 1);
    if (ask != nullptr) [[unlikely]] {
        ask->end.store(Core::AnswerTrace::NowNs());
        Core::AnswerTrace::t_ask = nullptr;
    }
    SpinUnlock(d + offsetof(DelayedTasks, gather_lock));
    SpinUnlock(d + offsetof(DelayedTasks, tasks_lock));
}
/// Task:DelayPostPhysicsCollectComputeResults: one job (CollectJob, its data *(RenderDevice) + 0x2c0, last word 1) made and handed
/// to the pool.
void CollectResults(u64 d) {
    if (Core::AnswerTrace::On()) [[unlikely]] {
        Core::AnswerTrace::collect_at.store(Core::AnswerTrace::NowNs());
    }
    SpinLock(d + offsetof(DelayedTasks, tasks_lock));
    struct alignas(8) Description {
        u64 function;
        u32 kind, pad;
        u64 zero, data;
        u32 one, pad2;
    } description{Global(At::CollectJob), 0, 0, 0, R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, frame_label)), 1, 0};
    const u64 job = CallA(At::NewJob, reinterpret_cast<u64>(&description));
    W<u64>(job + offsetof(JobRecord, payload_functions), Global(At::JobRecordFunctions));
    W<u64>(job + offsetof(JobRecord, group_id), 0);
    const u64 owner = R<u64>(job + offsetof(JobRecord, group));
    W<u64>(job + offsetof(JobRecord, group_id), owner != 0 ? (u64{R<u32>(owner + offsetof(JobGroup, generation))} << 32) | R<u32>(owner + offsetof(JobGroup, index)) : 0);
    SubmitJob(job);
    SpinUnlock(d + offsetof(DelayedTasks, tasks_lock));
}
/// Task:DelayAnimPostPhysicsTick: after the debug wait (+ 0x13c), each extension (+ 0x58, count read once) with + 0x30 set told
/// the late post-physics step (virtual + 0x50, the step time + 0x24), held by a reference meanwhile.
void AnimPost(u64 d) {
    SpinLock(d + offsetof(DelayedTasks, tasks_lock));
    const float step = R<float>(d + offsetof(DelayedTasks, step_time));
    DebugSleep(R<u32>(d + offsetof(DelayedTasks, extension_debug_wait)));
    const u64 data = R<u64>(d + offsetof(DelayedTasks, extensions.data));
    const u32 n = R<u32>(d + offsetof(DelayedTasks, extensions.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(data + 8ull * i);
        if (e == 0) {
            null_entries.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if ((R<u32>(e + offsetof(PhysicsExtension, gather_marks)) & 4) == 0) {
            continue; // issue 37: listed for the query order only (a soldier, LockList); its post-physics step already ran in PostPhysicsTick
        }
        AddRef(e);
        if (R<u32>(e + offsetof(PhysicsExtension, enabled)) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(e, offsetof(PhysicsExtensionFunctions, step)))(e, step);
            anim_calls.fetch_add(1, std::memory_order_relaxed);
        }
        Release(e);
    }
    SpinUnlock(d + offsetof(DelayedTasks, tasks_lock));
}
/// Task:DelayProxyPostPhysicsTick: after the debug wait (+ 0x140), each proxy (+ 0x70, count + 0x78 read again after a call)
/// whose info (+ 0x28) is active (+ 0x24 bit 0) told the late step (virtual + 0x68, the step time + 0x24).
void ProxyPost(u64 d) {
    SpinLock(d + offsetof(DelayedTasks, tasks_lock));
    const float step = R<float>(d + offsetof(DelayedTasks, step_time));
    DebugSleep(R<u32>(d + offsetof(DelayedTasks, proxy_debug_wait)));
    u32 n = R<u32>(d + offsetof(DelayedTasks, proxies.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 p = R<u64>(R<u64>(d + offsetof(DelayedTasks, proxies.data)) + 8ll * static_cast<s32>(i));
        const u64 info = R<u64>(p + offsetof(DelayedProxy, owner));
        if (info != 0 && (R<u8>(info + offsetof(ProxyOwner, state_bits)) & 1) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(p, offsetof(DelayedProxyFunctions, step)))(p, step);
            proxy_calls.fetch_add(1, std::memory_order_relaxed);
            n = R<u32>(d + offsetof(DelayedTasks, proxies.count));
        }
    }
    SpinUnlock(d + offsetof(DelayedTasks, tasks_lock));
}

// The engine's task functions return whatever rax holds (the stack guard); the job runner does not read it. Ours: 1.
template <class F>
u64 Own(std::atomic<u64>& counter, F f) {
    f(Block());
    counter.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}
u64 PS4_SYSV_ABI GatherHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(gather_runs, [](u64 d) {
        if (Verify("delay_gather")) {
            VerifyGather(d);
            return;
        }
        GatherSkins(d);
        GatherLists(d);
    });
}
u64 PS4_SYSV_ABI FrameHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(frame_runs, [](u64 d) { ComputeFrame(d); });
}
u64 PS4_SYSV_ABI CollectHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(collect_runs, [](u64 d) { CollectResults(d); });
}
u64 PS4_SYSV_ABI AnimHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(anim_runs, [](u64 d) { AnimPost(d); });
}
u64 PS4_SYSV_ABI ProxyHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(proxy_runs, [](u64 d) { ProxyPost(d); });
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
    out["engine"] = 0;
    out["verify_gather"] = {{"same", verify_same.load()}, {"differ", verify_differ.load()}};
    std::scoped_lock lock{note_mutex};
    out["first_diff"] = first_diff;
    return out;
}

} // namespace Core::NativePhysicsDelay
