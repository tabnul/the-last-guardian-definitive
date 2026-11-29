// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17b: see native_loading.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_loading.h"

namespace Core::NativeLoading {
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
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_LOADING"); return e != nullptr && e[0] == '1'; }();
    return on;
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}
template <class... A>
u64 CallA(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}

constexpr u64 App = 0x069a1b40, Quit = 0x06af673c, ClassTable = 0x069ae948, NameTable = 0x02716230;
constexpr u64 OperatorNew = 0x024bd918, OperatorDelete = 0x024bd8a8, WaitSema = 0x024bf058, SignalSema = 0x024bf028, SetEventFlag = 0x024befd8;
constexpr u64 LoadResource = 0x01e1fe90, ReleaseExtra = 0x012841f0, ClassTableTick = 0x01d8f390, PauseBarrier = 0x015fed00, DeferredDelete = 0x01cd54c0,
              NameFree = 0x01e45a60, RequestResource = 0x01e1f190, RunScriptFile = 0x01d542a0, NameHash = 0x01e45080, NameIntern = 0x01e45240,
              CameraSetUp = 0x01d1b720, RunCommand = 0x01d19470, PopEvent = 0x013c8d70;

std::atomic<u64> threads_started{0}, threads_ended{0}, requests{0}, loads{0}, run_here{0}, dropped{0}, to_ring{0}, ring_full{0}, kicks{0},
    completed{0}, sleeps{0}, paused_waits{0}, pending_calls{0}, task_runs{0}, watcher_events{0}, idle_frames{0};

/// The engine's lock words here: 0 -> 1, else a 100 us wait and again; released 1 -> 0.
void Lock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}
void Unlock(u64 word) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(held, 0);
}
void Add(u64 word, s32 delta) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(word)).fetch_add(delta);
}

/// A counted engine object's last reference dropped: on a thread that may (TCB - 0x48 bit 0) marked dead and destroyed (slot + 0x10), else the
/// engine's deferred delete.
void Release(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(object) + 0x10))(object);
    } else {
        CallA(DeferredDelete, object);
    }
}
void NameUnref(u32 id) {
    if (id != 0 && std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTable) + 0x20ull * id + 0x10)).fetch_sub(1) == 1) {
        CallA(NameFree, u64{id});
    }
}

/// A finished request's resources: its extra state (+ 0x28), its resource reference (+ 0x20), its name (+ 0, cleared when `clear_name`).
void FinishRequest(u64 req, bool clear_name) {
    CallA(ReleaseExtra, req + 0x28);
    if (const u64 resource = R<u64>(req + 0x20); resource != 0) {
        W<u64>(req + 0x20, 0);
        Release(resource);
    }
    if (const u32 name = R<u32>(req); name != 0) {
        NameUnref(name);
        if (clear_name) {
            W<u32>(req, 0);
        }
    }
}
void RunCallback(u64 req) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(R<u64>(req + 8))(R<u64>(req + 0x20), R<u64>(req + 0x10), req);
}
bool Paused() {
    return (R<u32>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x10c) & 1) != 0 && R<u32>(Global(Quit)) == 0;
}

} // namespace

u64 PS4_SYSV_ABI Kick(u64 loader, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    kicks.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(loader + 0x30) == 0) {
        // no loader thread busy: a queue with requests wakes its thread (thread 1: + 0x20, thread 0: + 0x28)
        for (const u64 q : {u64{0}, u64{0x8010}}) {
            Lock(loader + q + 0x8040);
            const bool waiting = R<u32>(loader + q + 0x8038) != R<u32>(loader + q + 0x803c);
            Unlock(loader + q + 0x8040);
            if (waiting) {
                CallA(SignalSema, R<u64>(loader + (q != 0 ? 0x28 : 0x20)), u64{1});
            }
        }
    }
    // the completion ring: each request's callback, then the request freed
    for (;;) {
        Lock(loader + 0x12060);
        u64 req = 0;
        const u32 read = R<u32>(loader + 0x12058);
        const bool empty = read == R<u32>(loader + 0x1205c);
        if (!empty) {
            req = R<u64>(loader + 0x10058 + 8ull * (read & 0x3ff));
            W<u32>(loader + 0x12058, read + 1);
        }
        Unlock(loader + 0x12060);
        if (empty) {
            break;
        }
        RunCallback(req);
        FinishRequest(req, true);
        CallA(OperatorDelete, req);
        completed.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(R<u64>(R<u64>(Global(App)) + 0x50) + 0x1b8, 0);
    return 1;
}

u64 PS4_SYSV_ABI LoaderThread(u64 loader, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    threads_started.fetch_add(1, std::memory_order_relaxed);
    const u32 number = std::atomic_ref<u32>(*reinterpret_cast<u32*>(loader + 0x1206c)).fetch_add(1);
    const u64 tcb = GuestTcb();
    W<u8>(tcb - 0x38, 1);
    W<u8>(tcb - 0x48, 0);
    // the thread's own record (0x18 bytes: zero, the thread allocator's table index at + 0x10)
    const u64 record = CallA(OperatorNew, u64{0x18});
    std::memset(reinterpret_cast<void*>(record), 0, 16);
    const u64 allocator = R<u64>(tcb - 0x40);
    W<u32>(record + 0x10, allocator != 0 ? R<u32>(allocator + 0x18) : 0);
    W<u32>(record + 0x14, 0);
    W<u64>(tcb - 0x30, record);
    const bool first = number == 0;
    const u64 q = first ? 0x8010 : 0;
    const u64 busy = loader + 0x30, lock = loader + q + 0x8040, rd = loader + q + 0x8038, wr = loader + q + 0x803c;
    const u64 sema = R<u64>(loader + 0x20 + (first ? 8 : 0));
    Add(busy, -1);
    u32 base = 0;
    bool counted_busy = false;
    for (;;) {
        // loading paused: 50 ms waits; after 7 of them this thread counts as busy until the pause ends
        u32 left = 7 - base;
        while (Paused()) {
            paused_waits.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (--left == 0) {
                counted_busy = true;
                Add(busy, 1);
                base = 7;
                left = 7 - base;
            }
        }
        if (counted_busy) {
            Add(busy, -1);
        }
        Lock(lock);
        const bool empty = R<u32>(rd) == R<u32>(wr);
        Unlock(lock);
        if (empty) {
            sleeps.fetch_add(1, std::memory_order_relaxed);
            CallA(WaitSema, sema, u64{1}, u64{0});
        } else {
            // past the pause barrier, busy, one request
            CallA(PauseBarrier, loader + 0x12068);
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(loader + 0x12068)).exchange(0);
            Add(busy, 1);
            Lock(lock);
            u64 req = 0;
            if (const u32 read = R<u32>(rd); read != R<u32>(wr)) {
                req = R<u64>(loader + q + 0x38 + 8ull * (read & 0xfff));
                W<u32>(rd, read + 1);
            }
            Unlock(lock);
            if (req != 0) {
                requests.fetch_add(1, std::memory_order_relaxed);
                if (R<u32>(req + 0x1c) == 0) {
                    loads.fetch_add(1, std::memory_order_relaxed);
                    CallA(LoadResource, R<u64>(R<u64>(Global(App)) + 0x38), req + 0x20, req, u64{0});
                }
                if (R<u64>(req + 8) == 0) {
                    dropped.fetch_add(1, std::memory_order_relaxed);
                    FinishRequest(req, false);
                    CallA(OperatorDelete, req);
                    CallA(ClassTableTick, R<u64>(Global(ClassTable)), u64{0});
                } else if (R<u32>(req + 0x18) != 0) {
                    run_here.fetch_add(1, std::memory_order_relaxed);
                    RunCallback(req);
                    FinishRequest(req, false);
                    CallA(OperatorDelete, req);
                    CallA(ClassTableTick, R<u64>(Global(ClassTable)), u64{0});
                } else {
                    // the callback runs in the frame (the kick): onto the completion ring, when it has room
                    CallA(ClassTableTick, R<u64>(Global(ClassTable)), u64{0});
                    Lock(loader + 0x12060);
                    const u32 write = R<u32>(loader + 0x1205c);
                    if (static_cast<s32>(write - R<u32>(loader + 0x12058)) <= 0x3ff) {
                        W<u32>(loader + 0x1205c, write + 1);
                        W<u64>(loader + 0x10058 + 8ull * (write & 0x3ff), req);
                        to_ring.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        ring_full.fetch_add(1, std::memory_order_relaxed); // the engine drops it too
                    }
                    Unlock(loader + 0x12060);
                }
                Kick(loader, 0, 0, 0, 0, 0, 0, 0);
            }
            Add(busy, -1);
        }
        counted_busy = false;
        base = 0;
        if (R<u32>(Global(Quit)) != 0) {
            if (const u64 own = R<u64>(tcb - 0x30); own != 0) {
                CallA(ReleaseExtra, own);
                CallA(OperatorDelete, own);
            }
            W<u64>(tcb - 0x30, 0);
            CallA(SetEventFlag, R<u64>(loader + 0x10), u64{1});
            threads_ended.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
    }
}

u64 PS4_SYSV_ABI Pending(u64 loader, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    pending_calls.fetch_add(1, std::memory_order_relaxed);
    u32 n = 0;
    for (const u64 q : {u64{0}, u64{0x8010}}) {
        Lock(loader + q + 0x8040);
        n += R<u32>(loader + q + 0x803c) - R<u32>(loader + q + 0x8038);
        Unlock(loader + q + 0x8040);
    }
    return (1ull << 63) | n;
}

namespace {
/// An object whose class chain (+ 0x18, each class's parent at + 0) holds the class `global` (a class pointer kept in that global).
bool IsA(u64 object, u64 global) {
    const u64 wanted = R<u64>(Global(global));
    for (u64 c = R<u64>(object + 0x18); c != 0; c = R<u64>(c)) {
        if (c == wanted) {
            return true;
        }
    }
    return false;
}
const char* NameText(u32 id) {
    return reinterpret_cast<const char*>(R<u64>(Global(NameTable) + 0x20ull * id));
}
u64 NameObject(u32 id) {
    return R<u64>(Global(NameTable) + 0x20ull * id + 0x18);
}
/// A file the development file watcher reports as changed (event type in 0x069a25e0): an asset already loaded (or one marked + 0x16 bit 2, or on a
/// loading thread) is loaded again when it is a resource (class 0x069f2db8); one not loaded yet: if the file exists under the data root, a ".lua"
/// file is run again by the script system, anything else requested.
void FileChanged(u64 manager, u64 event) {
    const u32 name = R<u32>(event + 0x18);
    const u64 object = NameObject(name);
    alignas(16) u64 out[2] = {};
    if (object != 0 && ((R<u8>(object + 0x16) & 4) != 0 || (R<u8>(GuestTcb() - 0x38) & 1) == 1)) {
        if (IsA(object, 0x069f2db8)) {
            CallA(RequestResource, manager, reinterpret_cast<u64>(out), event + 0x18, u64{1});
        }
        return;
    }
    const u64 app = R<u64>(Global(App));
    const char* file = NameText(R<u32>(event + 0x1c));
    char path[0x400];
    std::snprintf(path, sizeof(path), "%s/%s", NameText(R<u32>(R<u64>(app + 0xe8) + 0x90)), file);
    const u64 fs = R<u64>(app + 0x28);
    if (static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(R<u64>(fs) + 0x60))(fs, reinterpret_cast<u64>(path))) != 0) {
        return;
    }
    const size_t len = std::strlen(file);
    if (len >= 4 && std::strcmp(file + len - 4, ".lua") == 0) {
        CallA(RunScriptFile, R<u64>(app + 0x40), reinterpret_cast<u64>(NameText(name)), u64{0});
    } else {
        CallA(RequestResource, manager, reinterpret_cast<u64>(out), event + 0x18, u64{1});
    }
}
/// A camera file changed (event type in 0x069a25e4): the name after "\data_trico\" up to its extension is requested; a camera object (class
/// 0x069a1f80) is set up for the main camera (app + 0x108) unless it was (+ 0x24 bit 0); a camera of the live kind (0x069a1218) becomes the main
/// camera's active one (+ 0x2c8, counted) and the world is told by command.
void CameraChanged(u64 manager, u64 event) {
    const char* text = NameText(R<u32>(event + 0x18));
    const char* dot = std::strrchr(text, '.');
    const char* root = std::strstr(text, "\\data_trico\\");
    if (root == nullptr || dot == nullptr || !(root < dot)) {
        return;
    }
    char short_name[0x400];
    const size_t n = std::min<size_t>(static_cast<size_t>(dot - (root + 12)), sizeof(short_name) - 1);
    std::memcpy(short_name, root + 12, n);
    short_name[n] = 0;
    alignas(16) u64 id[2] = {};
    if (short_name[0] != 0) {
        const u64 hash = CallA(NameHash, reinterpret_cast<u64>(short_name));
        id[0] = static_cast<u32>(CallA(NameIntern, reinterpret_cast<u64>(short_name), hash & 0xffffffffu, u64{std::strlen(short_name)}, u64{0}));
    }
    alignas(16) u64 out[2] = {};
    const bool ok = static_cast<u32>(CallA(RequestResource, manager, reinterpret_cast<u64>(out), reinterpret_cast<u64>(id), u64{1})) != 0;
    if (const u32 name = static_cast<u32>(id[0]); name != 0) {
        NameUnref(name);
    }
    const u64 object = out[0];
    if (!ok || object == 0 || !IsA(object, 0x069a1f80)) {
        return;
    }
    const u64 app = R<u64>(Global(App));
    const u64 camera = R<u64>(app + 0x108);
    if ((R<u8>(object + 0x24) & 1) == 0) {
        CallA(CameraSetUp, object, camera, u64{0});
    }
    if (!IsA(object, 0x069a1218)) {
        return;
    }
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(camera + 0x2c8)).exchange(object);
    if (old != object) {
        if (R<u32>(object + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
        }
        Release(old);
    }
    char command[0x1000];
    std::snprintf(command, sizeof(command), "set _world.activeCamera %s", NameText(R<u32>(object + 0xc)));
    CallA(RunCommand, app, reinterpret_cast<u64>(command));
}
} // namespace

u64 PS4_SYSV_ABI ResourceTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    // the frame's resource task (ghidra 0x01d0b590): the file watcher's events (manager + 0x28, development reload), then the loader's kick and
    // the "still loading" state (+ 0x100: a busy loader thread or queued requests); when nothing loads the app hears "loaded" (vtable + 0x20) and a
    // one-shot "loaded" callback (+ 0x128, its value + 0x130) runs
    if (LegacyOn()) {
        return 0;
    }
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(App));
    const u64 manager = R<u64>(app + 0x38);
    if (const u64 events = R<u64>(manager + 0x28); events != 0) {
        alignas(16) u64 slot[2] = {};
        while (static_cast<u32>(CallA(PopEvent, events, reinterpret_cast<u64>(slot))) != 0) {
            const u64 event = slot[0];
            const u32 type = R<u32>(event + 0xc);
            watcher_events.fetch_add(1, std::memory_order_relaxed);
            if (type == R<u32>(Global(0x069a25e0))) {
                FileChanged(manager, event);
            } else if (type == R<u32>(Global(0x069a25e4))) {
                CameraChanged(manager, event);
            }
        }
        if (slot[0] != 0) {
            const u64 last = slot[0];
            slot[0] = 0;
            Release(last);
        }
    }
    u32 loading = 0;
    if (const u64 loader = R<u64>(manager + 0xf8); loader != 0) {
        Kick(loader, 0, 0, 0, 0, 0, 0, 0);
        loading = R<u32>(loader + 0x30) != 0 || static_cast<u32>(Pending(loader, 0, 0, 0, 0, 0, 0, 0)) != 0 ? 1 : 0;
        W<u32>(manager + 0x100, loading);
    } else {
        loading = R<u32>(manager + 0x100);
    }
    if (loading == 0) {
        idle_frames.fetch_add(1, std::memory_order_relaxed);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(R<u64>(app) + 0x20))(app, 1);
        if (const u64 done = R<u64>(manager + 0x128); done != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(done)(R<u64>(manager + 0x130));
            W<u64>(manager + 0x128, 0);
        }
    }
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "load_thread") {
        return reinterpret_cast<u64>(&LoaderThread);
    }
    if (n == "load_resource_task") {
        return reinterpret_cast<u64>(&ResourceTask);
    }
    if (n == "load_pending") {
        return reinterpret_cast<u64>(&Pending);
    }
    if (n == "load_kick") {
        return reinterpret_cast<u64>(&Kick);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"threads", {{"started", threads_started.load()}, {"ended", threads_ended.load()}, {"sleeps", sleeps.load()}, {"paused_waits", paused_waits.load()}}},
            {"requests", {{"taken", requests.load()}, {"loaded", loads.load()}, {"run_here", run_here.load()}, {"dropped", dropped.load()},
                          {"to_ring", to_ring.load()}, {"ring_full", ring_full.load()}}},
            {"kick", {{"calls", kicks.load()}, {"completed", completed.load()}}},
            {"task", {{"runs", task_runs.load()}, {"watcher_events", watcher_events.load()}, {"idle_frames", idle_frames.load()}, {"pending_calls", pending_calls.load()}}}};
}

} // namespace Core::NativeLoading
