// SPDX-License-Identifier: GPL-2.0-or-later
// See native_frame.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include <chrono>
#include <unordered_map>
#include "arico/binding/native_guest.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/startup_objects.h"
#include "arico/binding/allocator.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/config_reader.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/frame_record.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_state.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/job.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/sound_manager.h"
#include "arico/binding/task_graph.h"
#include "arico/diag/switch_reader.h"
#include "platform/native_intrin.h"
#include "platform/core/libraries/kernel/lock_retry.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/native_c_path.h"
#include "arico/binding/game_image.h"
#include "arico/systems/job_entries.h"
#include "arico/frame/native_frame.h"
#include "arico/systems/native_ai.h"
#include "arico/diag/native_test_delay.h"
#include "arico/frame/native_render_scene.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/object_functions.h"
#include "arico/binding/system_functions.h"
#include "arico/device/frame_features.h"
#include "platform/settings/engine_preset.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NativeFrame {
using namespace Core::Binding;
namespace {

using NativeGuest::CallA;
using NativeGuest::Global;
using NativeGuest::GuestTcb;
using NativeGuest::R;
using NativeGuest::Vcall;
using NativeGuest::W;

std::atomic<u64> graph_runs{0}, graph_nodes{0}, graph_ran{0}, graph_polls{0}, graph_failed{0};

void Call1(u64 address, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(address))(a);
}
void CallSlot(u64 object, u64 slot) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, slot))(object);
}

std::atomic<u64> main_frames{0};
std::atomic<u64> worker_threads{0}, worker_jobs{0}, worker_blocked{0}, worker_idles{0}, worker_exits{0};
/// CPU census (/test_delay?job_times=1): per job callback (job + 8) and the first word of its record (job + 0x30): runs, ns; the loop's own time
struct JobTime {
    u64 runs = 0, ns = 0, max_ns = 0, blocked = 0;
};
std::mutex job_time_lock;
std::unordered_map<u64, JobTime> job_times; ///< key: callback << 0 ^ record word hash (both kept in job_time_keys)
std::unordered_map<u64, std::pair<u64, u64>> job_time_keys;
std::unordered_map<u64, std::string> job_task_names; ///< task run function -> name
/// Blocked-job watcher (TEST, off: TLG_JOB_BLOCKED_SLEEP=1; measured 2026-12-02: worker CPU -10 %, fps 126 -> 101 heaviest, 125 -> 109 spears: the
/// sleepers' wake-up is too slow for the animation jobs' release on the chain; the engine's re-picking stays the default): when only parked jobs are left,
/// one worker watches them (re-picks as before) and the others sleep on the job semaphore as idle workers do; the watcher wakes sleepers when it leaves
/// to run a job while parked jobs remain, so a released job never waits for a running one.
std::atomic<bool> g_blocked_watch{false};
std::atomic<s32> g_blocked_sleepers{0};
std::atomic<u64> c_watch_takes{0}, c_blocked_sleeps{0}, c_watch_wakes{0};
/// With the integrated engine preset it is on: there the processor and the graphics chip share their power (engine_preset.h).
bool JobSpinLegacy() { // true = the engine's re-picking
    return !Core::EnginePreset::WorkersSleep();
}
std::atomic<u64> jt_loop_ns{0}, jt_sleep_ns{0}, jt_job_ns{0}, jt_nap_ns{0}, jt_naps{0};
thread_local bool t_jt_worker = false;
u64 JtNow() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
void JtNote(u64 callback, u64 word, u64 ns, bool was_blocked) {
    const u64 key = callback * 0x9e3779b97f4a7c15ull ^ word;
    std::scoped_lock lock{job_time_lock};
    JobTime& t = job_times[key];
    job_time_keys[key] = {callback, word};
    if (was_blocked) {
        ++t.blocked;
        return;
    }
    ++t.runs, t.ns += ns, t.max_ns = std::max(t.max_ns, ns);
}

/// The engine's short sleep: a one-shot timer on the thread's own sleep queue (TCB - 0x28), waited with a `usec` timeout; usleep when no timer.
void Nap(u64 tcb, s64 nsec, u32 usec) {
    const bool jt = t_jt_worker && Core::TestDelay::JobTimesOn();
    const u64 n0 = jt ? JtNow() : 0;
    struct NapTime {
        bool on;
        u64 t0;
        ~NapTime() {
            if (on) {
                jt_nap_ns.fetch_add(JtNow() - t0, std::memory_order_relaxed);
                jt_naps.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } nap_time{jt, n0};
    struct {
        s64 sec, nsec;
    } when{0, nsec};
    u32 timeout = usec;
    const u64 queue = R<u64>(NativeGuest::ThreadSleepQueuePlace(tcb));
    if (static_cast<s32>(CallA(At::AddTimerEvent, queue, u64{0}, reinterpret_cast<u64>(&when), u64{0})) == 0) {
        alignas(16) u8 event[64] = {};
        u32 got = 0;
        if (static_cast<s32>(CallA(At::WaitEqueue, queue, reinterpret_cast<u64>(event), u64{1}, reinterpret_cast<u64>(&got),
                                   reinterpret_cast<u64>(&timeout))) != 0) {
            CallA(At::DeleteTimerEvent, queue, u64{0});
        }
    } else {
        CallA(At::Usleep, u64{usec});
    }
}
/// One of the job system's job rings: entries at + 0, size (a power of two) + 8, read + 0xc, write + 0x10, spin lock + 0x14.
struct Ring {
    u64 base;
    std::atomic_ref<u32> Lock() const {
        return std::atomic_ref<u32>(*reinterpret_cast<u32*>(base + offsetof(JobRing, lock)));
    }
    void Acquire(u64 tcb) const {
        for (u32 free = 0; !Lock().compare_exchange_strong(free, 1); free = 0) {
            Nap(tcb, 100000, 1);
        }
    }
    void ReleaseLock() const {
        u32 held = 1;
        Lock().compare_exchange_strong(held, 0);
    }
    bool Pop(u64 tcb, u64& job) const {
        Acquire(tcb);
        const u32 read = R<u32>(base + offsetof(JobRing, read_index));
        const bool got = read != R<u32>(base + offsetof(JobRing, write_index));
        if (got) {
            W<u32>(base + offsetof(JobRing, read_index), read + 1);
            job = R<u64>(R<u64>(base) + 8ull * static_cast<s32>((R<u32>(base + offsetof(JobRing, size)) - 1) & read));
        }
        ReleaseLock();
        return got;
    }
};
} // namespace

u64 PS4_SYSV_ABI TaskGraphRun(u64 manager, u64 flag_a, u64 flag_b, u64, u64, u64, u64, u64) {
    const u32 a = static_cast<u32>(flag_a), b = static_cast<u32>(flag_b);
    const u32 nodes = R<u32>(manager + offsetof(TaskGraph, nodes.count));
    for (u32 i = 0; i < nodes; ++i) {
        const u64 node = R<u64>(R<u64>(manager + offsetof(TaskGraph, nodes.data)) + 8ull * static_cast<s32>(i));
        W<u32>(node + offsetof(TaskNode, state), 0);
        if (b == 0) {
            W<u32>(node + offsetof(TaskNode, ran_well), 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::NodeAnnounce))(manager, node);
    }
    u32 all_ok = 1;
    for (;;) {
        u64 node = R<u64>(manager + offsetof(TaskGraph, ready.first));
        while (node == 0 && R<u64>(manager + offsetof(TaskGraph, waiting.first)) != 0) { // nothing ready, nodes still waiting: the manager polls
            CallSlot(manager, offsetof(TaskGraphFunctions, poll_waiting));
            graph_polls.fetch_add(1, std::memory_order_relaxed);
            node = R<u64>(manager + offsetof(TaskGraph, ready.first));
        }
        if (node == 0) {
            break;
        }
        W<u64>(manager + offsetof(TaskGraph, ready.first), R<u64>(node + offsetof(TaskNode, next)));
        W<u64>(node + offsetof(TaskNode, next), 0);
        if (R<u64>(manager + offsetof(TaskGraph, ready.first)) == 0) {
            W<u64>(manager + offsetof(TaskGraph, ready.last), 0);
        }
        Call1(At::NodeStart, node);
        if (R<u32>(node + offsetof(TaskNode, ran_well)) == 0) {
            const u32 ran = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32)>(Vcall(node, offsetof(TaskNodeFunctions, run)))(node, a, b)) != 0 ? 1u : 0u;
            all_ok &= ran;
            W<u32>(node + offsetof(TaskNode, ran_well), ran);
            graph_ran.fetch_add(1, std::memory_order_relaxed);
            if (ran == 0) {
                graph_failed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        W<u64>(NativeGuest::ThreadJobOwnerPlace(), 0); // no current task on this thread
        W<u32>(node + offsetof(TaskNode, state), TaskDone);
        Call1(At::NodeRelease, node + offsetof(TaskNode, completion));
        if ((R<u8>(node + offsetof(TaskNode, flags)) & 6) == 0) {
            if (const u64 tail = R<u64>(manager + offsetof(TaskGraph, done.last)); tail != 0) {
                W<u64>(tail + offsetof(TaskNode, next), node);
            } else {
                W<u64>(manager + offsetof(TaskGraph, done.first), node);
            }
            W<u64>(manager + offsetof(TaskGraph, done.last), node);
            W<u64>(node + offsetof(TaskNode, next), 0);
        }
        graph_nodes.fetch_add(1, std::memory_order_relaxed);
    }
    while (R<u64>(manager + offsetof(TaskGraph, done.first)) != 0) { // the done list drained
        CallSlot(manager, offsetof(TaskGraphFunctions, take_done));
    }
    Call1(At::GraphFinish, manager);
    graph_runs.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | all_ok;
}

bool PostJob(u64 system, u64 job) {
    if (!NewEngine::On() || system != R<u64>(Global(At::JobSystem))) {
        return false;
    }
    NewEngine::Workers::Post(job);
    return true;
}

u64 PS4_SYSV_ABI WorkerMain(u64 start, u64, u64, u64, u64, u64, u64, u64) {
    const u64 tcb = GuestTcb();
    CallA(At::CreateEqueue, NativeGuest::ThreadSleepQueuePlace(tcb), Global(At::SleepQueueName));
    u64 system;
    while ((system = R<u64>(Global(At::JobSystem))) == 0) { // the job system not made yet
        Nap(tcb, 1000000, 1000);
    }
    if (NewEngine::On()) { // the game lets a worker in with the signal every posted job gives; our queues give none: in with the first job
        while (!NewEngine::Workers::Begun() && R<u32>(system + offsetof(JobPoolRecord, quit_wanted)) == 0) {
            Nap(tcb, 1000000, 1000);
        }
    } else {
        CallA(At::WaitSema, R<u64>(system + offsetof(JobPoolRecord, work_semaphore)), u64{1}, u64{0});
    }
    W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), R<u64>(Global(At::Allocators)));
    const s32 kind = R<s32>(start + offsetof(WorkerStart, kind));
    W<s32>(NativeGuest::ThreadKindPlace(tcb), kind);
    CallA(At::Srand, u64{static_cast<u32>(start) * 0x3f1u});
    if (const u64 on_start = R<u64>(system + offsetof(JobPoolRecord, on_worker_start)); on_start != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(on_start)(CallA(At::ThreadSelf), static_cast<u64>(static_cast<s64>(kind)));
    }
    std::atomic_ref<s32> awake(*reinterpret_cast<s32*>(system + offsetof(JobPoolRecord, awake_workers)));
    awake.fetch_add(1);
    worker_threads.fetch_add(1, std::memory_order_relaxed);
    if (NewEngine::On()) { // the new engine's loop in place of this one
        NewEngine::Workers::Loop(system, tcb, kind);
        awake.fetch_sub(1);
        if (const u64 on_exit = R<u64>(system + offsetof(JobPoolRecord, on_worker_exit)); on_exit != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(on_exit)(CallA(At::ThreadSelf));
        }
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + offsetof(JobPoolRecord, running_workers))).fetch_sub(1);
        CallA(At::DeleteEqueue, R<u64>(NativeGuest::ThreadSleepQueuePlace(tcb)));
        worker_exits.fetch_add(1, std::memory_order_relaxed);
        return 1ull << 63;
    }
    const Ring main_ring{system + offsetof(JobPoolRecord, main_ring)}, second{system + offsetof(JobPoolRecord, second_ring)}, third{system + offsetof(JobPoolRecord, third_ring)}, blocked{system + offsetof(JobPoolRecord, blocked_ring)};
    bool take_blocked = true;
    bool watching = false; // this worker is the blocked-job watcher
    const auto blocked_left = [&] { return static_cast<s32>(R<u32>(blocked.base + offsetof(JobRing, write_index)) - R<u32>(blocked.base + offsetof(JobRing, read_index))); }; // a racy read: a hint only
    const auto leave_watch = [&] {
        if (!watching) {
            return;
        }
        watching = false;
        g_blocked_watch.store(false, std::memory_order_seq_cst);
        if (const s32 left = blocked_left(); left > 0) { // parked jobs remain: wake sleepers (one of them takes the watch)
            const s32 wake = std::min(left, g_blocked_sleepers.load(std::memory_order_seq_cst));
            if (wake > 0) {
                CallA(At::SignalSema, R<u64>(system + offsetof(JobPoolRecord, work_semaphore)), static_cast<u64>(wake));
                c_watch_wakes.fetch_add(static_cast<u64>(wake), std::memory_order_relaxed);
            }
        }
    };
    t_jt_worker = true;
    u64 jt_mark = 0;
    for (;;) {
        const bool jt = Core::TestDelay::JobTimesOn();
        if (jt) {
            const u64 now = JtNow();
            if (jt_mark != 0) {
                jt_loop_ns.fetch_add(now - jt_mark, std::memory_order_relaxed);
            }
            jt_mark = now;
        } else {
            jt_mark = 0;
        }
        if (kind == 7) { // a sync point with the holder of the app's recursive lock (app + 0x100: mutex + 0x170, owner + 0x178, depth + 0x180)
            const u64 lock = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, sound_manager));
            const u64 self = CallA(At::ThreadSelf);
            if (R<u64>(lock + offsetof(SoundManager, lock.holder)) != self) {
                CallA(At::MutexLock, lock + offsetof(SoundManager, lock));
                W<u64>(lock + offsetof(SoundManager, lock.holder), self);
            }
            W<s32>(lock + offsetof(SoundManager, lock.depth), R<s32>(lock + offsetof(SoundManager, lock.depth)) + 1);
            W<u32>(lock + offsetof(SoundManager, lock_wanted), 1);
            const u64 again = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, sound_manager));
            W<u32>(again + offsetof(SoundManager, lock_wanted), 0);
            W<s32>(again + offsetof(SoundManager, lock.depth), R<s32>(again + offsetof(SoundManager, lock.depth)) - 1);
            if (R<s32>(again + offsetof(SoundManager, lock.depth)) == 0) {
                W<u64>(again + offsetof(SoundManager, lock.holder), 0);
                CallA(At::MutexUnlock, again + offsetof(SoundManager, lock));
            }
        } else if (kind == 1) {
            const u64 object = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(GraphicsOwnerFunctions, step)))(object);
        }
        u64 job = 0;
        bool got = kind < 6 && main_ring.Pop(tcb, job);
        if (!got) {
            got = (take_blocked && blocked.Pop(tcb, job)) || second.Pop(tcb, job) || third.Pop(tcb, job) || main_ring.Pop(tcb, job);
        }
        if (got) {
            const u64 sync = R<u64>(job + offsetof(JobRecord, sync_word));
            if (sync != 0 && (R<u32>(sync) & R<u32>(job + offsetof(JobRecord, sync_mask))) != 0) { // still waiting on its sync word: parked on the blocked ring
                blocked.Acquire(tcb);
                const u32 write = R<u32>(blocked.base + offsetof(JobRing, write_index)), size = R<u32>(blocked.base + offsetof(JobRing, size));
                if (static_cast<s32>(write - R<u32>(blocked.base + offsetof(JobRing, read_index))) < static_cast<s32>(size)) {
                    W<u32>(blocked.base + offsetof(JobRing, write_index), write + 1);
                    W<u64>(R<u64>(blocked.base) + 8ull * static_cast<s32>((size - 1) & write), job);
                }
                blocked.ReleaseLock();
                take_blocked = false;
                worker_blocked.fetch_add(1, std::memory_order_relaxed);
                if (jt) {
                    JtNote(R<u64>(job + offsetof(JobRecord, callback)), R<u64>(job + offsetof(JobRecord, payload_functions)), 0, true);
                }
                continue;
            }
            leave_watch();
            W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), 0);
            const u64 jt_cb = jt ? R<u64>(job + offsetof(JobRecord, callback)) : 0, jt_word = jt ? R<u64>(job + offsetof(JobRecord, payload_functions)) : 0;
            const u64 j0 = jt ? JtNow() : 0;
            if (static_cast<s32>(CallA(At::RunJob, system, job)) != 0) {
                CallA(At::SignalSema, R<u64>(system + offsetof(JobPoolRecord, idle_semaphore)), u64{1});
            }
            if (jt) {
                const u64 dt = JtNow() - j0;
                jt_job_ns.fetch_add(dt, std::memory_order_relaxed);
                std::string task_name;
                if (const u64 run = NativeAi::TakeTaskRun(&task_name); run != 0) { // a task run by the scheduler's run step: keyed by the task's run function
                    {
                        std::scoped_lock lock{job_time_lock};
                        if (!task_name.empty()) {
                            job_task_names.try_emplace(run, task_name);
                        }
                    }
                    JtNote(jt_cb, run | (1ull << 62), dt, false);
                } else {
                    JtNote(jt_cb, jt_word, dt, false);
                }
            }
            worker_jobs.fetch_add(1, std::memory_order_relaxed);
        } else if (take_blocked) { // nothing to do: asleep until work is posted
            leave_watch();
            awake.fetch_sub(1);
            CallA(At::SignalSema, R<u64>(system + offsetof(JobPoolRecord, idle_semaphore)), u64{1});
            const u64 s0 = jt ? JtNow() : 0;
            CallA(At::WaitSema, R<u64>(system + offsetof(JobPoolRecord, work_semaphore)), u64{1}, u64{0});
            if (jt) {
                jt_sleep_ns.fetch_add(JtNow() - s0, std::memory_order_relaxed);
            }
            awake.fetch_add(1);
            worker_idles.fetch_add(1, std::memory_order_relaxed);
        } else if (!JobSpinLegacy()) { // this pass parked a job and found nothing else: only parked jobs are left
            bool free = false;
            if (watching || g_blocked_watch.compare_exchange_strong(free, true, std::memory_order_acq_rel)) {
                if (!watching) {
                    watching = true;
                    c_watch_takes.fetch_add(1, std::memory_order_relaxed);
                }
                for (int i = 0; i < 32; ++i) {
                    _mm_pause();
                }
            } else if (g_blocked_sleepers.fetch_add(1, std::memory_order_seq_cst), !g_blocked_watch.load(std::memory_order_seq_cst)) {
                g_blocked_sleepers.fetch_sub(1, std::memory_order_seq_cst); // the watcher left meanwhile: try again (never asleep with nobody watching)
            } else { // another worker watches: asleep as an idle worker until work is posted or the watcher wakes us (registered above, before the check)
                awake.fetch_sub(1);
                CallA(At::SignalSema, R<u64>(system + offsetof(JobPoolRecord, idle_semaphore)), u64{1});
                const u64 s0 = jt ? JtNow() : 0;
                CallA(At::WaitSema, R<u64>(system + offsetof(JobPoolRecord, work_semaphore)), u64{1}, u64{0});
                if (jt) {
                    jt_sleep_ns.fetch_add(JtNow() - s0, std::memory_order_relaxed);
                }
                awake.fetch_add(1);
                g_blocked_sleepers.fetch_sub(1, std::memory_order_seq_cst);
                c_blocked_sleeps.fetch_add(1, std::memory_order_relaxed);
            }
        }
        take_blocked = true;
        if (R<u32>(system + offsetof(JobPoolRecord, quit_wanted)) != 0) {
            break;
        }
    }
    leave_watch();
    awake.fetch_sub(1);
    if (const u64 on_exit = R<u64>(system + offsetof(JobPoolRecord, on_worker_exit)); on_exit != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(on_exit)(CallA(At::ThreadSelf));
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + offsetof(JobPoolRecord, running_workers))).fetch_sub(1);
    CallA(At::DeleteEqueue, R<u64>(NativeGuest::ThreadSleepQueuePlace(tcb)));
    worker_exits.fetch_add(1, std::memory_order_relaxed);
    return 1ull << 63; // the thread entry returns 0: the thread ends as after the engine's scePthreadExit(0)
}

namespace {
/// A16c's loop body (shared by the mid hook in the engine's app run and our own app run, A16 rest): returns when the app quits.
void LoopBody(u64 app, u64 tcb) {
    using Fn1 = u64(PS4_SYSV_ABI*)(u64);
    // the object manager's recursive lock: mutex + 0x201028, owner thread + 0x201030, depth + 0x201038
    const auto lock_objects = [] {
        const u64 m = R<u64>(Global(At::ObjectManager));
        const u64 self = CallA(At::ThreadSelf);
        if (R<u64>(m + offsetof(ClassRegistry, lock.holder)) != self) {
            CallA(At::MutexLock, m + offsetof(ClassRegistry, lock));
            W<u64>(m + offsetof(ClassRegistry, lock.holder), self);
        }
        W<s32>(m + offsetof(ClassRegistry, lock.depth), R<s32>(m + offsetof(ClassRegistry, lock.depth)) + 1);
    };
    const auto unlock_objects = [] {
        const u64 m = R<u64>(Global(At::ObjectManager));
        W<s32>(m + offsetof(ClassRegistry, lock.depth), R<s32>(m + offsetof(ClassRegistry, lock.depth)) - 1);
        if (R<s32>(m + offsetof(ClassRegistry, lock.depth)) == 0) {
            W<u64>(m + offsetof(ClassRegistry, lock.holder), 0);
            CallA(At::MutexUnlock, m + offsetof(ClassRegistry, lock));
        }
    };
    const auto release_target = [](u64 target) { // a ring target in state 1 or 2: its fill reset, marked dirty
        if (target != 0 && R<u32>(target + offsetof(GpuBufferObject, kind)) - 1u < 2u) {
            W<u32>(target + offsetof(GpuBufferObject, used_count), 0);
            W<u8>(target + offsetof(GpuBufferObject, state_bits), R<u8>(target + offsetof(GpuBufferObject, state_bits)) | 2);
        }
    };
    // runs while the app is not quitting (+ 0x1f8) or a restart is pending (+ 0x1c8)
    while (R<u32>(app + offsetof(GameApp, exit_wanted)) == 0 || R<u32>(app + offsetof(GameApp, restart_wanted)) != 0) {
        Core::Device::Markers().TickStart(); // a low-latency mode waits here, before input is read
        Core::TestDelay::NoteTick(); // decoupling stage 1: one simulation tick
        NativeRenderScene::SampleObjectListAtTick(Core::TestDelay::Twin()); // stage 2 census
        // objects: gathered, each marked for this frame (+ 0x16 bit 1), updated; the manager's "changed" flag cleared
        const u64 manager = R<u64>(Global(At::ObjectManager));
        W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), 0);
        const u64 list = manager + offsetof(ClassRegistry, live_objects);
        CallA(At::ObjectsGather, list);
        const s32 objects = R<s32>(manager + offsetof(ClassRegistry, live_objects.count));
        for (s32 i = 0; i < objects; ++i) {
            const u64 object = R<u64>(R<u64>(list) + 8ull * i);
            W<u16>(object + offsetof(SceneNode, state_bits), R<u16>(object + offsetof(SceneNode, state_bits)) | 2);
        }
        CallA(At::ObjectsUpdate, list, u64{0});
        {
            u32 one = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(manager + offsetof(ClassRegistry, live_objects.lock))).compare_exchange_strong(one, 0);
        }
        // the world step under the object lock (a 2000 us budget unless app + 0x50 + 0x104 says unbounded)
        lock_objects();
        const u64 budget = R<u32>(R<u64>(app + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, world_step_unbounded)) == 0 ? 2000 : 0;
        W<u32>(app + offsetof(GameApp, world_step_result), static_cast<u32>(CallA(At::WorldStep, budget)));
        unlock_objects();
        CallA(At::FrameEvents, u64{0});
        if (R<u32>(app + offsetof(GameApp, restart_wanted)) != 0 && R<u32>(R<u64>(app + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, still_loading)) == 0) { // restart done
            W<u32>(app + offsetof(GameApp, restart_wanted), 0);
            W<u32>(R<u64>(app + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, mode_bits), R<u32>(R<u64>(app + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, mode_bits)) & ~4u);
        }
        // the app's pending callbacks {function, argument} at + 8 (count + 0x10): one returning non-zero is done and removed
        u32 limit = R<u32>(app + offsetof(GameApp, pending_callbacks.count));
        u32 left = 0;
        for (u32 i = 0; i < limit;) {
            const u64 entries = R<u64>(app + offsetof(GameApp, pending_callbacks.data));
            const u64 entry = entries + sizeof(PendingCallback) * static_cast<s32>(i);
            if (static_cast<s32>(reinterpret_cast<Fn1>(R<u64>(entry))(R<u64>(entry + offsetof(PendingCallback, argument)))) == 0) {
                ++i;
                left = R<u32>(app + offsetof(GameApp, pending_callbacks.count));
                continue;
            }
            const u32 count = R<u32>(app + offsetof(GameApp, pending_callbacks.count));
            CallA(At::Memmove, entry, entry + sizeof(PendingCallback), u64{(count - i) * 16u - 16u});
            --limit;
            W<u32>(app + offsetof(GameApp, pending_callbacks.count), count - 1);
            left = count - 1;
        }
        W<u32>(app + offsetof(GameApp, callbacks_waiting), left != 0 ? 1u : 0u);
        W<u32>(app + offsetof(GameApp, frame_number), R<u32>(app + offsetof(GameApp, frame_number)) + 1);
        if (const u64 debug = R<u64>(app + offsetof(GameApp, debug_manager)); debug != 0 && (R<u8>(debug + offsetof(DebugManager, state_bits)) & 2) != 0) {
            CallA(At::PrintLog, u64{0}, Global(At::DebugFrameFormat));
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(app, offsetof(AppFunctions, update_frame)))(app); // the frame's update
        Core::Device::Markers().TickEnd();
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(app, offsetof(AppFunctions, draw_frame)))(app); // and its render submission
        // flip the app's two frame records (+ 0x68 / + 0x70 by + 0x8c), the new one current
        const u64 a = R<u64>(Global(At::App));
        const u32 index = 1 - R<u32>(a + offsetof(GameApp, frame_index));
        W<u32>(a + offsetof(GameApp, frame_index), index);
        const u64 frame = R<u64>(a + 8ull * index + offsetof(GameApp, frame_records));
        W<u64>(Global(At::CurrentFrame), frame);
        const u64 targets = R<u64>(frame + offsetof(FrameRecord, buffers));
        const u64 colour = R<u64>(targets + offsetof(GpuBuffers, vertex_object));
        const u32 per = R<u32>(colour + offsetof(GpuBufferObject, memory_size)) / R<u32>(colour + offsetof(GpuBufferObject, stride));
        const float fill = static_cast<float>(R<u32>(colour + offsetof(GpuBufferObject, used_count))) / static_cast<float>(per);
        W<float>(frame + offsetof(FrameRecord, vertex_fill), fill);
        // (the engine reloads the TCB from its frame here: the same value)
        release_target(colour);
        release_target(R<u64>(targets + offsetof(GpuBuffers, index_object)));
        release_target(R<u64>(targets + offsetof(GpuBuffers, other_object)));
        W<u32>(frame + offsetof(FrameRecord, cleared_word), 0);
        W<u32>(frame + offsetof(FrameRecord, set_word), 0xffffffffu);
        W<u32>(Global(At::SceneSlotGroup), (R<u32>(Global(At::SceneSlotGroup)) + 1) % 3);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(app, offsetof(AppFunctions, end_frame)))(app); // end of frame
        CallA(At::ReadTsc);
        main_frames.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(R<u64>(app + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, cleared_word), 0);
}
} // namespace

void NoteStartup(u64 app, u64 tcb, bool ours);

u64 PS4_SYSV_ABI MainLoop(GuestHooks::MidContext* c) {
    NoteStartup(c->r12, c->r13, false); // the engine's start-up ran: its result noted for the cross-run check
    LoopBody(c->r12, c->r13);
    return Global(At::ShutdownPath); // the engine's shutdown path
}

// ---- A16 rest: the job system's calls (new group NewJobGroup, new job NewJob, submit SubmitJob, run RunJob) ----
namespace {
std::atomic<u64> job_groups{0}, job_made{0}, job_submits{0}, job_submit_skipped{0}, job_runs{0}, job_runs_raised{0}, job_pool_waits{0};
std::atomic<u64> jv_same{0}, jv_differ{0};
std::mutex jv_lock;
std::string jv_first;

/// TLG_VKB_FRAME_VERIFY=jobs: the engine's calls run; their results and the fields they write are compared with ours.
bool VerifyOn(std::string_view part) {
    static const std::string on = std::string(Core::Diag::Text("TLG_VKB_FRAME_VERIFY", ""));
    return on.find(part) != std::string::npos;
}
void JvNote(bool same, const std::string& text) {
    (same ? jv_same : jv_differ).fetch_add(1, std::memory_order_relaxed);
    if (!same) {
        std::scoped_lock lock(jv_lock);
        if (jv_first.empty()) {
            jv_first = text;
        }
    }
}
/// A pop from one of the system's pools (the free jobs at + 0xb8, the free groups at + 0xd0: Ring layout), waiting 100 us at a time while it is empty.
u64 PopPool(u64 tcb, u64 ring) {
    const Ring pool{ring};
    u64 item = 0;
    while (!pool.Pop(tcb, item) || item == 0) {
        item = 0;
        job_pool_waits.fetch_add(1, std::memory_order_relaxed);
        const Libraries::Kernel::LockRetry::FullSleep not_a_lock;
        Nap(tcb, 100000, 1);
    }
    return item;
}
/// The engine's spin lock on a word: 0 -> 1, a 100 us nap between tries.
void SpinLock(u64 tcb, u64 word) {
    for (u32 free = 0; !std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(free, 1); free = 0) {
        Nap(tcb, 100000, 1);
    }
}
void SpinUnlock(u64 word) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(held, 0);
}
/// The job record a new job gets from its description {callback, u32 kind, signal group entry, sync word, u32 mask}: owner task + 0, callback + 8,
/// signal + 0x10, sync + 0x18, mask + 0x20, kind + 0x24, references + 0x28 = 1. The owner is the running task (TCB - 0x18) unless kind & 0xd.
struct JobFields {
    u64 owner, callback, signal, sync;
    u32 mask, kind;
};
JobFields FieldsOf(u64 desc, u64 tcb) {
    JobFields f{};
    f.owner = (R<u8>(desc + offsetof(JobDescription, kind)) & 0xd) == 0 ? R<u64>(NativeGuest::ThreadJobOwnerPlace(tcb)) : 0;
    f.callback = R<u64>(desc);
    f.kind = R<u32>(desc + offsetof(JobDescription, kind));
    f.signal = R<u64>(desc + offsetof(JobDescription, signal_group));
    f.sync = R<u64>(desc + offsetof(JobDescription, sync_word));
    f.mask = R<u32>(desc + offsetof(JobDescription, sync_mask));
    return f;
}
bool SameFields(u64 job, const JobFields& f) {
    return R<u64>(job) == f.owner && R<u64>(job + offsetof(JobRecord, callback)) == f.callback && R<u32>(job + offsetof(JobRecord, kind)) == f.kind && R<u64>(job + offsetof(JobRecord, group)) == f.signal &&
           R<u64>(job + offsetof(JobRecord, sync_word)) == f.sync && R<u32>(job + offsetof(JobRecord, sync_mask)) == f.mask;
}
template <class... A>
u64 CallOriginal(const char* name, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(GuestHooks::OriginalEntry(name))(a...);
}
} // namespace

u64 PS4_SYSV_ABI JobNewGroup(u64, u64, u64, u64, u64, u64, u64, u64) {
    // NewJobGroup: a free group from the system's pool (+ 0xd0 ring, lock + 0xe4); its handle = generation (+ 0x1c, kept in 1..0x7fffffff by the release)
    // << 32 | index (+ 0x20), so bit 63 is never set.
    const u64 tcb = GuestTcb();
    const u64 system = R<u64>(Global(At::JobSystem));
    if (VerifyOn("jobs")) {
        const u64 handle = CallOriginal("JobNewGroup");
        const u64 entry = R<u64>(system + offsetof(JobPoolRecord, groups)) + sizeof(JobGroup) * static_cast<s32>(static_cast<u32>(handle));
        JvNote(R<u32>(entry + offsetof(JobGroup, generation)) == static_cast<u32>(handle >> 32) && R<u32>(entry + offsetof(JobGroup, index)) == static_cast<u32>(handle),
               fmt::format("group {:#x}", handle));
        return (1ull << 63) | handle;
    }
    const u64 group = PopPool(tcb, system + offsetof(JobPoolRecord, free_groups));
    job_groups.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | (u64{R<u32>(group + offsetof(JobGroup, generation))} << 32) | R<u32>(group + offsetof(JobGroup, index));
}

u64 PS4_SYSV_ABI JobNew(u64 desc, u64, u64, u64, u64, u64, u64, u64) {
    // NewJob: the owner task's pending count (+ 0x78) and the signal group's count (+ 0x18) raised, a free job (+ 0xb8 ring, lock + 0xcc) filled.
    const u64 tcb = GuestTcb();
    const JobFields f = FieldsOf(desc, tcb);
    if (VerifyOn("jobs")) {
        const u64 job = CallOriginal("JobNew", desc);
        JvNote(SameFields(job, f) && R<u32>(job + offsetof(JobRecord, references)) >= 1, fmt::format("job {:#x} owner {:#x} / {:#x}", job, R<u64>(job), f.owner));
        return (1ull << 63) | job;
    }
    if (f.owner != 0) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(f.owner + offsetof(TaskNode, pending_jobs))).fetch_add(1);
    }
    if (f.signal != 0) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(f.signal + offsetof(JobGroup, waiting))).fetch_add(1);
    }
    const u64 job = PopPool(tcb, R<u64>(Global(At::JobSystem)) + offsetof(JobPoolRecord, free_jobs));
    W<u64>(job, f.owner);
    W<u64>(job + offsetof(JobRecord, callback), f.callback);
    W<u32>(job + offsetof(JobRecord, kind), f.kind);
    W<u32>(job + offsetof(JobRecord, references), 1);
    W<u64>(job + offsetof(JobRecord, group), f.signal);
    W<u64>(job + offsetof(JobRecord, sync_word), f.sync);
    W<u32>(job + offsetof(JobRecord, sync_mask), f.mask);
    job_made.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | job;
}

u64 PS4_SYSV_ABI JobSubmit(u64 handle, u64 job_slot, u64, u64, u64, u64, u64, u64) {
    // SubmitJob: a job (*job_slot) added to a live group (handle: generation << 32 | index into the system's group table + 0xa0, 0x28 an entry, live
    // while + 0x18 counts): its references (+ 0x28) raised, appended to the group's list (+ 0, count + 8, capacity + 0xc, allocator index + 0x10) under
    // the group's lock (+ 0x14). The job runs when the group is released.
    const u64 tcb = GuestTcb();
    if (VerifyOn("jobs")) {
        u64 entry = 0;
        if (handle != 0) {
            entry = R<u64>(R<u64>(Global(At::JobSystem)) + offsetof(JobPoolRecord, groups)) + sizeof(JobGroup) * static_cast<s32>(static_cast<u32>(handle));
        }
        const bool live = entry != 0 && R<u32>(entry + offsetof(JobGroup, generation)) == static_cast<u32>(handle >> 32) && R<u32>(entry + offsetof(JobGroup, waiting)) != 0;
        const u64 job = R<u64>(job_slot);
        CallOriginal("JobSubmit", handle, job_slot);
        bool same = true;
        if (live) { // the job is in the group's list (others may have added after it)
            same = false;
            SpinLock(tcb, entry + offsetof(JobGroup, jobs.lock));
            for (u32 i = R<u32>(entry + offsetof(JobGroup, jobs.count)); i-- > 0 && !same;) {
                same = R<u64>(R<u64>(entry) + 8ull * i) == job;
            }
            SpinUnlock(entry + offsetof(JobGroup, jobs.lock));
        }
        JvNote(same, fmt::format("submit {:#x} job {:#x}", handle, job));
        return 1;
    }
    if (handle == 0) {
        job_submit_skipped.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    const u64 entry = R<u64>(R<u64>(Global(At::JobSystem)) + offsetof(JobPoolRecord, groups)) + sizeof(JobGroup) * static_cast<s32>(static_cast<u32>(handle));
    if (R<u32>(entry + offsetof(JobGroup, generation)) != static_cast<u32>(handle >> 32) || entry == 0 || R<u32>(entry + offsetof(JobGroup, waiting)) == 0) {
        job_submit_skipped.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    const u64 job = R<u64>(job_slot);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(job + offsetof(JobRecord, references))).fetch_add(1);
    SpinLock(tcb, entry + offsetof(JobGroup, jobs.lock));
    const u64 count_capacity = R<u64>(entry + offsetof(JobGroup, jobs.count));
    const u32 old = static_cast<u32>(count_capacity), count = old + 1;
    W<u32>(entry + offsetof(JobGroup, jobs.count), count);
    u64 items;
    if (count > static_cast<u32>(count_capacity >> 32)) {
        u32 capacity = (count >> 1) + 1;
        if (capacity >= 0x80000) {
            capacity = 0x80000;
        }
        capacity += count;
        if (capacity >= 0x1fffffff) {
            capacity = 0x1fffffff;
        }
        W<u32>(entry + offsetof(JobGroup, jobs.capacity), capacity);
        const u64 bytes = static_cast<u32>(capacity << 3);
        if (const u64 storage = R<u64>(entry); storage != 0) {
            const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * NativeGuest::AllocatorIndexOf(storage));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, storage, bytes, 8, 1);
        } else {
            const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * R<u32>(entry + offsetof(JobGroup, jobs.allocator)));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 8, 1);
        }
        W<u64>(entry, items);
    } else {
        items = R<u64>(entry);
    }
    W<u64>(items + 8ull * old, job);
    SpinUnlock(entry + offsetof(JobGroup, jobs.lock));
    job_submits.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

namespace {
/// A job's callback (+ 8) on its body, then the note the engine's job run gets from the hooks behind that call (NativeDraw::JobCallbackDone).
void RunJobCallback(u64 job) {
    if (const u64 function = R<u64>(job + offsetof(JobRecord, callback)); TestDelay::TaskProfiling()) {
        const u64 at = function - NativeDraw::ImageBase() + 0x1000000;
        TestDelay::ProfileJob(at < 0x10000000 ? static_cast<u32>(at) : 0x0fffffffu); // (0x0fffffff: one of our own functions)
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(function)(job + offsetof(JobRecord, payload_functions));
        TestDelay::ProfileJobEnd();
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(function)(job + offsetof(JobRecord, payload_functions));
    }
    NativeDraw::JobCallbackDone(job);
}
} // namespace

u64 PS4_SYSV_ABI JobRun(u64 system, u64 job, u64, u64, u64, u64, u64, u64) {
    // RunJob (system, job): the job's owner task is this thread's current task (TCB - 0x18) while its callback (+ 8) and then its record's first slot
    // (*(job + 0x30)) run on job + 0x30 (kind bit 0x40: one priority step higher meanwhile); its signal group released (ReleaseGroup); the job back on the
    // free ring (if there is room); the owner told (NodeRelease on + 0x58). Returns 1 when the owner has nothing pending left (+ 0x78 <= 0), else 0.
    const u64 tcb = GuestTcb();
    if (VerifyOn("jobs")) {
        const u64 before = R<u64>(NativeGuest::ThreadJobOwnerPlace(tcb));
        const u64 result = CallOriginal("JobRunOurs", system, job);
        JvNote(R<u64>(NativeGuest::ThreadJobOwnerPlace(tcb)) == before && result <= 1, fmt::format("run {:#x} result {}", job, result));
        return (1ull << 63) | result;
    }
    const u64 owner = R<u64>(job);
    const bool keeps = NewEngine::Workers::TakeKeepRight(); // (new engine: false in every other case)
    const u64 previous = R<u64>(NativeGuest::ThreadJobOwnerPlace(tcb));
    W<u64>(NativeGuest::ThreadJobOwnerPlace(tcb), owner);
    using Body = void(PS4_SYSV_ABI*)(u64);
    if ((R<u8>(job + offsetof(JobRecord, kind)) & 0x40) == 0) {
        RunJobCallback(job);
        reinterpret_cast<Body>(R<u64>(R<u64>(job + offsetof(JobRecord, payload_functions))))(job + offsetof(JobRecord, payload_functions));
    } else {
        s32 priority = 0;
        CallA(At::GetPrio, CallA(At::ThreadSelf), reinterpret_cast<u64>(&priority));
        CallA(At::SetPrio, CallA(At::ThreadSelf), static_cast<u64>(static_cast<u32>(priority - 1)));
        RunJobCallback(job);
        reinterpret_cast<Body>(R<u64>(R<u64>(job + offsetof(JobRecord, payload_functions))))(job + offsetof(JobRecord, payload_functions));
        CallA(At::SetPrio, CallA(At::ThreadSelf), static_cast<u64>(static_cast<u32>(priority)));
        job_runs_raised.fetch_add(1, std::memory_order_relaxed);
    }
    W<u64>(NativeGuest::ThreadJobOwnerPlace(tcb), previous);
    if (const u64 signal = R<u64>(job + offsetof(JobRecord, group)); signal != 0) {
        if (keeps) {
            NewEngine::Workers::Keep(true);
        }
        CallA(At::ReleaseGroup, system, signal);
        if (keeps) {
            NewEngine::Workers::Keep(false);
        }
    }
    SpinLock(tcb, system + offsetof(JobPoolRecord, free_jobs.lock));
    const u32 write = R<u32>(system + offsetof(JobPoolRecord, free_jobs.write_index)), size = R<u32>(system + offsetof(JobPoolRecord, free_jobs.size));
    if (static_cast<s32>(write - R<u32>(system + offsetof(JobPoolRecord, free_jobs.read_index))) < static_cast<s32>(size)) {
        W<u32>(system + offsetof(JobPoolRecord, free_jobs.write_index), write + 1);
        W<u64>(R<u64>(system + offsetof(JobPoolRecord, free_jobs.entries)) + 8ull * static_cast<s32>((size - 1) & write), job);
    }
    SpinUnlock(system + offsetof(JobPoolRecord, free_jobs.lock));
    u64 result = 0;
    if (owner != 0) {
        CallA(At::NodeRelease, owner + offsetof(TaskNode, completion));
        result = R<s32>(owner + offsetof(TaskNode, pending_jobs)) > 0 ? 0 : 1;
    }
    job_runs.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | result;
}

// ---- A16 rest: the app's run (start-up: memory config, heaps, object manager, config, arguments; then A16c's loop; then shutdown) ----
namespace {
std::atomic<u64> startup_runs{0}, startup_user_heaps{0}, startup_bails{0}, startup_args{0}, shutdowns{0};
std::mutex startup_lock;
std::string startup_digest[2]; // [0] the engine's start-up, [1] ours

bool StrEq(u64 a, u64 b) {
    return static_cast<s32>(CallA(At::Strcmp, a, b)) == 0;
}
/// The engine's text-to-size: a decimal number, "MB" in it -> << 20, else "KB" -> << 10.
u32 SizeOf(u64 text) {
    const u32 n = static_cast<u32>(CallA(At::Strtoul, text, u64{0}, u64{10}));
    if (CallA(At::Strstr, text, Global(At::TextMegabyteMark)) != 0) {
        return n << 20;
    }
    return CallA(At::Strstr, text, Global(At::TextKilobyteMark)) != 0 ? n << 10 : n;
}
/// Drops one reference of a game object (0xdeadc0de = dead): the last one deletes it, at once on a thread marked for that, else through the game's function.
void DropRef(u64 tcb, u64 object) {
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> count(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (count.fetch_sub(1) != 1) {
        return;
    }
    if (NativeGuest::ThreadDestroys(tcb)) {
        for (u32 v = count.load(); !count.compare_exchange_strong(v, 0xdeadc0deu);) {
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        CallA(At::DeferredDelete, object);
    }
}
void NameRelease(u32 id) {
    if (id != 0 && std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_sub(1) == 1) {
        CallA(At::NameFree, u64{id});
    }
}
/// Copies an argument without one leading and one trailing quote (' or ") into `out`.
void Unquote(u64 arg, u64 out) {
    if (R<u8>(arg) == 0x27 || R<u8>(arg) == 0x22) {
        ++arg;
    }
    u64 len = CallA(At::Strlen, arg);
    if (R<u8>(arg + len - 1) == 0x27 || R<u8>(arg + len - 1) == 0x22) {
        --len;
    }
    CallA(At::Strncpy, out, arg, len);
    W<u8>(out + len, 0);
}

/// One heap of a memory record: a plain allocator, or a space of the record's size on memory from the app. Made and registered; 0 when it cannot be.
u64 MakeHeap(u64 record) {
    const u32 kind = R<u32>(record + offsetof(MemoryRecord, kind));
    const bool space = kind == 1;
    if (space) {
        TLG_C_PATH("a16_space_heap", "memory record of kind 1 (a dlmalloc space of {:#x} bytes)", R<u32>(record + offsetof(MemoryRecord, size)));
    }
    if (kind > 1 || (space && R<u32>(record + offsetof(MemoryRecord, size)) == 0)) {
        return 0;
    }
    const u64 block = CallA(At::Malloc, u64{space ? 0x58u : 0x38u});
    u64 heap = 0;
    if (block != 0) {
        W<u8>(block, 0xc);
        W<u16>(block + offsetof(HeapBlockHeader, allocator_index), 0);
        W<u8>(block + offsetof(HeapBlockHeader, freed), 0);
        W<u64>(block + offsetof(HeapBlockHeader, wanted_bytes), space ? 0x5800000048ull : 0x3800000028ull);
        heap = block + sizeof(HeapBlockHeader);
    }
    CallA(At::Register, heap, record);
    if (heap == 0) {
        return 0;
    }
    if (!space) {
        W<u64>(heap, Global(At::PlainHeapFunctions));
        W<u32>(heap + offsetof(HeapAllocator, kind), 0);
        return heap;
    }
    W<u64>(heap, Global(At::OwnSpaceHeapFunctions));
    W<u64>(heap + offsetof(HeapAllocator, cleared_a), 0);
    W<u32>(heap + offsetof(HeapAllocator, cleared_b), 0);
    W<u64>(heap + offsetof(HeapAllocator, space), 0);
    W<u32>(heap + offsetof(HeapAllocator, cleared_c), 0);
    W<u32>(heap + offsetof(HeapAllocator, kind), 1);
    const u32 size = R<u32>(record + offsetof(MemoryRecord, size));
    const u64 app = R<u64>(Global(At::App));
    const u64 memory = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Vcall(app, offsetof(AppFunctions, allocate_space)))(app, size);
    if (memory == 0) {
        return 0;
    }
    CallA(At::SpaceInit, heap, memory, u64{size}, u64{1});
    return heap;
}

/// The memory.cfg parser on the game's own tokenizer (`t` is its ConfigReader).
/// `system { name { [DougLea] size } ... }` sets the six default records; `user { name { [DougLea] size } ... }` adds user records; other blocks are
/// skipped by their braces. Returns false on a syntax error; `count` gets the user records.
bool ParseMemoryConfig(u64 t, u64 defaults, u64 users, u64 name, u32& count) {
    const u64 text = t + offsetof(ConfigReader, word), flags = t + offsetof(ConfigReader, state_bits);
    const u64 open = Global(At::MemoryConfigOpen), close = Global(At::MemoryConfigClose), dl = Global(At::TextDougLea);
    const auto next = [t] { return static_cast<s32>(CallA(At::Tokenize, t, u64{0})) != 0; };
    const auto peek_close = [&] { // a token that closes the block ends it; any other is given again to the next read
        const u8 old = R<u8>(flags);
        W<u8>(flags, old | 4);
        if (StrEq(close, text)) {
            W<u8>(flags, old & 0xfb);
            return true;
        }
        return false;
    };
    count = 0;
    for (;;) {
        if (StrEq(text, Global(At::TextSystem_2))) { // system
            if (!next() || !StrEq(open, text)) {
                return false;
            }
            for (;;) {
                if (next() && peek_close()) {
                    break;
                }
                next();
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(At::SprintfB))(name, text);
                if (!next() || !StrEq(open, text) || !next()) {
                    return false;
                }
                const bool is_dl = StrEq(text, dl);
                if (!next()) {
                    return false;
                }
                const u32 size = SizeOf(text);
                for (u32 i = 0; i < 6; ++i) {
                    if (StrEq(name, defaults + sizeof(MemoryRecord) * i)) {
                        W<u32>(defaults + sizeof(MemoryRecord) * i + offsetof(MemoryRecord, kind), is_dl ? 1u : 0u);
                        W<u32>(defaults + sizeof(MemoryRecord) * i + offsetof(MemoryRecord, size), size);
                        break;
                    }
                }
                if (!next() || !StrEq(close, text)) {
                    return false;
                }
            }
        } else if (StrEq(text, Global(At::TextUser))) { // user
            if (!next() || !StrEq(open, text)) {
                return false;
            }
            if (!(next() && peek_close())) {
                for (;;) {
                    next();
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(At::SprintfB))(name, text);
                    if (!next() || !StrEq(open, text) || !next()) {
                        return false;
                    }
                    const bool is_dl = StrEq(text, dl);
                    if (!next()) {
                        return false;
                    }
                    const u32 size = SizeOf(text);
                    const u64 record = users + sizeof(MemoryRecord) * count;
                    ++count;
                    CallA(At::Strncpy, record, name, u64{0x3f});
                    W<u32>(record + offsetof(MemoryRecord, name_length), static_cast<u32>(CallA(At::Strlen, record)));
                    W<u32>(record + offsetof(MemoryRecord, kind), is_dl ? 1u : 0u);
                    W<u32>(record + offsetof(MemoryRecord, size), size);
                    if (!next() || !StrEq(close, text)) {
                        return false;
                    }
                    if (next() && peek_close()) {
                        break;
                    }
                }
            }
        } else { // any other block: skipped by its braces
            bool opened = false;
            u32 depth = 0;
            for (;;) {
                if (!next()) {
                    if (depth != 0) {
                        return false;
                    }
                    break;
                }
                if (StrEq(open, text)) {
                    ++depth;
                    opened = true;
                } else if (StrEq(close, text)) {
                    if (depth == 0) {
                        return false;
                    }
                    --depth;
                }
                if (opened && depth == 0) {
                    break;
                }
            }
        }
        if (!next()) {
            return true;
        }
    }
}

/// The start-up's result without pointers (for the cross-run check): the allocators made (vtable, index, kind, references, name), the app's
/// switches and display values, the config object's values, the object manager's sizes.
std::string Digest(u64 app) {
    std::string d;
    const auto in_game = [](u64 a) { return Binding::IsInGame(a) ? Binding::GameAddressOf(a) : (a != 0 ? 1 : 0); };
    for (u32 i = 0; i < 0x400; ++i) {
        const u64 heap = R<u64>(Global(At::Allocators) + 8ull * i);
        if (heap != 0) {
            d += fmt::format("h{}:{:x},{},{},{};", i, in_game(R<u64>(heap)), R<u32>(heap + offsetof(HeapAllocator, table_index)), R<u32>(heap + offsetof(HeapAllocator, kind)), R<u32>(heap + offsetof(HeapAllocator, references)));
        }
    }
    d += fmt::format("made {} app {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {};", R<u8>(Global(At::HeapsMade)),
                     R<u32>(app + offsetof(GameApp, exit_code)), R<u32>(app + offsetof(GameApp, restart_wanted)), R<u32>(app + offsetof(GameApp, argument_count)), R<u32>(app + offsetof(GameApp, display_width)), R<u32>(app + offsetof(GameApp, display_height)), R<u32>(app + offsetof(GameApp, config_word)),
                     R<u32>(app + offsetof(GameApp, mode_above_0)), R<u32>(app + offsetof(GameApp, mode_above_1)), R<u32>(app + offsetof(GameApp, mode_is_3)), R<u32>(app + offsetof(GameApp, config_flag)), R<u32>(app + offsetof(GameApp, option_n)), R<u32>(app + offsetof(GameApp, option_copy)),
                     R<u32>(app + offsetof(GameApp, option_reboot)), R<u32>(app + offsetof(GameApp, option_force_large)), R<u32>(R<u64>(app + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, mode_bits)),
                     std::string(reinterpret_cast<const char*>(R<u64>(app + offsetof(GameApp, program_name))), strnlen(reinterpret_cast<const char*>(R<u64>(app + offsetof(GameApp, program_name))), 64)));
    if (const u64 cfg = R<u64>(app + offsetof(GameApp, config)); cfg != 0) {
        d += fmt::format("cfg {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x};", R<u32>(cfg + offsetof(GameConfig, frame_buffers)), R<u64>(cfg + offsetof(GameConfig, display_width)), R<u64>(cfg + offsetof(GameConfig, screen)), R<u64>(cfg + offsetof(GameConfig, cleared_long)),
                         R<u32>(cfg + offsetof(GameConfig, kept_word)), R<u64>(cfg + offsetof(GameConfig, mode)), R<u32>(cfg + offsetof(GameConfig, mode_name)) != 0 ? 1 : 0, in_game(R<u64>(cfg)), R<u32>(cfg + offsetof(GameConfig, references)));
    }
    if (const u64 m = R<u64>(Global(At::ObjectManager)); m != 0) {
        d += fmt::format("objmgr {:x} {:x} {:x} {:x} {:x};", R<u32>(m + offsetof(ClassRegistry, list_count)), R<u32>(m + offsetof(ClassRegistry, entry_size)), R<u64>(m + offsetof(ClassRegistry, second_word)), R<u32>(m + offsetof(ClassRegistry, lock.mutex_made)),
                         R<u32>(m + offsetof(ClassRegistry, live_objects.allocator)));
    }
    d += fmt::format("spill {:x} {:x};", R<u64>(app + offsetof(GameApp, spill_table)) != 0 ? 1 : 0, R<u64>(app + offsetof(GameApp, log_object)) != 0 ? 1 : 0);
    return d;
}
} // namespace

void NoteStartup(u64 app, u64, bool ours) {
    std::scoped_lock lock(startup_lock);
    if (startup_digest[ours ? 1 : 0].empty()) {
        startup_digest[ours ? 1 : 0] = Digest(app);
    }
}

u64 PS4_SYSV_ABI AppRun(u64 app, u64 argc, u64 argv, u64, u64, u64, u64, u64) {
    // (app, argc, argv): start-up, A16c's main loop, shutdown; returns app + 0x1fc (0 = a normal end, -1 while the start-up did not finish).
    const u64 tcb = GuestTcb();
    // the engine's frame as one byte array (the parts other calls see: the tokenizer, the file system object, the memory records), laid out as StartUpStack
    std::vector<u8> frame(sizeof(StartUpStack), 0);
    const u64 F = reinterpret_cast<u64>(frame.data());
    const auto at = [F](u64 place) { return F + place; };
    W<u32>(app + offsetof(GameApp, argument_count), static_cast<u32>(argc));
    W<u64>(app + offsetof(GameApp, arguments), argv);
    u64 program = R<u64>(argv);
    W<u64>(app + offsetof(GameApp, program_name), program);
    if (const u64 slash = CallA(At::Strrchr, program, u64{0x5c}); slash != 0) {
        program = slash + 1;
        W<u64>(app + offsetof(GameApp, program_name), program);
    }
    if (const u64 slash = CallA(At::Strrchr, program, u64{0x2f}); slash != 0) {
        W<u64>(app + offsetof(GameApp, program_name), slash + 1);
    }
    W<u32>(app + offsetof(GameApp, exit_code), 0xffffffffu);
    W<u32>(app + offsetof(GameApp, restart_wanted), 1);
    const u64 started = CallA(At::ReadTsc);
    u64 saved = R<u64>(NativeGuest::ThreadAllocatorPlace(tcb)); // the thread's allocator on entry (the default one when none), given back at the end of the start-up
    if (saved == 0) {
        saved = R<u64>(Global(At::Allocators));
        W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), saved);
    }
    W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), R<u64>(Global(At::DefaultAllocator)));
    CallA(At::Srand, CallA(At::Time, u64{0}) & 0xffffffffu);
    bool ok = false;
    do {
        if ((R<u8>(Global(At::HeapsMade)) & 1) != 0) {
            break;
        }
        // the six default memory records and the user records (1018 cleared, room for 0x400)
        const u64 defaults = at(offsetof(StartUpStack, default_records)), users = at(offsetof(StartUpStack, user_records));
        static constexpr u64 names[6] = {At::TextSystem, At::TextObject, At::TextPermanent, At::TextAssets, At::TextTemporary, At::TextOverflow};
        for (u32 i = 0; i < 6; ++i) {
            if (i > 0) {
                W<u64>(defaults + sizeof(MemoryRecord) * (i - 1) + offsetof(MemoryRecord, kind), 0);
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(At::Sprintf))(defaults + sizeof(MemoryRecord) * i, Global(names[i]));
        }
        W<u64>(defaults + sizeof(MemoryRecord) * 5 + offsetof(MemoryRecord, kind), 0);
        for (u64 off = offsetof(MemoryRecord, name_length); off != sizeof(StartUpStack::user_records) + offsetof(MemoryRecord, name_length); off += sizeof(MemoryRecord)) {
            W<u32>(users + off, 0);
            W<u8>(users + off - offsetof(MemoryRecord, name_length), 0);
            W<u8>(users + off - offsetof(MemoryRecord, name_length) + offsetof(MemoryRecord, name[0x3f]), 0);
        }
        // the file system object (32 slots, a recursive mutex "FileSystemStd") reading memory.cfg
        const u64 fs = at(offsetof(StartUpStack, file_system)), attr = at(offsetof(StartUpStack, file_mutex_attribute)), mutex = at(offsetof(StartUpStack, file_system.lock.mutex));
        W<u64>(fs, Global(At::FileSystemFunctions));
        W<u32>(fs + offsetof(FileSystemObject, slots[0].number), 0);
        W<u32>(fs + offsetof(FileSystemObject, slots[0].cleared), 0);
        for (u32 k = 1; k <= 0x1f; ++k) {
            W<u32>(fs + offsetof(FileSystemObject, slots) + sizeof(FileSystemObject::Slot) * k, k);
        }
        W<u32>(at(offsetof(StartUpStack, file_system.last_used)), 0xffffffffu);
        W<u64>(at(offsetof(StartUpStack, file_system.lock.holder)), 0);
        W<u32>(at(offsetof(StartUpStack, file_system.lock.depth)), 0);
        W<u32>(at(offsetof(StartUpStack, file_system.lock.mutex_made)), 0);
        W<u64>(mutex, 0);
        CallA(At::MutexattrInit, attr);
        CallA(At::MutexattrSettype, attr, u64{3});
        CallA(At::MutexattrSetprotocol, attr, u64{0});
        const s32 made = static_cast<s32>(CallA(At::MutexInit, mutex, attr, Global(At::TextFileSystemStd)));
        CallA(At::MutexattrDestroy, attr);
        W<u32>(at(offsetof(StartUpStack, file_system.lock.mutex_made)), made == 0 ? 1u : 0u);
        W<u32>(at(offsetof(StartUpStack, config_size)), 0);
        const u64 data = CallA(At::LoadFile, fs, Global(At::TextMemoryCfg), at(offsetof(StartUpStack, config_size)));
        bool parsed = true;
        u32 user_count = 0;
        if (data != 0) {
            const u64 t = at(offsetof(StartUpStack, reader));
            W<u64>(t, data);
            W<u32>(t + offsetof(ConfigReader, file_size), R<u32>(at(offsetof(StartUpStack, config_size))));
            W<u32>(t + offsetof(ConfigReader, place), 0);
            W<u32>(t + offsetof(ConfigReader, second_place), 0);
            W<u8>(t + offsetof(ConfigReader, cleared_byte), 0);
            W<u32>(t + offsetof(ConfigReader, line), 1);
            W<u8>(t + offsetof(ConfigReader, state_bits), R<u8>(t + offsetof(ConfigReader, state_bits)) & 0x80);
            W<u32>(t + offsetof(ConfigReader, separator_count), 2);
            W<u16>(t + offsetof(ConfigReader, separators[0]), 0x920);
            if (static_cast<s32>(CallA(At::Tokenize, t, u64{0})) != 0) {
                parsed = ParseMemoryConfig(t, defaults, users, at(offsetof(StartUpStack, record_name)), user_count);
            }
        }
        W<u64>(fs, Global(At::FileSystemFunctions));
        if (R<u32>(at(offsetof(StartUpStack, file_system.lock.mutex_made))) != 0) {
            CallA(At::MutexDestroy, mutex);
            W<u64>(mutex, 0);
            W<u32>(at(offsetof(StartUpStack, file_system.lock.mutex_made)), 0);
        }
        if (!parsed || user_count + 6 > 0x400) {
            break;
        }
        // the heaps: the six defaults must land at allocator indices 0-5 (each kept by one reference), then the user ones
        bool heaps = true;
        for (u32 i = 0; i < 6 && heaps; ++i) {
            const u64 heap = MakeHeap(defaults + sizeof(MemoryRecord) * i);
            heaps = heap != 0 && R<u32>(heap + offsetof(HeapAllocator, table_index)) == i;
            if (heaps && R<u32>(heap + offsetof(HeapAllocator, references)) != 0xdeadc0deu) {
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(heap + offsetof(HeapAllocator, references))).fetch_add(1);
            }
        }
        if (!heaps) {
            break;
        }
        u64 keep = R<u64>(Global(At::DefaultAllocator));
        W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), keep);
        for (u32 i = 0; i < user_count && heaps; ++i) {
            heaps = MakeHeap(users + sizeof(MemoryRecord) * i) != 0;
        }
        if (!heaps) {
            break;
        }
        startup_user_heaps.store(user_count);
        if (user_count != 0) {
            TLG_C_PATH("a16_user_heaps", "memory.cfg user heaps: {}", user_count);
        }
        if (user_count != 0) {
            keep = R<u64>(NativeGuest::ThreadAllocatorPlace(tcb));
        }
        W<u8>(Global(At::HeapsMade), 1);
        if (keep == 0) {
            keep = R<u64>(Global(At::Allocators));
            W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), keep);
        }
        W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), R<u64>(Global(At::DefaultAllocator)));
        if (R<u64>(Global(At::ObjectManager)) == 0) { // the object manager, its recursive mutex "objmgrMutex"
            const u64 m = CallA(At::OperatorNew, u64{sizeof(ClassRegistry)});
            CallA(At::Memset, m, u64{0}, u64{offsetof(ClassRegistry, list_count)});
            W<u32>(m + offsetof(ClassRegistry, list_count), 0x200);
            W<u32>(m + offsetof(ClassRegistry, entry_size), 0x18);
            W<u32>(m + offsetof(ClassRegistry, cleared_word), 0);
            W<u64>(m + offsetof(ClassRegistry, lock.holder), 0);
            W<u32>(m + offsetof(ClassRegistry, lock.depth), 0);
            W<u64>(m + offsetof(ClassRegistry, lock.mutex), 0);
            W<u64>(m + offsetof(ClassRegistry, lock.mutex_made), 0);
            W<u64>(m + offsetof(ClassRegistry, live_objects.data) + sizeof(u32), 0);
            W<u32>(m + offsetof(ClassRegistry, live_objects.capacity), 0);
            const u64 current = R<u64>(NativeGuest::ThreadAllocatorPlace(tcb));
            W<u32>(m + offsetof(ClassRegistry, live_objects.allocator), current != 0 ? R<u32>(current + offsetof(HeapAllocator, table_index)) : 0);
            W<u32>(m + offsetof(ClassRegistry, live_objects.lock), 0);
            W<u64>(m + offsetof(ClassRegistry, second_list.data), 0);
            W<u64>(m + offsetof(ClassRegistry, second_list.count), 0);
            const u64 current2 = R<u64>(NativeGuest::ThreadAllocatorPlace(tcb));
            W<u32>(m + offsetof(ClassRegistry, second_list.allocator), current2 != 0 ? R<u32>(current2 + offsetof(HeapAllocator, table_index)) : 0);
            W<u32>(m + offsetof(ClassRegistry, second_list.lock), 0);
            if (R<u32>(m + offsetof(ClassRegistry, lock.mutex_made)) == 0) {
                const u64 a = at(offsetof(StartUpStack, mutex_attribute));
                CallA(At::MutexattrInit, a);
                CallA(At::MutexattrSettype, a, u64{3});
                CallA(At::MutexattrSetprotocol, a, u64{0});
                const s32 r = static_cast<s32>(CallA(At::MutexInit, m + offsetof(ClassRegistry, lock), a, Global(At::TextObjmgrMutex)));
                CallA(At::MutexattrDestroy, a);
                W<u32>(m + offsetof(ClassRegistry, lock.mutex_made), r == 0 ? 1u : 0u);
            }
            W<u64>(m + offsetof(ClassRegistry, second_word), 0x100000000ull);
            CallA(At::Memset, m + offsetof(ClassRegistry, more_buckets), u64{0}, u64{sizeof(ClassRegistry::more_buckets)});
            W<u64>(Global(At::ObjectManager), m);
        }
        const u64 spill = CallA(At::OperatorNew, u64{sizeof(SpillTable)}); // the spill table
        W<u32>(spill, 0);
        W<u32>(spill + offsetof(SpillTable, cleared_b), 0);
        W<u64>(spill + offsetof(SpillTable, cleared_c), 0);
        W<u32>(spill + offsetof(SpillTable, cleared_d), 0);
        CallA(At::Memset, spill + offsetof(SpillTable, entries), u64{0}, u64{sizeof(SpillTable::entries)});
        W<u64>(app + offsetof(GameApp, spill_table), spill);
        CallA(At::StartupAfterSpillTable);
        const u64 log = CallA(At::OperatorNew, u64{LogObjectBytes});
        CallA(At::LogConstruct, log);
        W<u64>(app + offsetof(GameApp, log_object), log);
        W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), keep);
        if (static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(app, offsetof(AppFunctions, before_config)))(app)) == 0) {
            break;
        }
        CallA(At::StartupBeforeConfig);
        for (const u64 key : {At::TextSpill, At::TextQuit}) {
            W<u64>(at(offsetof(StartUpStack, found_value)), 0);
            if (static_cast<s32>(CallA(At::SpillTableFind, R<u64>(app + offsetof(GameApp, spill_table)), Global(key), at(offsetof(StartUpStack, found_value)))) == 0) {
                CallA(At::SpillTableAdd, R<u64>(app + offsetof(GameApp, spill_table)), Global(key), Global(At::SpillTableKey));
            }
        }
        // the config object "_config" made by the object manager and kept in the app (references moved over)
        const u64 manager = R<u64>(Global(At::ObjectManager));
        const u64 config_name = Global(At::TextConfig);
        const u32 config_id = static_cast<u32>(CallA(At::NameId, config_name, CallA(At::NameHash, config_name) & 0xffffffffu, u64{7}, u64{1}));
        W<u32>(at(offsetof(StartUpStack, config_name)), config_id);
        const u64 config = CallA(At::FindObjectByClassAndName, manager, R<u64>(Global(At::ConfigClassRecord)), at(offsetof(StartUpStack, config_name)), u64{0});
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(app + offsetof(GameApp, config))).exchange(config);
        if (config != old) {
            if (config != 0 && R<u32>(config + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(config + offsetof(CountedObject, references))).fetch_add(1);
            }
            DropRef(tcb, old);
        }
        if (config_id != 0) {
            NameRelease(config_id);
            W<u32>(at(offsetof(StartUpStack, config_name)), 0);
        }
        const u64 cfg = R<u64>(app + offsetof(GameApp, config));
        if (cfg == 0) {
            break;
        }
        W<u64>(cfg + offsetof(GameConfig, display_width), R<u64>(Global(At::DefaultDisplaySize)));
        W<u64>(cfg + offsetof(GameConfig, screen), R<u64>(Global(At::DefaultScreenSize)));
        W<u64>(cfg + offsetof(GameConfig, cleared_long), 0);
        W<u64>(cfg + offsetof(GameConfig, mode), 0x500000001ull);
        const s32 buffers = R<s32>(cfg + offsetof(GameConfig, frame_buffers));
        W<s32>(cfg + offsetof(GameConfig, frame_buffers), buffers <= 0 ? 1 : (buffers < 4 ? buffers : 4));
        W<u32>(app + offsetof(GameApp, display_width), R<u32>(cfg + offsetof(GameConfig, display_width)));
        W<u32>(app + offsetof(GameApp, display_height), R<u32>(cfg + offsetof(GameConfig, display_height)));
        W<u32>(app + offsetof(GameApp, config_word), R<u32>(cfg + offsetof(GameConfig, kept_word)));
        W<u32>(app + offsetof(GameApp, mode_above_0), R<s32>(cfg + offsetof(GameConfig, mode)) > 0 ? 1u : 0u);
        W<u32>(app + offsetof(GameApp, mode_above_1), R<s32>(cfg + offsetof(GameConfig, mode)) > 1 ? 1u : 0u);
        W<u32>(app + offsetof(GameApp, mode_is_3), R<s32>(cfg + offsetof(GameConfig, mode)) == 3 ? 1u : 0u);
        W<u32>(app + offsetof(GameApp, config_flag), R<u32>(cfg + offsetof(GameConfig, flags)) & 1);
        // arguments: -M <name> (the config's mode name), -W, -N, -copy, -reboot, -force2k
        s32 count = R<s32>(app + offsetof(GameApp, argument_count));
        for (s32 i = 0; i < count;) {
            const u64 args = R<u64>(app + offsetof(GameApp, arguments));
            const u64 arg = R<u64>(args + 8ull * i);
            startup_args.fetch_add(1, std::memory_order_relaxed);
            if (StrEq(arg, Global(At::OptionM))) {
                if (i + 1 >= count) {
                    i = i + 1;
                    continue;
                }
                const u64 value = R<u64>(args + 8ull * (i + 1));
                i += 2;
                if (value == 0) {
                    continue;
                }
                const u64 buffer = at(offsetof(StartUpStack, argument_text));
                Unquote(value, buffer);
                u32 id = 0;
                const u64 c = R<u64>(app + offsetof(GameApp, config));
                if (R<u8>(buffer) != 0) {
                    const u64 h = CallA(At::NameHash, buffer) & 0xffffffffu;
                    id = static_cast<u32>(CallA(At::NameId, buffer, h, CallA(At::Strlen, buffer), u64{0}));
                }
                if (R<u32>(c + offsetof(GameConfig, mode_name)) != id) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_add(1);
                    if (R<u32>(c + offsetof(GameConfig, mode_name)) != 0) {
                        NameRelease(R<u32>(c + offsetof(GameConfig, mode_name)));
                        W<u32>(c + offsetof(GameConfig, mode_name), 0);
                    }
                    W<u32>(c + offsetof(GameConfig, mode_name), id);
                }
                NameRelease(id);
                count = R<s32>(app + offsetof(GameApp, argument_count));
                continue;
            }
            if (StrEq(arg, Global(At::OptionW))) { // -W: nothing here
                TLG_C_PATH("a16_argument_w", "-W argument");
            } else if (StrEq(arg, Global(At::OptionN))) {
                TLG_C_PATH("a16_argument_n", "-n argument");
                W<u32>(app + offsetof(GameApp, option_n), 0);
            } else if (StrEq(arg, Global(At::TextCopy))) {
                TLG_C_PATH("a16_argument_copy", "-copy argument");
                W<u32>(app + offsetof(GameApp, option_copy), 1);
            } else if (StrEq(arg, Global(At::TextReboot))) {
                TLG_C_PATH("a16_argument_reboot", "-reboot argument");
                W<u32>(app + offsetof(GameApp, option_reboot), 1);
            } else if (StrEq(arg, Global(At::TextForce2k))) {
                TLG_C_PATH("a16_argument_force2k", "-force2k argument");
                W<u32>(app + offsetof(GameApp, option_force_large), 1);
            }
            ++i;
        }
        if (static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(app, offsetof(AppFunctions, start)))(app)) == 0) {
            break;
        }
        // -S <name>: a script or setting handed to the script manager
        count = R<s32>(app + offsetof(GameApp, argument_count));
        for (s32 i = 1; i < count;) {
            const u64 args = R<u64>(app + offsetof(GameApp, arguments));
            const bool is_s = StrEq(R<u64>(args + 8ull * i), Global(At::OptionS));
            const s32 next = i + 1;
            if (next >= count || !is_s) {
                i = next;
                continue;
            }
            const u64 value = R<u64>(args + 8ull * next);
            i += 2;
            if (value == 0) {
                continue;
            }
            Unquote(value, at(offsetof(StartUpStack, argument_text)));
            CallA(At::RunScriptFile, R<u64>(app + offsetof(GameApp, script_manager)), at(offsetof(StartUpStack, argument_text)), u64{0xfffffffbu});
            count = R<s32>(app + offsetof(GameApp, argument_count));
        }
        W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), saved);
        const u64 ticks = CallA(At::ReadTsc) - started;
        const float seconds = R<float>(Global(At::TscRate)) * static_cast<float>(ticks);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(At::PrintLog))(u64{0}, Global(At::TextSecondsFormat), static_cast<double>(seconds));
        W<u32>(app + offsetof(GameApp, exit_code), 0);
        W<u32>(R<u64>(app + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, mode_bits), R<u32>(R<u64>(app + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, mode_bits)) | 4);
        ok = true;
    } while (false);
    startup_runs.fetch_add(1, std::memory_order_relaxed);
    if (ok) {
        NoteStartup(app, tcb, true);
        LoopBody(app, tcb);
    } else {
        startup_bails.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a16_startup_bail", "start-up did not finish");
        W<u64>(NativeGuest::ThreadAllocatorPlace(tcb), saved);
    }
    // shutdown: log, app slot + 0x90, the object manager deleted, then (when the heaps were made) the six defaults dropped, frame events (1), every
    // allocator slot emptied and dropped, the allocator counters cleared
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(At::PrintLog))(u64{0}, Global(At::TextAllocatorsCleared));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(app, offsetof(AppFunctions, shut_down)))(app);
    if (const u64 m = R<u64>(Global(At::ObjectManager)); m != 0) {
        CallA(At::ObjectManagerDestruct, m);
        CallA(At::Delete, m);
    }
    const bool made = (R<u8>(Global(At::HeapsMade)) & 1) == 1;
    W<u64>(Global(At::ObjectManager), 0);
    if (made) {
        W<u8>(Global(At::HeapsMade), 0);
        for (s64 i = 5; i >= 0; --i) {
            DropRef(tcb, R<u64>(Global(At::Allocators) + 8ull * i));
        }
        CallA(At::FrameEvents, u64{1});
        for (s64 i = 0x3ff; i >= 0; --i) {
            DropRef(tcb, std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(At::Allocators) + 8ull * i)).exchange(0));
        }
        W<u32>(Global(At::AllocatorSearchStart), 0);
        W<u32>(Global(At::HighestAllocatorIndex), 0);
        W<u32>(Global(At::AllocatorsRegistered), 0);
        W<u32>(Global(At::AllocatorsMade), 0);
    }
    shutdowns.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a16_shutdown", "app shutdown");
    return (1ull << 63) | R<u32>(app + offsetof(GameApp, exit_code));
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "frame_app_run") {
        return reinterpret_cast<u64>(&AppRun);
    }
    if (n == "frame_job_group") {
        return reinterpret_cast<u64>(&JobNewGroup);
    }
    if (n == "frame_job_new") {
        return reinterpret_cast<u64>(&JobNew);
    }
    if (n == "frame_job_submit") {
        return reinterpret_cast<u64>(&JobSubmit);
    }
    if (n == "frame_job_run") {
        return reinterpret_cast<u64>(&JobRun);
    }
    if (n == "frame_graph_run") {
        return reinterpret_cast<u64>(&TaskGraphRun);
    }
    if (n == "frame_main_loop") {
        return reinterpret_cast<u64>(&MainLoop);
    }
    if (n == "frame_worker_main") {
        return reinterpret_cast<u64>(&WorkerMain);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", true},
            {"main_frames", main_frames.load()},
            {"graph", {{"runs", graph_runs.load()}, {"nodes", graph_nodes.load()}, {"ran", graph_ran.load()}, {"polls", graph_polls.load()},
                       {"failed", graph_failed.load()}}},
            {"startup", {{"enabled", true}, {"runs", startup_runs.load()}, {"user_heaps", startup_user_heaps.load()},
                         {"bails", startup_bails.load()}, {"args", startup_args.load()}, {"shutdowns", shutdowns.load()},
                         {"digest_engine", [] { std::scoped_lock lock(startup_lock); return startup_digest[0]; }()},
                         {"digest_ours", [] { std::scoped_lock lock(startup_lock); return startup_digest[1]; }()}}},
            {"jobs", {{"enabled", true}, {"groups", job_groups.load()}, {"made", job_made.load()}, {"submits", job_submits.load()},
                      {"submit_skipped", job_submit_skipped.load()}, {"runs", job_runs.load()}, {"runs_raised", job_runs_raised.load()},
                      {"pool_waits", job_pool_waits.load()}, {"verify", VerifyOn("jobs")}, {"verify_same", jv_same.load()}, {"verify_differ", jv_differ.load()},
                      {"verify_first", [] { std::scoped_lock lock(jv_lock); return jv_first; }()}}},
            {"workers", {{"threads", worker_threads.load()}, {"jobs", worker_jobs.load()}, {"blocked", worker_blocked.load()}, {"idles", worker_idles.load()},
                         {"exits", worker_exits.load()}, {"watch_takes", c_watch_takes.load()}, {"blocked_sleeps", c_blocked_sleeps.load()},
                         {"watch_wakes", c_watch_wakes.load()}, {"legacy_spin", JobSpinLegacy()}}},
            {"job_times", [] {
                 std::scoped_lock lock{job_time_lock};
                 nlohmann::json list = nlohmann::json::array();
                 std::vector<std::pair<u64, JobTime>> v(job_times.begin(), job_times.end());
                 std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
                 for (size_t i = 0; i < v.size() && i < 80; ++i) {
                     const auto [cb, word] = job_time_keys[v[i].first];
                     const auto nm = job_task_names.find(word & ~(1ull << 62));
                     list.push_back({{"callback", fmt::format("{:#x}", cb)}, {"word", fmt::format("{:#x}", word)}, {"task", (word >> 62) == 1 && nm != job_task_names.end() ? nm->second : std::string{}}, {"runs", v[i].second.runs},
                                     {"ns", v[i].second.ns}, {"max_ns", v[i].second.max_ns}, {"blocked", v[i].second.blocked}});
                 }
                 return nlohmann::json{{"loop_ns", jt_loop_ns.load()}, {"job_ns", jt_job_ns.load()}, {"sleep_ns", jt_sleep_ns.load()}, {"nap_ns", jt_nap_ns.load()},
                                       {"naps", jt_naps.load()}, {"top", list}};
             }()}};
}

} // namespace Core::NativeFrame
