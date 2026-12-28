// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17b: see native_loading.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "native/trims.h"
#include "native/native_intrin.h"
#ifndef _WIN32
#include <strings.h>
#define _stricmp strcasecmp // the same ASCII case-blind compare
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_c_path.h"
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
              CameraSetUp = 0x01d1b720, RunCommand = 0x01d19470, PopEvent = 0x013c8d70, PthreadSelf = 0x024bdbd8, MutexLock = 0x024bdbf8,
              MutexUnlock = 0x024bdbb8, LibcFree = 0x024bdc08, NamesPushBack = 0x0127f000, NamesErase = 0x0132dcb0, ClassTableNote = 0x01d8f280, PlayGoGetLocus = 0x024bf0a8;

std::atomic<u64> threads_started{0}, threads_ended{0}, requests{0}, loads{0}, run_here{0}, dropped{0}, to_ring{0}, ring_full{0}, kicks{0},
    completed{0}, sleeps{0}, paused_waits{0}, pending_calls{0}, task_runs{0}, watcher_events{0}, idle_frames{0},
    request_calls{0}, in_flight_waits{0}, hits{0}, loads_done{0}, no_file{0}, mip_waits{0}, playgo_runs{0}, playgo_checks{0};
std::atomic<u64> by_extension[8]{};

/// The engine's lock words here: 0 -> 1, else a 100 us wait and again; released 1 -> 0.
void Lock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    Core::Trims::LockWait wait{Core::Trims::Place::Loading};
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        wait.Step();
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
                        TLG_C_PATH("a17b_ring_full", "completion ring full");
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
            TLG_C_PATH("a17b_loader_quit", "loader thread quit");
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
            TLG_C_PATH("a17b_watcher_event", "file watcher event");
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

namespace {
void InFlightLock(u64 list) {
    Lock(list + 0x14);
}
/// The class table's recursive lock (0x069ae948: mutex + 0x201028, owner thread + 0x201030, depth + 0x201038).
void ClassTableLock(u64 table) {
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(table + 0x201030) != self) {
        CallA(MutexLock, table + 0x201028);
        W<u64>(table + 0x201030, self);
    }
    W<s32>(table + 0x201038, R<s32>(table + 0x201038) + 1);
}
void ClassTableUnlock(u64 table) {
    W<s32>(table + 0x201038, R<s32>(table + 0x201038) - 1);
    if (R<s32>(table + 0x201038) == 0) {
        W<u64>(table + 0x201030, 0);
        CallA(MutexUnlock, table + 0x201028);
    }
}
/// The in-flight names (manager + 0xe0: names + 0, count + 8; its lock + 0x14), one per resource being requested.
s32 InFlightIndex(u64 list, u32 name) {
    const u32 n = R<u32>(list + 8);
    for (u32 i = 0; i < n; ++i) {
        if (R<u32>(R<u64>(list) + 4ull * i) == name) {
            return static_cast<s32>(i);
        }
    }
    return -1;
}
/// While the loader is short of GPU memory (the pool's free size at or under 0x11a00000) a loader thread waits for mip maps to be dropped: 100 ms
/// at a time, until the pool has room, a "mip maps removed" signal (+ 0x10c bit 2: then 33 ms more), or 22 waits.
void WaitRemoveMipmaps(u64 manager) {
    std::atomic_ref<u32> state(*reinterpret_cast<u32*>(manager + 0x10c));
    state.fetch_and(~4u);
    for (u32 waits = 0;; ++waits) {
        if (R<s64>(R<u64>(R<u64>(Global(0x0689eed8)) + 0x2c8) + 0x100d0) <= 0x11a00000) {
            state.fetch_or(2u);
        } else {
            state.fetch_and(~2u);
        }
        if ((state.load() & 2) == 0) {
            break;
        }
        mip_waits.fetch_add(1, std::memory_order_relaxed);
        if (Core::DebugServer::PresentCount() != 0) { // before the first frame the free-space snapshot is still 0 (set at device start): a normal wait
            TLG_C_PATH("a17b_mip_wait", "GPU memory wait (WaitRemoveMipmaps): garlic free snapshot {:#x}, presents {}",
                       R<s64>(R<u64>(R<u64>(Global(0x0689eed8)) + 0x2c8) + 0x100d0), Core::DebugServer::PresentCount());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if ((state.load() & 4) != 0) {
            state.fetch_and(~4u);
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            break;
        }
        if (waits + 1 >= 0x16) {
            LOG_WARNING(Core, "WaitRemoveMipmaps timeout");
            break;
        }
    }
    state.fetch_and(~2u);
}
/// The data file for a resource name: "<asset root>/<name>.*" listed by the file system (vtable + 0xa0); a listing holding a folder (kind 1)
/// counts as none; else the last entry's extension is taken. `path` gets "<root>/<name>.<ext>"; returns the extension (inside `path`) or null.
const char* FindDataFile(u64 app, u32 name, char* path, size_t size) {
    std::snprintf(path, size - 1, "%s/%s.*", NameText(R<u32>(R<u64>(app + 0xe8) + 0x94)), NameText(name));
    struct Listing {
        u64 entries;
        u32 count;
        u32 pad;
        u32 allocator;
        u32 zero;
    };
    alignas(16) Listing list{};
    const u64 allocator = R<u64>(GuestTcb() - 0x40);
    list.allocator = allocator != 0 ? R<u32>(allocator + 0x18) : 0;
    const u64 fs = R<u64>(app + 0x28);
    const s32 listed = static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(R<u64>(R<u64>(fs) + 0xa0))(
        fs, reinterpret_cast<u64>(path), 0, reinterpret_cast<u64>(&list), 0));
    const char* ext = nullptr;
    bool folder = false;
    u64 last = 0;
    if (listed != 0 && list.count != 0) {
        for (u32 i = 0; i < list.count; ++i) {
            if (R<u32>(list.entries + 0x28ull * i) == 1) {
                folder = true;
                break;
            }
        }
        last = folder ? 0 : list.entries + 0x28ull * (list.count - 1);
    }
    if (!folder) {
        const size_t len = std::strlen(path);
        path[len - 2] = 0; // ".*" off
        if (last != 0) {
            if (const char* dot = std::strrchr(NameText(R<u32>(last + 4)), '.'); dot != nullptr) {
                std::strncat(path, dot, size - std::strlen(path) - 1);
            }
            ext = path + len - 1;
        }
    }
    for (u32 i = 0; i < list.count; ++i) {
        const u64 entry_name = list.entries + 0x28ull * i + 4;
        if (const u32 id = R<u32>(entry_name); id != 0) {
            NameUnref(id);
            W<u32>(entry_name, 0);
        }
    }
    if (list.entries != 0) {
        // the listing's memory: an engine allocator block (header kind 10) back to its allocator, else the C library's
        const u32 header = R<u32>(list.entries - 0x10);
        const u64 owner = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
        if (owner != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(R<u64>(R<u64>(owner) + 0x30))(owner, list.entries, 1);
        } else {
            W<u8>(list.entries - 0x10, static_cast<u8>(header) | 0x80);
            CallA(LibcFree, list.entries - 0x10);
        }
    }
    return ext;
}
} // namespace

u64 PS4_SYSV_ABI Request(u64 manager, u64 out, u64 name_ptr, u64 flags_arg, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    request_calls.fetch_add(1, std::memory_order_relaxed);
    const u32 flags = static_cast<u32>(flags_arg);
    const u64 tcb = GuestTcb();
    // the thread allocator during a request: the "Assets" allocator (table slot 3) unless the thread's is the one of index 2
    u64 saved = R<u64>(tcb - 0x40);
    if (saved == 0) {
        saved = R<u64>(Global(0x069ac2c0));
        W<u64>(tcb - 0x40, saved);
    }
    if (R<u32>(saved + 0x18) != 2) {
        W<u64>(tcb - 0x40, R<u64>(Global(0x069ac2d8)));
    }
    const bool loader_thread = (R<u8>(tcb - 0x38) & 1) == 1;
    if (loader_thread && (R<u32>(manager + 0x10c) & 8) == 0) {
        WaitRemoveMipmaps(manager);
    }
    if (out != 0) {
        W<u64>(out, 0);
    }
    const u32 name = R<u32>(name_ptr);
    const u64 app = R<u64>(Global(App));
    if (name == 0 || R<u32>(app + 0x1f8) != 0) {
        W<u64>(tcb - 0x40, saved);
        return 1ull << 63;
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTable) + 0x20ull * name + 0x10)).fetch_add(1);
    // one request per name at a time: wait while another thread has it in flight, then mark it. The engine's own request does the same (100 us
    // steps); the waiting thread then finds the object the first one loaded and takes it without loading it again (issue 261: checked in a run,
    // same object, no second load, no reference taken here). An expected state, so an info line, not a rare event.
    const u64 list = R<u64>(app + 0x38) + 0xe0;
    InFlightLock(list);
    u32 in_flight_steps = 0;
    while (R<u32>(list + 8) != 0 && InFlightIndex(list, R<u32>(name_ptr)) >= 0) {
        ++in_flight_steps;
        in_flight_waits.fetch_add(1, std::memory_order_relaxed);
        if (in_flight_steps == 10000) { // 1 s: seen waits: 1-22 steps, under 3.5 ms; one this long means the other thread's load is stuck
            LOG_WARNING(Core, "loading: still waiting after 1 s for name {}, which another thread is loading", name);
        }
        Unlock(list + 0x14);
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        InFlightLock(list);
    }
    if (in_flight_steps != 0) {
        static std::atomic<u32> in_flight_notes{0};
        if (in_flight_notes.fetch_add(1, std::memory_order_relaxed) < 5) {
            LOG_INFO(Core, "loading: name {} was being loaded by another thread; waited {} steps of 100 us, then looked it up again", name, in_flight_steps);
        }
    }
    CallA(NamesPushBack, list, name_ptr);
    Unlock(list + 0x14);
    // what is there already: on a loader thread any object of that name (counted in the class table), elsewhere only a resource (+ 0x16 bit 2)
    u64 found = 0;
    if (loader_thread) {
        const u64 table = R<u64>(Global(ClassTable));
        ClassTableLock(table);
        if (const u64 object = NameObject(R<u32>(name_ptr)); object != 0) {
            CallA(ClassTableNote, u64{R<u32>(R<u64>(Global(ClassTable)) + 0x1024)}, object);
            found = object;
        }
        ClassTableUnlock(R<u64>(Global(ClassTable)));
    } else if (const u64 object = NameObject(R<u32>(name_ptr)); object != 0 && (R<u8>(object + 0x16) & 4) != 0) {
        found = object;
    }
    u64 result = 0, object = 0;
    const u32 load_flags = (found != 0 && (flags & 2) == 0 ? 0u : 1u) | flags;
    if ((load_flags & 1) == 0) {
        // there and no reload asked: away from the loader threads it waits (1 ms steps) until it is loaded or nothing loads any more
        hits.fetch_add(1, std::memory_order_relaxed);
        if (!loader_thread && (R<u8>(found + 0x16) & 2) == 0) {
            do {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                const u64 loader = R<u64>(manager + 0xf8);
                if (R<u32>(loader + 0x30) == 0 && static_cast<u32>(Pending(loader, 0, 0, 0, 0, 0, 0, 0)) == 0) {
                    break;
                }
            } while ((R<u8>(found + 0x16) & 2) == 0);
        }
        object = found;
        result = 1;
    } else {
        // load it: the app hears "loading", the data file is found and handed to the loader for its extension (manager + 0xc8, 0x18 each:
        // extension + 0, loader + 0x10), the "loaded" hook (+ 0x118, its value + 0x120) runs and the object is marked loaded (+ 0x16 bit 1)
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(R<u64>(app) + 0x20))(app, 0);
        char path[0x400];
        if (const char* ext = FindDataFile(app, R<u32>(name_ptr), path, sizeof(path)); ext != nullptr) {
            loads_done.fetch_add(1, std::memory_order_relaxed);
            object = found;
            const u64 loaders = R<u64>(manager + 0xc8);
            for (u32 i = 0, n = R<u32>(manager + 0xd0); i < n; ++i) {
                if (_stricmp(ext, reinterpret_cast<const char*>(R<u64>(loaders + 0x18ull * i))) == 0) {
                    by_extension[std::min<u32>(i, 7)].fetch_add(1, std::memory_order_relaxed);
                    object = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(R<u64>(loaders + 0x18ull * i + 0x10))(
                        found, name_ptr, reinterpret_cast<u64>(path), load_flags);
                    break;
                }
            }
            if (object != 0) {
                if (const u64 hook = R<u64>(manager + 0x118); hook != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(hook)(object, R<u64>(manager + 0x120));
                }
                W<u8>(object + 0x16, R<u8>(object + 0x16) | 2);
            }
            result = 1;
        } else {
            no_file.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (result != 0 && out != 0) {
        W<u64>(out, object);
    }
    // no longer in flight
    const u64 done_list = R<u64>(R<u64>(Global(App)) + 0x38) + 0xe0;
    InFlightLock(done_list);
    for (u32 i = R<u32>(done_list + 8); i-- > 0;) {
        if (R<u32>(R<u64>(done_list) + 4ull * i) == name) {
            CallA(NamesErase, done_list, u64{i});
            break;
        }
    }
    Unlock(done_list + 0x14);
    NameUnref(name);
    W<u64>(tcb - 0x40, saved);
    return (1ull << 63) | result;
}

u64 PS4_SYSV_ABI Load(u64 manager, u64 slot, u64 name_ptr, u64 flags, u64, u64, u64, u64) {
    // a request that keeps its result (ghidra 0x01e1fe90: manager, counted slot, name, flags): the request with flag 0x80, the object (or none)
    // into the slot; on a loader thread its class table position is restored after
    if (LegacyOn()) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    const bool loader_thread = (R<u8>(tcb - 0x38) & 1) == 1;
    const u32 mark = loader_thread ? R<u32>(R<u64>(tcb - 0x30) + 8) : 0;
    alignas(16) u64 out[2] = {};
    const u32 ok = static_cast<u32>(Request(manager, reinterpret_cast<u64>(out), name_ptr, (flags & 0xffffffffu) | 0x80, 0, 0, 0, 0));
    const u64 object = ok != 0 ? out[0] : 0;
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(object);
    if (old != object) {
        if (object != 0 && R<u32>(object + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
        }
        Release(old);
    }
    if (loader_thread) {
        CallA(ClassTableTick, R<u64>(Global(ClassTable)), u64{mark});
    }
    return (1ull << 63) | ok;
}

u64 PS4_SYSV_ABI PlayGoThread(u64 playgo, u64, u64, u64, u64, u64, u64, u64) {
    // the PlayGo watcher thread (ghidra 0x01dd5500, rdi = the PlayGo object: + 8 its handle, + 0x14 the 27 chunks' locations, + 0x38 its
    // semaphore, + 0x48 its state, 2 = stop): woken by the semaphore, it asks where each chunk not yet on the local disk (location 3) is now,
    // stores the answers and tells the file system (vtable + 0xe8) to look again
    if (LegacyOn()) {
        return 0;
    }
    playgo_runs.fetch_add(1, std::memory_order_relaxed);
    CallA(WaitSema, R<u64>(playgo + 0x38), u64{1}, u64{0});
    while (std::atomic_ref<u32>(*reinterpret_cast<u32*>(playgo + 0x48)).load() != 2) {
        alignas(32) u16 chunks[0x20] = {};
        alignas(32) u8 loci[0x20] = {};
        u32 n = 0;
        for (u16 c = 0; c < 0x1b; ++c) {
            if (R<u8>(playgo + 0x14 + c) != 3) {
                chunks[n++] = c;
            }
        }
        if (n != 0) {
            playgo_checks.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17b_playgo_check", "PlayGo chunk check");
            CallA(PlayGoGetLocus, u64{R<u32>(playgo + 8)}, reinterpret_cast<u64>(chunks), u64{n}, reinterpret_cast<u64>(loci));
            for (u32 i = 0; i < n; ++i) {
                W<u8>(playgo + 0x14 + chunks[i], loci[i]);
            }
            const u64 fs = R<u64>(R<u64>(Global(App)) + 0x28);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(fs) + 0xe8))(fs);
        }
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(playgo + 0x48)).exchange(0);
        CallA(WaitSema, R<u64>(playgo + 0x38), u64{1}, u64{0});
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
    if (n == "load_request") {
        return reinterpret_cast<u64>(&Request);
    }
    if (n == "load_load") {
        return reinterpret_cast<u64>(&Load);
    }
    if (n == "load_playgo_thread") {
        return reinterpret_cast<u64>(&PlayGoThread);
    }
    if (n == "load_kick") {
        return reinterpret_cast<u64>(&Kick);
    }
    return 0;
}

nlohmann::json Report() {
    // the loaders by data file extension (manager + 0xc8, 0x18 each), as ghidra addresses
    nlohmann::json loaders = nlohmann::json::object();
    if (const u64 app = R<u64>(Global(App)); app != 0) {
        if (const u64 manager = R<u64>(app + 0x38); manager != 0) {
            for (u32 i = 0, n = R<u32>(manager + 0xd0); i < n && i < 64; ++i) {
                const u64 e = R<u64>(manager + 0xc8) + 0x18ull * i;
                loaders[reinterpret_cast<const char*>(R<u64>(e))] = {{"ghidra", fmt::format("{:x}", R<u64>(e + 0x10) - NativeDraw::ImageBase() + 0x1000000)},
                                                                     {"loads", by_extension[std::min<u32>(i, 7)].load()}};
            }
        }
    }
    return {{"enabled", !LegacyOn()}, {"extension_loaders", loaders},
            {"threads", {{"started", threads_started.load()}, {"ended", threads_ended.load()}, {"sleeps", sleeps.load()}, {"paused_waits", paused_waits.load()}}},
            {"requests", {{"taken", requests.load()}, {"loaded", loads.load()}, {"run_here", run_here.load()}, {"dropped", dropped.load()},
                          {"to_ring", to_ring.load()}, {"ring_full", ring_full.load()}}},
            {"kick", {{"calls", kicks.load()}, {"completed", completed.load()}}},
            {"playgo", {{"threads", playgo_runs.load()}, {"checks", playgo_checks.load()}}},
            {"request", {{"calls", request_calls.load()}, {"hits", hits.load()}, {"loaded", loads_done.load()}, {"no_file", no_file.load()},
                         {"in_flight_waits", in_flight_waits.load()}, {"mip_waits", mip_waits.load()}}},
            {"task", {{"runs", task_runs.load()}, {"watcher_events", watcher_events.load()}, {"idle_frames", idle_frames.load()}, {"pending_calls", pending_calls.load()}}}};
}

} // namespace Core::NativeLoading
