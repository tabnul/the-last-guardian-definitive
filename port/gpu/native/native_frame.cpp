// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A16: see native_frame.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_frame.h"

namespace Core::NativeFrame {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_FRAME"); return e != nullptr && e[0] == '1'; }();
    return on;
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

constexpr u64 NodeAnnounce = 0x01e4a5d0, NodeStart = 0x01e4a6f0, NodeRelease = 0x01e4a8a0, GraphFinish = 0x01e49580;

std::atomic<u64> graph_runs{0}, graph_nodes{0}, graph_ran{0}, graph_polls{0}, graph_failed{0};

void Call1(u64 ghidra, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ghidra))(a);
}
void CallSlot(u64 object, u64 slot) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, slot))(object);
}

constexpr u64 App = 0x069a1b40, JobSystem = 0x069f2b40, ThreadOwner = 0x069ac2c0, SleepQueueName = 0x025983be, RunJob = 0x01e4baf0;
// The game's import stubs (they reach the HLE kernel / libc).
constexpr u64 CreateEqueue = 0x024bf158, DeleteEqueue = 0x024bf178, AddHrTimer = 0x024bd928, DeleteHrTimer = 0x024bd898, WaitEqueue = 0x024bd8b8,
              Usleep = 0x024bd908, WaitSema = 0x024bf058, SignalSema = 0x024bf028, Srand = 0x024bedf8, PthreadSelf = 0x024bdbd8,
              MutexLock = 0x024bdbf8, MutexUnlock = 0x024bdbb8;

std::atomic<u64> worker_threads{0}, worker_jobs{0}, worker_blocked{0}, worker_idles{0}, worker_exits{0};

template <class... A>
u64 CallG(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
/// The engine's short sleep: a one-shot timer on the thread's own sleep queue (TCB - 0x28), waited with a `usec` timeout; usleep when no timer.
void Nap(u64 tcb, s64 nsec, u32 usec) {
    struct {
        s64 sec, nsec;
    } when{0, nsec};
    u32 timeout = usec;
    const u64 queue = R<u64>(tcb - 0x28);
    if (static_cast<s32>(CallG(AddHrTimer, queue, u64{0}, reinterpret_cast<u64>(&when), u64{0})) == 0) {
        alignas(16) u8 event[64] = {};
        u32 got = 0;
        if (static_cast<s32>(CallG(WaitEqueue, queue, reinterpret_cast<u64>(event), u64{1}, reinterpret_cast<u64>(&got),
                                   reinterpret_cast<u64>(&timeout))) != 0) {
            CallG(DeleteHrTimer, queue, u64{0});
        }
    } else {
        CallG(Usleep, u64{usec});
    }
}
/// One of the job system's job rings: entries at + 0, size (a power of two) + 8, read + 0xc, write + 0x10, spin lock + 0x14.
struct Ring {
    u64 base;
    std::atomic_ref<u32> Lock() const {
        return std::atomic_ref<u32>(*reinterpret_cast<u32*>(base + 0x14));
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
        const u32 read = R<u32>(base + 0xc);
        const bool got = read != R<u32>(base + 0x10);
        if (got) {
            W<u32>(base + 0xc, read + 1);
            job = R<u64>(R<u64>(base) + 8ull * static_cast<s32>((R<u32>(base + 8) - 1) & read));
        }
        ReleaseLock();
        return got;
    }
};
} // namespace

u64 PS4_SYSV_ABI TaskGraphRun(u64 manager, u64 flag_a, u64 flag_b, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    const u32 a = static_cast<u32>(flag_a), b = static_cast<u32>(flag_b);
    const u32 nodes = R<u32>(manager + 0x30);
    for (u32 i = 0; i < nodes; ++i) {
        const u64 node = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
        W<u32>(node + 0x80, 0);
        if (b == 0) {
            W<u32>(node + 0x24, 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(NodeAnnounce))(manager, node);
    }
    u32 all_ok = 1;
    for (;;) {
        u64 node = R<u64>(manager + 0x68);
        while (node == 0 && R<u64>(manager + 0x58) != 0) { // nothing ready, nodes still waiting: the manager polls
            CallSlot(manager, 0x78);
            graph_polls.fetch_add(1, std::memory_order_relaxed);
            node = R<u64>(manager + 0x68);
        }
        if (node == 0) {
            break;
        }
        W<u64>(manager + 0x68, R<u64>(node + 0x90));
        W<u64>(node + 0x90, 0);
        if (R<u64>(manager + 0x68) == 0) {
            W<u64>(manager + 0x70, 0);
        }
        Call1(NodeStart, node);
        if (R<u32>(node + 0x24) == 0) {
            const u32 ran = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32)>(Virtual(node, 0x30))(node, a, b)) != 0 ? 1u : 0u;
            all_ok &= ran;
            W<u32>(node + 0x24, ran);
            graph_ran.fetch_add(1, std::memory_order_relaxed);
            if (ran == 0) {
                graph_failed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        W<u64>(GuestTcb() - 0x18, 0); // no current task on this thread
        W<u32>(node + 0x80, 4);
        Call1(NodeRelease, node + 0x58);
        if ((R<u8>(node + 0x84) & 6) == 0) {
            if (const u64 tail = R<u64>(manager + 0x80); tail != 0) {
                W<u64>(tail + 0x90, node);
            } else {
                W<u64>(manager + 0x78, node);
            }
            W<u64>(manager + 0x80, node);
            W<u64>(node + 0x90, 0);
        }
        graph_nodes.fetch_add(1, std::memory_order_relaxed);
    }
    while (R<u64>(manager + 0x78) != 0) { // the done list drained
        CallSlot(manager, 0x80);
    }
    Call1(GraphFinish, manager);
    graph_runs.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | all_ok;
}

u64 PS4_SYSV_ABI WorkerMain(u64 start, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    CallG(CreateEqueue, tcb - 0x28, Global(SleepQueueName));
    u64 system;
    while ((system = R<u64>(Global(JobSystem))) == 0) { // the job system not made yet
        Nap(tcb, 1000000, 1000);
    }
    CallG(WaitSema, R<u64>(system + 0x1a8), u64{1}, u64{0});
    W<u64>(tcb - 0x40, R<u64>(Global(ThreadOwner)));
    const s32 kind = R<s32>(start + 8);
    W<s32>(tcb - 0x20, kind);
    CallG(Srand, u64{static_cast<u32>(start) * 0x3f1u});
    if (const u64 on_start = R<u64>(system + 0xf0); on_start != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(on_start)(CallG(PthreadSelf), static_cast<u64>(static_cast<s64>(kind)));
    }
    std::atomic_ref<s32> awake(*reinterpret_cast<s32*>(system + 0x110));
    awake.fetch_add(1);
    worker_threads.fetch_add(1, std::memory_order_relaxed);
    const Ring main_ring{system + 0x160}, second{system + 0x148}, third{system + 0x178}, blocked{system + 0x190};
    bool take_blocked = true;
    for (;;) {
        if (kind == 7) { // a sync point with the holder of the app's recursive lock (app + 0x100: mutex + 0x170, owner + 0x178, depth + 0x180)
            const u64 lock = R<u64>(R<u64>(Global(App)) + 0x100);
            const u64 self = CallG(PthreadSelf);
            if (R<u64>(lock + 0x178) != self) {
                CallG(MutexLock, lock + 0x170);
                W<u64>(lock + 0x178, self);
            }
            W<s32>(lock + 0x180, R<s32>(lock + 0x180) + 1);
            W<u32>(lock + 0x188, 1);
            const u64 again = R<u64>(R<u64>(Global(App)) + 0x100);
            W<u32>(again + 0x188, 0);
            W<s32>(again + 0x180, R<s32>(again + 0x180) - 1);
            if (R<s32>(again + 0x180) == 0) {
                W<u64>(again + 0x178, 0);
                CallG(MutexUnlock, again + 0x170);
            }
        } else if (kind == 1) {
            const u64 object = R<u64>(R<u64>(Global(App)) + 0x48);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x48))(object);
        }
        u64 job = 0;
        bool got = kind < 6 && main_ring.Pop(tcb, job);
        if (!got) {
            got = (take_blocked && blocked.Pop(tcb, job)) || second.Pop(tcb, job) || third.Pop(tcb, job) || main_ring.Pop(tcb, job);
        }
        if (got) {
            const u64 sync = R<u64>(job + 0x18);
            if (sync != 0 && (R<u32>(sync) & R<u32>(job + 0x20)) != 0) { // still waiting on its sync word: parked on the blocked ring
                blocked.Acquire(tcb);
                const u32 write = R<u32>(blocked.base + 0x10), size = R<u32>(blocked.base + 8);
                if (static_cast<s32>(write - R<u32>(blocked.base + 0xc)) < static_cast<s32>(size)) {
                    W<u32>(blocked.base + 0x10, write + 1);
                    W<u64>(R<u64>(blocked.base) + 8ull * static_cast<s32>((size - 1) & write), job);
                }
                blocked.ReleaseLock();
                take_blocked = false;
                worker_blocked.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            W<u64>(tcb - 0x40, 0);
            if (static_cast<s32>(CallG(RunJob, system, job)) != 0) {
                CallG(SignalSema, R<u64>(system + 0x1b0), u64{1});
            }
            worker_jobs.fetch_add(1, std::memory_order_relaxed);
        } else if (take_blocked) { // nothing to do: asleep until work is posted
            awake.fetch_sub(1);
            CallG(SignalSema, R<u64>(system + 0x1b0), u64{1});
            CallG(WaitSema, R<u64>(system + 0x1a8), u64{1}, u64{0});
            awake.fetch_add(1);
            worker_idles.fetch_add(1, std::memory_order_relaxed);
        }
        take_blocked = true;
        if (R<u32>(system + 0x118) != 0) {
            break;
        }
    }
    awake.fetch_sub(1);
    if (const u64 on_exit = R<u64>(system + 0xf8); on_exit != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(on_exit)(CallG(PthreadSelf));
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + 0x114)).fetch_sub(1);
    CallG(DeleteEqueue, R<u64>(tcb - 0x28));
    worker_exits.fetch_add(1, std::memory_order_relaxed);
    return 1ull << 63; // the thread entry returns 0: the thread ends as after the engine's scePthreadExit(0)
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "frame_graph_run") {
        return reinterpret_cast<u64>(&TaskGraphRun);
    }
    if (n == "frame_worker_main") {
        return reinterpret_cast<u64>(&WorkerMain);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"graph", {{"runs", graph_runs.load()}, {"nodes", graph_nodes.load()}, {"ran", graph_ran.load()}, {"polls", graph_polls.load()},
                       {"failed", graph_failed.load()}}},
            {"workers", {{"threads", worker_threads.load()}, {"jobs", worker_jobs.load()}, {"blocked", worker_blocked.load()}, {"idles", worker_idles.load()},
                         {"exits", worker_exits.load()}}}};
}

} // namespace Core::NativeFrame
