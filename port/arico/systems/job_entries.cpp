// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Hooks around the game's job system.

#include <cstring>
#include <string>
#include "arico/binding/game_addresses.h"
#include "arico/binding/task_graph.h"
#include "arico/systems/native_systems.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/native_hooks.h"
#include "arico/diag/native_timeline.h"
#include "arico/diag/native_test_delay.h"
#include "arico/systems/native_physics_trico.h"
#include "arico/frame/native_frame.h"
#include "arico/frame/native_zpass_gen.h"
#include "arico/binding/game_image.h"
#include "arico/systems/job_entries.h"
#include "arico/systems/lock_list.h"

namespace Core::NativeDraw {

namespace At = Binding::At;
using Binding::TaskNode;
using Binding::TaskGraph;
using Binding::ItemAt;
using Binding::TaskEndsWithOne;

namespace {

// Task manager study. The engine's task manager (one thread) keeps its nodes on a waiting list and a ready list (binding/task_graph.h). Its poll function
// (argument: the manager) moves one node whose dependencies are all finished to the ready list, or sleeps; its dispatch NodeStart(node) starts a node. When a
// dependency counts as finished is the test the poll function itself uses. Both hooks only read and record while a capture runs.
/// Prototype (/test_delay?sched_all=1): the engine's poll, moving EVERY node whose dependencies are finished (same test, same waiting-list order) to
/// the tail of the ready list in one pass. Moved any: the engine's poll (and its yield) is skipped. None: 0, the engine's poll runs as it is (it finds
/// none again and waits on its semaphore or yields). Runs on the task manager's own thread, the only one that touches these lists.
u64 SchedPollAll(u64 m) {
    const auto rd32 = [](u64 address) { return *reinterpret_cast<const volatile u32*>(address); };
    const auto rd64 = [](u64 address) { return *reinterpret_cast<const volatile u64*>(address); };
    const auto wr64 = [](u64 address, u64 value) { *reinterpret_cast<volatile u64*>(address) = value; };
    const bool drops = Core::TestDelay::DropDepsOn();
    const auto vtable_of = [&](u64 object) -> u64 {
        const u64 vt = rd64(object);
        return Binding::IsInGame(vt) ? Binding::GameAddressOf(vt) : 0;
    };
    u32 moved = 0;
    u64 prev = 0;
    u64 node = rd64(m + offsetof(TaskGraph, waiting.first));
    for (u32 guard = 0; node != 0 && guard < 4096; ++guard) {
        const u64 next = rd64(node + offsetof(TaskNode, next));
        const u64 deps = rd64(node + offsetof(TaskNode, dependencies.data));
        const u32 count = rd32(node + offsetof(TaskNode, dependencies.count));
        const auto finished = [&](u64 dep) {
            const u32 pending = rd32(dep + offsetof(TaskNode, pending_jobs));
            return rd32(dep + offsetof(TaskNode, state)) == TaskEndsWithOne ? pending == 1 : pending == 0;
        };
        bool ok = true;
        for (u32 i = 0; ok && i < count; ++i) {
            const u64 dep = rd64(ItemAt<u64>(deps, i));
            if (drops && Core::TestDelay::DropDep(vtable_of(node), vtable_of(dep))) {
                // side by side: wait only for the input's own inputs
                const u64 deps2 = rd64(dep + offsetof(TaskNode, dependencies.data));
                const u32 count2 = rd32(dep + offsetof(TaskNode, dependencies.count));
                for (u32 k = 0; ok && k < count2 && k < 512; ++k) {
                    ok = finished(rd64(ItemAt<u64>(deps2, k)));
                }
                continue;
            }
            ok = finished(dep);
        }
        if (!ok) {
            prev = node;
            node = next;
            continue;
        }
        // unlink (the engine's code: head or predecessor's next; the waiting tail follows)
        if (prev == 0) {
            wr64(m + offsetof(TaskGraph, waiting.first), next);
        } else {
            wr64(prev + offsetof(TaskNode, next), next);
        }
        if (rd64(m + offsetof(TaskGraph, waiting.last)) == node) {
            wr64(m + offsetof(TaskGraph, waiting.last), prev);
        }
        // append to the ready list
        wr64(node + offsetof(TaskNode, next), 0);
        if (rd64(m + offsetof(TaskGraph, ready.last)) == 0) {
            wr64(m + offsetof(TaskGraph, ready.first), node);
        } else {
            wr64(rd64(m + offsetof(TaskGraph, ready.last)) + offsetof(TaskNode, next), node);
        }
        wr64(m + offsetof(TaskGraph, ready.last), node);
        ++moved;
        node = next;
    }
    Core::TestDelay::NoteSchedPoll(moved);
    return moved != 0 ? 1ull << 63 : 0;
}

u64 PS4_SYSV_ABI SchedPoll(u64 manager, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    const bool all = manager != 0 && (Core::TestDelay::SchedAll() || Core::TestDelay::DropDepsOn());
    if (!FrameTimeline::capture_active.load(std::memory_order_relaxed) || manager == 0) {
        return all ? SchedPollAll(manager) : 0;
    }
    const auto rd32 = [](u64 address) { return *reinterpret_cast<const volatile u32*>(address); };
    const auto rd64 = [](u64 address) { return *reinterpret_cast<const volatile u64*>(address); };
    u32 waiting = 0;
    u32 finished = 0;
    u64 first = 0;
    u64 node = rd64(manager + offsetof(TaskGraph, waiting.first));
    for (u32 guard = 0; node != 0 && guard < 1024; ++guard, node = rd64(node + offsetof(TaskNode, next))) {
        ++waiting;
        const u64 deps = rd64(node + offsetof(TaskNode, dependencies.data));
        const u32 count = rd32(node + offsetof(TaskNode, dependencies.count));
        bool ok = true;
        for (u32 i = 0; ok && deps != 0 && i < count && i < 512; ++i) {
            const u64 dep = rd64(ItemAt<u64>(deps, i));
            if (dep == 0) {
                continue;
            }
            const u32 state = rd32(dep + offsetof(TaskNode, state));
            const u32 pending = rd32(dep + offsetof(TaskNode, pending_jobs));
            ok = state == TaskEndsWithOne ? pending == 1 : pending == 0;
        }
        if (ok) {
            ++finished;
            if (first == 0) {
                first = node;
            }
            if (finished <= 6) {
                FrameTimeline::Record(FrameTimeline::SchedNode, node, FrameTimeline::Now(), 1);
            }
        }
    }
    const u64 ready = rd64(manager + offsetof(TaskGraph, ready.first));
    FrameTimeline::Record(FrameTimeline::SchedPoll, u64{waiting} | (u64{finished} << 16) | (u64{ready != 0} << 32), FrameTimeline::Now(), first);
    return all ? SchedPollAll(manager) : 0;
}

u64 PS4_SYSV_ABI SchedDispatch(u64 node, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    if (!FrameTimeline::capture_active.load(std::memory_order_relaxed) || node == 0) {
        return 0;
    }
    const u32 state = *reinterpret_cast<const volatile u32*>(node + offsetof(TaskNode, state));
    const u32 pending = *reinterpret_cast<const volatile u32*>(node + offsetof(TaskNode, pending_jobs));
    const u32 flags = *reinterpret_cast<const volatile u32*>(node + offsetof(TaskNode, flags));
    const u64 now = FrameTimeline::Now();
    FrameTimeline::Record(FrameTimeline::SchedNode, node, now, 2 | (u64{state} << 8) | (u64{pending} << 16) | (u64{flags} << 32));
    // the node is the task object: kind 3 = its vtable (address in the game program) << 8, then kind 4 = each dependency node with its vtable << 8 (fix A cost trace, 2026-11-27)
    const auto vtable_of = [](u64 object) -> u64 {
        if (!IsHeapPointer(object) || (object & 7) != 0) {
            return 0;
        }
        const u64 vt = *reinterpret_cast<const volatile u64*>(object);
        return Binding::IsInGame(vt) ? Binding::GameAddressOf(vt) : 0;
    };
    FrameTimeline::Record(FrameTimeline::SchedNode, node, now, 3 | (vtable_of(node) << 8));
    const u64 deps = *reinterpret_cast<const volatile u64*>(node + offsetof(TaskNode, dependencies.data));
    const u32 count = *reinterpret_cast<const volatile u32*>(node + offsetof(TaskNode, dependencies.count));
    for (u32 i = 0; IsHeapPointer(deps) && i < count && i < 64; ++i) {
        const u64 dep = *reinterpret_cast<const volatile u64*>(ItemAt<u64>(deps, i));
        if (dep != 0) {
            FrameTimeline::Record(FrameTimeline::SchedNode, dep, now, 4 | (vtable_of(dep) << 8));
        }
    }
    return 0;
}

/// B5: the wet simulation (wet system, device context, scene), a virtual of the wet system: a generator behind `TLG_WET_GEN=1` (core/native_zpass_gen.cpp, B5).
u64 PS4_SYSV_ABI WetSim(u64 system, u64 ctx, u64 scene, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    if (NativeZPassGen::WetEnabled() && IsHeapPointer(system) && IsHeapPointer(ctx) && IsHeapPointer(scene)) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("WetSim");
        if (NativeZPassGen::HandleWet(system, ctx, scene, loop_entry)) {
            return 1;
        }
    }
    return 0;
}

/// B4: the GPU instancing loop `InstancingLoopStart(holder, scene)`: a generator behind `TLG_INST_GEN=1` (core/native_zpass_gen.cpp, B4).
u64 PS4_SYSV_ABI InstanceLoop(u64 holder, u64 scene, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a2, (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    if (NativeZPassGen::InstEnabled() && IsHeapPointer(holder) && IsHeapPointer(scene)) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("InstanceLoop");
        if (NativeZPassGen::HandleInst(holder, scene, loop_entry)) {
            return 1;
        }
    }
    return 0;
}

u64 PS4_SYSV_ABI Sr2TricoAnimPost(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g) {
    // A15 Trico: the task body is ours (native_physics_trico.cpp)
    return NativePhysicsTrico::AnimPost(a, b, c, d, e, f, g, 0);
}

/// Mid hook in DelayPrepareTick, right after the game cleared the query lock list (r12 = slot 19): K2 lock list (default)
u64 PS4_SYSV_ABI LockListRefill(Core::GuestHooks::MidContext* c) {
    Guarded([&]() -> u64 { Core::NativeSystems::Sr2EdgeCycle(); return 0; });
    if (IsHeapPointer(c->r12)) {
        Guarded([&]() -> u64 { LockList::AfterListCleared(c->r12); return 0; });
    }
    return 0;
}
/// Right after the scheduler ran a job's callback: the end of an AnimationTick module job (callback CharacterJob, its object at job + 0x40)
void AnimJobEnded(u64 job) {
    (void)job;
    LockList::t_ext = 0; // a job ended on this thread
}
/// Mid hooks AnimJobDone and AnimJobDonePrio (r12 = the job), in the engine's own job run
u64 PS4_SYSV_ABI AnimJobDone(Core::GuestHooks::MidContext* c) {
    AnimJobEnded(c->r12);
    return 0;
}

/// Mid hook at the entry of a character animation extension's AnimationTick job (slot 9): the extension whose job runs on this thread
u64 PS4_SYSV_ABI K2TaskObject(Core::GuestHooks::MidContext* c) {
    if (IsHeapPointer(c->rdi) && Binding::GameAddressOf(Rd<u64>(c->rdi, offsetof(Binding::CountedObject, functions))) == At::TaskObjectFunctions) {
        LockList::t_ext = c->rdi;
    }
    return 0;
}

/// Mid hook at the entry of RenderDev::WaitRender (a function of the render device: waits once while the render thread's busy flag
/// is set, i.e. until that thread has finished recording the frame it took).
u64 PS4_SYSV_ABI WaitRenderChain(Core::GuestHooks::MidContext* c) {
    (void)c;
    // Worker index 1 of Engine_WorkerThreadMain (its only caller) waits for ps4render before every job, a PS4 core share
    // (ps4render pinned to core 0, workers 0-3 share cores 0-3); no data is guarded. The wait returns at once (continues at the lone `ret` at RenderWaitReturn).
    return Binding::InGame(At::RenderWaitReturn);
}
/// Mid hook at the entry of the scheduler's enqueue (scheduler, job): with our own workers the job goes to them, not on the game's rings
u64 PS4_SYSV_ABI JobEnqueue(Core::GuestHooks::MidContext* c) {
    return NativeFrame::PostJob(c->rdi, c->rsi) ? Binding::InGame(At::JobQueuedReturn) : 0;
}
u64 PS4_SYSV_ABI K2RegisterB(u64, u64, u64, u64, u64, u64, u64) {
    Guarded([&]() -> u64 { LockList::Registered(); return 0; });
    return 0;
}
u64 PS4_SYSV_ABI K2RegisterC(u64, u64, u64, u64, u64, u64, u64) {
    Guarded([&]() -> u64 { LockList::Registered(); return 0; });
    return 0;
}

} // namespace

void JobCallbackDone(u64 job) {
    AnimJobEnded(job);
}

u64 FindJobHandler(const std::string& name) {
    if (name == "sr2_trico_anim_post") {
        return reinterpret_cast<u64>(&Sr2TricoAnimPost);
    }
    if (name == "job_enqueue") {
        return reinterpret_cast<u64>(&JobEnqueue);
    }
    if (name == "k2_register_b") {
        return reinterpret_cast<u64>(&K2RegisterB);
    }
    if (name == "k2_register_c") {
        return reinterpret_cast<u64>(&K2RegisterC);
    }
    if (name == "anim_job_done") {
        return reinterpret_cast<u64>(&AnimJobDone);
    }
    if (name == "wait_render_chain") {
        return reinterpret_cast<u64>(&WaitRenderChain);
    }
    if (name == "lock_list_refill") {
        return reinterpret_cast<u64>(&LockListRefill);
    }
    if (name == "k2_task_object") {
        return reinterpret_cast<u64>(&K2TaskObject);
    }
    if (name == "instance_loop") {
        return reinterpret_cast<u64>(&InstanceLoop);
    }
    if (name == "wet_sim") {
        return reinterpret_cast<u64>(&WetSim);
    }
    if (name == "sched_poll") {
        return reinterpret_cast<u64>(&SchedPoll);
    }
    if (name == "sched_dispatch") {
        return reinterpret_cast<u64>(&SchedDispatch);
    }
    return 0;
}

} // namespace Core::NativeDraw
