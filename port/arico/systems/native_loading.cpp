// SPDX-License-Identifier: GPL-2.0-or-later
// See native_loading.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"
#include "arico/diag/trims.h"
#ifndef _WIN32
#include <strings.h>
#define _stricmp strcasecmp // the same ASCII case-blind compare
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <string_view>
#include <thread>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/binding/allocator.h"
#include "arico/binding/camera.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/render_device.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_hooks.h"
#include "arico/systems/native_loading.h"

namespace Core::NativeLoading {
using namespace Core::Binding;
namespace {

using NativeGuest::CallA;
using NativeGuest::FreeBlock;
using NativeGuest::Global;
using NativeGuest::GuestTcb;
using NativeGuest::R;
using NativeGuest::SetThreadDestroys;
using NativeGuest::SetThreadLoads;
using NativeGuest::ThreadAllocatorPlace;
using NativeGuest::ThreadDestroys;
using NativeGuest::ThreadLoaderPlace;
using NativeGuest::ThreadLoads;
using NativeGuest::W;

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
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(NativeGuest::Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        CallA(At::DeferredDelete, object);
    }
}
void NameUnref(u32 id) {
    if (id != 0 && std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_sub(1) == 1) {
        CallA(At::NameFree, u64{id});
    }
}

/// A finished request's resources: its extra state (+ 0x28), its resource reference (+ 0x20), its name (+ 0, cleared when `clear_name`).
void FinishRequest(u64 req, bool clear_name) {
    CallA(At::ReleaseExtra, req + offsetof(LoadRequest, extra));
    if (const u64 resource = R<u64>(req + offsetof(LoadRequest, resource)); resource != 0) {
        W<u64>(req + offsetof(LoadRequest, resource), 0);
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
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(R<u64>(req + offsetof(LoadRequest, callback)))(R<u64>(req + offsetof(LoadRequest, resource)), R<u64>(req + offsetof(LoadRequest, callback_value)), req);
}
bool Paused() {
    return (R<u32>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, state_bits)) & 1) != 0 && R<u32>(Global(At::Quit)) == 0;
}

} // namespace

u64 PS4_SYSV_ABI Kick(u64 loader, u64, u64, u64, u64, u64, u64, u64) {
    kicks.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(loader + offsetof(ResourceLoader, busy_threads)) == 0) {
        // no loader thread busy: a queue with requests wakes its thread (thread 1: + 0x20, thread 0: + 0x28)
        for (const u64 q : {u64{0}, u64{sizeof(RequestQueue)}}) {
            Lock(loader + q + offsetof(ResourceLoader, queues[0].lock));
            const bool waiting = R<u32>(loader + q + offsetof(ResourceLoader, queues[0].read_index)) != R<u32>(loader + q + offsetof(ResourceLoader, queues[0].write_index));
            Unlock(loader + q + offsetof(ResourceLoader, queues[0].lock));
            if (waiting) {
                CallA(At::SignalSema, R<u64>(loader + (q != 0 ? offsetof(ResourceLoader, semaphores[1]) : offsetof(ResourceLoader, semaphores[0]))), u64{1});
            }
        }
    }
    // the completion ring: each request's callback, then the request freed
    for (;;) {
        Lock(loader + offsetof(ResourceLoader, done_lock));
        u64 req = 0;
        const u32 read = R<u32>(loader + offsetof(ResourceLoader, done_read_index));
        const bool empty = read == R<u32>(loader + offsetof(ResourceLoader, done_write_index));
        if (!empty) {
            req = R<u64>(loader + offsetof(ResourceLoader, done_ring) + 8ull * (read & 0x3ff));
            W<u32>(loader + offsetof(ResourceLoader, done_read_index), read + 1);
        }
        Unlock(loader + offsetof(ResourceLoader, done_lock));
        if (empty) {
            break;
        }
        RunCallback(req);
        FinishRequest(req, true);
        CallA(At::Delete, req);
        completed.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, load_pending), 0);
    return 1;
}

u64 PS4_SYSV_ABI LoaderThread(u64 loader, u64, u64, u64, u64, u64, u64, u64) {
    threads_started.fetch_add(1, std::memory_order_relaxed);
    const u32 number = std::atomic_ref<u32>(*reinterpret_cast<u32*>(loader + offsetof(ResourceLoader, threads_started))).fetch_add(1);
    const u64 tcb = GuestTcb();
    SetThreadLoads(tcb, true);
    SetThreadDestroys(tcb, false);
    // the thread's own record (0x18 bytes: zero, the thread allocator's table index at + 0x10)
    const u64 record = CallA(At::OperatorNew, u64{sizeof(LoaderThreadRecord)});
    std::memset(reinterpret_cast<void*>(record), 0, 16);
    const u64 allocator = R<u64>(ThreadAllocatorPlace(tcb));
    W<u32>(record + offsetof(LoaderThreadRecord, allocator_index), allocator != 0 ? R<u32>(allocator + offsetof(HeapAllocator, table_index)) : 0);
    W<u32>(record + offsetof(LoaderThreadRecord, count), 0);
    W<u64>(ThreadLoaderPlace(tcb), record);
    const bool first = number == 0;
    const u64 q = first ? sizeof(RequestQueue) : 0;
    const u64 busy = loader + offsetof(ResourceLoader, busy_threads), lock = loader + q + offsetof(ResourceLoader, queues[0].lock), rd = loader + q + offsetof(ResourceLoader, queues[0].read_index), wr = loader + q + offsetof(ResourceLoader, queues[0].write_index);
    const u64 sema = R<u64>(ItemAt<u64>(loader + offsetof(ResourceLoader, semaphores), first ? 1 : 0));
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
            CallA(At::WaitSema, sema, u64{1}, u64{0});
        } else {
            // past the pause barrier, busy, one request
            CallA(At::TakeLock, loader + offsetof(ResourceLoader, pause_barrier));
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(loader + offsetof(ResourceLoader, pause_barrier))).exchange(0);
            Add(busy, 1);
            Lock(lock);
            u64 req = 0;
            if (const u32 read = R<u32>(rd); read != R<u32>(wr)) {
                req = R<u64>(loader + q + offsetof(ResourceLoader, queues) + 8ull * (read & 0xfff));
                W<u32>(rd, read + 1);
            }
            Unlock(lock);
            if (req != 0) {
                requests.fetch_add(1, std::memory_order_relaxed);
                if (R<u32>(req + offsetof(LoadRequest, no_load)) == 0) {
                    loads.fetch_add(1, std::memory_order_relaxed);
                    CallA(At::LoadResource, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)), req + offsetof(LoadRequest, resource), req, u64{0});
                }
                if (R<u64>(req + offsetof(LoadRequest, callback)) == 0) {
                    dropped.fetch_add(1, std::memory_order_relaxed);
                    FinishRequest(req, false);
                    CallA(At::Delete, req);
                    CallA(At::ClassTableTick, R<u64>(Global(At::ObjectManager)), u64{0});
                } else if (R<u32>(req + offsetof(LoadRequest, callback_on_loader)) != 0) {
                    run_here.fetch_add(1, std::memory_order_relaxed);
                    RunCallback(req);
                    FinishRequest(req, false);
                    CallA(At::Delete, req);
                    CallA(At::ClassTableTick, R<u64>(Global(At::ObjectManager)), u64{0});
                } else {
                    // the callback runs in the frame (the kick): onto the completion ring, when it has room
                    CallA(At::ClassTableTick, R<u64>(Global(At::ObjectManager)), u64{0});
                    Lock(loader + offsetof(ResourceLoader, done_lock));
                    const u32 write = R<u32>(loader + offsetof(ResourceLoader, done_write_index));
                    if (static_cast<s32>(write - R<u32>(loader + offsetof(ResourceLoader, done_read_index))) <= 0x3ff) {
                        W<u32>(loader + offsetof(ResourceLoader, done_write_index), write + 1);
                        W<u64>(loader + offsetof(ResourceLoader, done_ring) + 8ull * (write & 0x3ff), req);
                        to_ring.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        ring_full.fetch_add(1, std::memory_order_relaxed); // the engine drops it too
                        TLG_C_PATH("a17b_ring_full", "completion ring full");
                    }
                    Unlock(loader + offsetof(ResourceLoader, done_lock));
                }
                Kick(loader, 0, 0, 0, 0, 0, 0, 0);
            }
            Add(busy, -1);
        }
        counted_busy = false;
        base = 0;
        if (R<u32>(Global(At::Quit)) != 0) {
            if (const u64 own = R<u64>(ThreadLoaderPlace(tcb)); own != 0) {
                CallA(At::ReleaseExtra, own);
                CallA(At::Delete, own);
            }
            W<u64>(ThreadLoaderPlace(tcb), 0);
            CallA(At::SetEventFlag, R<u64>(loader + offsetof(ResourceLoader, quit_event)), u64{1});
            threads_ended.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17b_loader_quit", "loader thread quit");
            return 1;
        }
    }
}

u64 PS4_SYSV_ABI Pending(u64 loader, u64, u64, u64, u64, u64, u64, u64) {
    pending_calls.fetch_add(1, std::memory_order_relaxed);
    u32 n = 0;
    for (const u64 q : {u64{0}, u64{sizeof(RequestQueue)}}) {
        Lock(loader + q + offsetof(ResourceLoader, queues[0].lock));
        n += R<u32>(loader + q + offsetof(ResourceLoader, queues[0].write_index)) - R<u32>(loader + q + offsetof(ResourceLoader, queues[0].read_index));
        Unlock(loader + q + offsetof(ResourceLoader, queues[0].lock));
    }
    return (1ull << 63) | n;
}

namespace {
/// An object whose class chain (+ 0x18, each class's parent at + 0) holds the class `global` (a class pointer kept in that global).
bool IsA(u64 object, u64 global) {
    const u64 wanted = R<u64>(Global(global));
    for (u64 c = R<u64>(object + offsetof(CountedObject, class_record)); c != 0; c = R<u64>(c)) {
        if (c == wanted) {
            return true;
        }
    }
    return false;
}
const char* NameText(u32 id) {
    return reinterpret_cast<const char*>(R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id));
}
u64 NameObject(u32 id) {
    return R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, object));
}
/// A file the development file watcher reports as changed (event type in FileChangedEvent): an asset already loaded (or one marked + 0x16 bit 2, or on a
/// loading thread) is loaded again when it is a resource (class ResourceClass); one not loaded yet: if the file exists under the data root, a ".lua"
/// file is run again by the script system, anything else requested.
void FileChanged(u64 manager, u64 event) {
    const u32 name = R<u32>(event + offsetof(FileEvent, name));
    const u64 object = NameObject(name);
    alignas(16) u64 out[2] = {};
    if (object != 0 && ((R<u8>(object + offsetof(CountedObject, state_bits)) & 4) != 0 || ThreadLoads())) {
        if (IsA(object, At::ResourceClass)) {
            CallA(At::RequestResource, manager, reinterpret_cast<u64>(out), event + offsetof(FileEvent, name), u64{1});
        }
        return;
    }
    const u64 app = R<u64>(Global(At::App));
    const char* file = NameText(R<u32>(event + offsetof(FileEvent, file_name)));
    char path[0x400];
    std::snprintf(path, sizeof(path), "%s/%s", NameText(R<u32>(R<u64>(app + offsetof(GameApp, config)) + offsetof(GameConfig, data_root))), file);
    const u64 fs = R<u64>(app + offsetof(GameApp, file_system));
    if (static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(NativeGuest::Vcall(fs, offsetof(FileSystemFunctions, find)))(fs, reinterpret_cast<u64>(path))) != 0) {
        return;
    }
    const size_t len = std::strlen(file);
    if (len >= 4 && std::strcmp(file + len - 4, ".lua") == 0) {
        CallA(At::RunScriptFile, R<u64>(app + offsetof(GameApp, script_manager)), reinterpret_cast<u64>(NameText(name)), u64{0});
    } else {
        CallA(At::RequestResource, manager, reinterpret_cast<u64>(out), event + offsetof(FileEvent, name), u64{1});
    }
}
/// A camera file changed (event type in CameraChangedEvent): the name after "\data_trico\" up to its extension is requested; a camera object (class
/// NamedClass) is set up for the main camera (app + 0x108) unless it was (+ 0x24 bit 0); a camera of the live kind (CameraResourceClass) becomes the main
/// camera's active one (+ 0x2c8, counted) and the world is told by command.
void CameraChanged(u64 manager, u64 event) {
    const char* text = NameText(R<u32>(event + offsetof(FileEvent, name)));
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
        const u64 hash = CallA(At::NameHash, reinterpret_cast<u64>(short_name));
        id[0] = static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(short_name), hash & 0xffffffffu, u64{std::strlen(short_name)}, u64{0}));
    }
    alignas(16) u64 out[2] = {};
    const bool ok = static_cast<u32>(CallA(At::RequestResource, manager, reinterpret_cast<u64>(out), reinterpret_cast<u64>(id), u64{1})) != 0;
    if (const u32 name = static_cast<u32>(id[0]); name != 0) {
        NameUnref(name);
    }
    const u64 object = out[0];
    if (!ok || object == 0 || !IsA(object, At::NamedClass)) {
        return;
    }
    const u64 app = R<u64>(Global(At::App));
    const u64 camera = R<u64>(app + offsetof(GameApp, world));
    if ((R<u8>(object + offsetof(SceneCamera, state_bits)) & 1) == 0) {
        CallA(At::CameraSetUp, object, camera, u64{0});
    }
    if (!IsA(object, At::CameraResourceClass)) {
        return;
    }
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(camera + offsetof(World, active_camera))).exchange(object);
    if (old != object) {
        if (R<u32>(object + offsetof(SceneCamera, references)) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + offsetof(SceneCamera, references))).fetch_add(1);
        }
        Release(old);
    }
    char command[0x1000];
    std::snprintf(command, sizeof(command), "set _world.activeCamera %s", NameText(R<u32>(object + offsetof(SceneCamera, name))));
    CallA(At::RunCommand, app, reinterpret_cast<u64>(command));
}
} // namespace

u64 PS4_SYSV_ABI ResourceTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    // the frame's resource task: the file watcher's events (manager + 0x28, development reload), then the loader's kick and
    // the "still loading" state (+ 0x100: a busy loader thread or queued requests); when nothing loads the app hears "loaded" (vtable + 0x20) and a
    // one-shot "loaded" callback (+ 0x128, its value + 0x130) runs
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(At::App));
    const u64 manager = R<u64>(app + offsetof(GameApp, resource_manager));
    if (const u64 events = R<u64>(manager + offsetof(ResourceManager, watcher_events)); events != 0) {
        alignas(16) u64 slot[2] = {};
        while (static_cast<u32>(CallA(At::PopEvent, events, reinterpret_cast<u64>(slot))) != 0) {
            const u64 event = slot[0];
            const u32 type = R<u32>(event + offsetof(FileEvent, type));
            watcher_events.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17b_watcher_event", "file watcher event");
            if (type == R<u32>(Global(At::FileChangedEvent))) {
                FileChanged(manager, event);
            } else if (type == R<u32>(Global(At::CameraChangedEvent))) {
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
    if (const u64 loader = R<u64>(manager + offsetof(ResourceManager, loader)); loader != 0) {
        Kick(loader, 0, 0, 0, 0, 0, 0, 0);
        loading = R<u32>(loader + offsetof(ResourceLoader, busy_threads)) != 0 || static_cast<u32>(Pending(loader, 0, 0, 0, 0, 0, 0, 0)) != 0 ? 1 : 0;
        W<u32>(manager + offsetof(ResourceManager, still_loading), loading);
    } else {
        loading = R<u32>(manager + offsetof(ResourceManager, still_loading));
    }
    if (loading == 0) {
        idle_frames.fetch_add(1, std::memory_order_relaxed);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(NativeGuest::Vcall(app, offsetof(AppFunctions, loading_changed)))(app, 1);
        if (const u64 done = R<u64>(manager + offsetof(ResourceManager, all_loaded_callback)); done != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(done)(R<u64>(manager + offsetof(ResourceManager, all_loaded_value)));
            W<u64>(manager + offsetof(ResourceManager, all_loaded_callback), 0);
        }
    }
    return 1ull << 63;
}

namespace {
void InFlightLock(u64 list) {
    Lock(list + offsetof(GameArray, lock));
}
/// The class table's recursive lock (ObjectManager: mutex + 0x201028, owner thread + 0x201030, depth + 0x201038).
void ClassTableLock(u64 table) {
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(table + offsetof(ClassRegistry, lock.holder)) != self) {
        CallA(At::MutexLock, table + offsetof(ClassRegistry, lock));
        W<u64>(table + offsetof(ClassRegistry, lock.holder), self);
    }
    W<s32>(table + offsetof(ClassRegistry, lock.depth), R<s32>(table + offsetof(ClassRegistry, lock.depth)) + 1);
}
void ClassTableUnlock(u64 table) {
    W<s32>(table + offsetof(ClassRegistry, lock.depth), R<s32>(table + offsetof(ClassRegistry, lock.depth)) - 1);
    if (R<s32>(table + offsetof(ClassRegistry, lock.depth)) == 0) {
        W<u64>(table + offsetof(ClassRegistry, lock.holder), 0);
        CallA(At::MutexUnlock, table + offsetof(ClassRegistry, lock));
    }
}
/// The in-flight names (manager + 0xe0: names + 0, count + 8; its lock + 0x14), one per resource being requested.
s32 InFlightIndex(u64 list, u32 name) {
    const u32 n = R<u32>(list + offsetof(GameArray, count));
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
    std::atomic_ref<u32> state(*reinterpret_cast<u32*>(manager + offsetof(ResourceManager, state_bits)));
    state.fetch_and(~4u);
    for (u32 waits = 0;; ++waits) {
        if (R<s64>(R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, graphics_device)) + offsetof(GpuPool, free_bytes)) <= 0x11a00000) {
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
                       R<s64>(R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, graphics_device)) + offsetof(GpuPool, free_bytes)), Core::DebugServer::PresentCount());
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
    std::snprintf(path, size - 1, "%s/%s.*", NameText(R<u32>(R<u64>(app + offsetof(GameApp, config)) + offsetof(GameConfig, asset_root))), NameText(name));
    struct Listing {
        u64 entries;
        u32 count;
        u32 pad;
        u32 allocator;
        u32 zero;
    };
    alignas(16) Listing list{};
    const u64 allocator = R<u64>(ThreadAllocatorPlace());
    list.allocator = allocator != 0 ? R<u32>(allocator + offsetof(HeapAllocator, table_index)) : 0;
    const u64 fs = R<u64>(app + offsetof(GameApp, file_system));
    const s32 listed = static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(NativeGuest::Vcall(fs, offsetof(FileSystemFunctions, list_folder)))(
        fs, reinterpret_cast<u64>(path), 0, reinterpret_cast<u64>(&list), 0));
    const char* ext = nullptr;
    bool folder = false;
    u64 last = 0;
    if (listed != 0 && list.count != 0) {
        for (u32 i = 0; i < list.count; ++i) {
            if (R<u32>(list.entries + sizeof(FileListEntry) * i) == 1) {
                folder = true;
                break;
            }
        }
        last = folder ? 0 : list.entries + sizeof(FileListEntry) * (list.count - 1);
    }
    if (!folder) {
        const size_t len = std::strlen(path);
        path[len - 2] = 0; // ".*" off
        if (last != 0) {
            if (const char* dot = std::strrchr(NameText(R<u32>(last + offsetof(FileListEntry, name))), '.'); dot != nullptr) {
                std::strncat(path, dot, size - std::strlen(path) - 1);
            }
            ext = path + len - 1;
        }
    }
    for (u32 i = 0; i < list.count; ++i) {
        const u64 entry_name = list.entries + sizeof(FileListEntry) * i + offsetof(FileListEntry, name);
        if (const u32 id = R<u32>(entry_name); id != 0) {
            NameUnref(id);
            W<u32>(entry_name, 0);
        }
    }
    if (list.entries != 0) {
        // the listing's memory: an engine allocator block (header kind 10) back to its allocator, else the C library's
        FreeBlock(list.entries);
    }
    return ext;
}
} // namespace

u64 PS4_SYSV_ABI Request(u64 manager, u64 out, u64 name_ptr, u64 flags_arg, u64, u64, u64, u64) {
    request_calls.fetch_add(1, std::memory_order_relaxed);
    const u32 flags = static_cast<u32>(flags_arg);
    const u64 tcb = GuestTcb();
    // the thread allocator during a request: the "Assets" allocator (table slot 3) unless the thread's is the one of index 2
    u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
    if (saved == 0) {
        saved = R<u64>(Global(At::Allocators));
        W<u64>(ThreadAllocatorPlace(tcb), saved);
    }
    if (R<u32>(saved + offsetof(HeapAllocator, table_index)) != 2) {
        W<u64>(ThreadAllocatorPlace(tcb), R<u64>(Global(At::LoadingAllocator)));
    }
    const bool loader_thread = ThreadLoads(tcb);
    if (loader_thread && (R<u32>(manager + offsetof(ResourceManager, state_bits)) & 8) == 0) {
        WaitRemoveMipmaps(manager);
    }
    if (out != 0) {
        W<u64>(out, 0);
    }
    const u32 name = R<u32>(name_ptr);
    const u64 app = R<u64>(Global(At::App));
    if (name == 0 || R<u32>(app + offsetof(GameApp, exit_wanted)) != 0) {
        W<u64>(ThreadAllocatorPlace(tcb), saved);
        return 1ull << 63;
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * name + offsetof(NameEntry, references))).fetch_add(1);
    // one request per name at a time: wait while another thread has it in flight, then mark it. The engine's own request does the same (100 us
    // steps); the waiting thread then finds the object the first one loaded and takes it without loading it again (issue 261: checked in a run,
    // same object, no second load, no reference taken here). An expected state, so an info line, not a rare event.
    const u64 list = R<u64>(app + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, names_in_flight);
    InFlightLock(list);
    u32 in_flight_steps = 0;
    while (R<u32>(list + offsetof(GameArray, count)) != 0 && InFlightIndex(list, R<u32>(name_ptr)) >= 0) {
        ++in_flight_steps;
        in_flight_waits.fetch_add(1, std::memory_order_relaxed);
        if (in_flight_steps == 10000) { // 1 s: seen waits: 1-22 steps, under 3.5 ms; one this long means the other thread's load is stuck
            LOG_WARNING(Core, "loading: still waiting after 1 s for name {}, which another thread is loading", name);
        }
        Unlock(list + offsetof(GameArray, lock));
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        InFlightLock(list);
    }
    if (in_flight_steps != 0) {
        static std::atomic<u32> in_flight_notes{0};
        if (in_flight_notes.fetch_add(1, std::memory_order_relaxed) < 5) {
            LOG_INFO(Core, "loading: name {} was being loaded by another thread; waited {} steps of 100 us, then looked it up again", name, in_flight_steps);
        }
    }
    CallA(At::NamesPushBack, list, name_ptr);
    Unlock(list + offsetof(GameArray, lock));
    // what is there already: on a loader thread any object of that name (counted in the class table), elsewhere only a resource (+ 0x16 bit 2)
    u64 found = 0;
    if (loader_thread) {
        const u64 table = R<u64>(Global(At::ObjectManager));
        ClassTableLock(table);
        if (const u64 object = NameObject(R<u32>(name_ptr)); object != 0) {
            CallA(At::ClassTableNote, u64{R<u32>(R<u64>(Global(At::ObjectManager)) + offsetof(ClassRegistry, position))}, object);
            found = object;
        }
        ClassTableUnlock(R<u64>(Global(At::ObjectManager)));
    } else if (const u64 object = NameObject(R<u32>(name_ptr)); object != 0 && (R<u8>(object + offsetof(CountedObject, state_bits)) & 4) != 0) {
        found = object;
    }
    u64 result = 0, object = 0;
    const u32 load_flags = (found != 0 && (flags & 2) == 0 ? 0u : 1u) | flags;
    if ((load_flags & 1) == 0) {
        // there and no reload asked: away from the loader threads it waits (1 ms steps) until it is loaded or nothing loads any more
        hits.fetch_add(1, std::memory_order_relaxed);
        if (!loader_thread && (R<u8>(found + offsetof(CountedObject, state_bits)) & 2) == 0) {
            do {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                const u64 loader = R<u64>(manager + offsetof(ResourceManager, loader));
                if (R<u32>(loader + offsetof(ResourceLoader, busy_threads)) == 0 && static_cast<u32>(Pending(loader, 0, 0, 0, 0, 0, 0, 0)) == 0) {
                    break;
                }
            } while ((R<u8>(found + offsetof(CountedObject, state_bits)) & 2) == 0);
        }
        object = found;
        result = 1;
    } else {
        // load it: the app hears "loading", the data file is found and handed to the loader for its extension (manager + 0xc8, 0x18 each:
        // extension + 0, loader + 0x10), the "loaded" hook (+ 0x118, its value + 0x120) runs and the object is marked loaded (+ 0x16 bit 1)
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(NativeGuest::Vcall(app, offsetof(AppFunctions, loading_changed)))(app, 0);
        char path[0x400];
        if (const char* ext = FindDataFile(app, R<u32>(name_ptr), path, sizeof(path)); ext != nullptr) {
            loads_done.fetch_add(1, std::memory_order_relaxed);
            object = found;
            const u64 loaders = R<u64>(manager + offsetof(ResourceManager, extension_loaders.data));
            for (u32 i = 0, n = R<u32>(manager + offsetof(ResourceManager, extension_loaders.count)); i < n; ++i) {
                if (_stricmp(ext, reinterpret_cast<const char*>(R<u64>(loaders + sizeof(ExtensionLoader) * i))) == 0) {
                    by_extension[std::min<u32>(i, 7)].fetch_add(1, std::memory_order_relaxed);
                    object = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(R<u64>(loaders + sizeof(ExtensionLoader) * i + offsetof(ExtensionLoader, load_function)))(
                        found, name_ptr, reinterpret_cast<u64>(path), load_flags);
                    break;
                }
            }
            if (object != 0) {
                if (const u64 hook = R<u64>(manager + offsetof(ResourceManager, loaded_hook)); hook != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(hook)(object, R<u64>(manager + offsetof(ResourceManager, loaded_hook_value)));
                }
                W<u8>(object + offsetof(CountedObject, state_bits), R<u8>(object + offsetof(CountedObject, state_bits)) | 2);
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
    const u64 done_list = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, names_in_flight);
    InFlightLock(done_list);
    for (u32 i = R<u32>(done_list + offsetof(GameArray, count)); i-- > 0;) {
        if (R<u32>(R<u64>(done_list) + 4ull * i) == name) {
            CallA(At::NamesErase, done_list, u64{i});
            break;
        }
    }
    Unlock(done_list + offsetof(GameArray, lock));
    NameUnref(name);
    W<u64>(ThreadAllocatorPlace(tcb), saved);
    return (1ull << 63) | result;
}

u64 PS4_SYSV_ABI Load(u64 manager, u64 slot, u64 name_ptr, u64 flags, u64, u64, u64, u64) {
    // a request that keeps its result (LoadResource: manager, counted slot, name, flags): the request with flag 0x80, the object (or none)
    // into the slot; on a loader thread its class table position is restored after
    const u64 tcb = GuestTcb();
    const bool loader_thread = ThreadLoads(tcb);
    const u32 mark = loader_thread ? R<u32>(R<u64>(ThreadLoaderPlace(tcb)) + offsetof(LoaderThreadRecord, class_table_mark)) : 0;
    alignas(16) u64 out[2] = {};
    const u32 ok = static_cast<u32>(Request(manager, reinterpret_cast<u64>(out), name_ptr, (flags & 0xffffffffu) | 0x80, 0, 0, 0, 0));
    const u64 object = ok != 0 ? out[0] : 0;
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(object);
    if (old != object) {
        if (object != 0 && R<u32>(object + offsetof(CountedObject, references)) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references))).fetch_add(1);
        }
        Release(old);
    }
    if (loader_thread) {
        CallA(At::ClassTableTick, R<u64>(Global(At::ObjectManager)), u64{mark});
    }
    return (1ull << 63) | ok;
}

u64 PS4_SYSV_ABI PlayGoThread(u64 playgo, u64, u64, u64, u64, u64, u64, u64) {
    // the PlayGo watcher thread (rdi = the PlayGo object: + 8 its handle, + 0x14 the 27 chunks' locations, + 0x38 its
    // semaphore, + 0x48 its state, 2 = stop): woken by the semaphore, it asks where each chunk not yet on the local disk (location 3) is now,
    // stores the answers and tells the file system (vtable + 0xe8) to look again
    playgo_runs.fetch_add(1, std::memory_order_relaxed);
    CallA(At::WaitSema, R<u64>(playgo + offsetof(DiscInstall, semaphore)), u64{1}, u64{0});
    while (std::atomic_ref<u32>(*reinterpret_cast<u32*>(playgo + offsetof(DiscInstall, state))).load() != 2) {
        alignas(32) u16 chunks[0x20] = {};
        alignas(32) u8 loci[0x20] = {};
        u32 n = 0;
        for (u16 c = 0; c < 0x1b; ++c) {
            if (R<u8>(playgo + offsetof(DiscInstall, chunk_places) + c) != 3) {
                chunks[n++] = c;
            }
        }
        if (n != 0) {
            playgo_checks.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17b_playgo_check", "PlayGo chunk check");
            CallA(At::PlayGoGetLocus, u64{R<u32>(playgo + offsetof(DiscInstall, handle))}, reinterpret_cast<u64>(chunks), u64{n}, reinterpret_cast<u64>(loci));
            for (u32 i = 0; i < n; ++i) {
                W<u8>(playgo + offsetof(DiscInstall, chunk_places) + chunks[i], loci[i]);
            }
            const u64 fs = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, file_system));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(NativeGuest::Vcall(fs, offsetof(FileSystemFunctions, chunk_places_changed)))(fs);
        }
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(playgo + offsetof(DiscInstall, state))).exchange(0);
        CallA(At::WaitSema, R<u64>(playgo + offsetof(DiscInstall, semaphore)), u64{1}, u64{0});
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
    // the loaders by data file extension (manager + 0xc8, 0x18 each), as addresses in the game program
    nlohmann::json loaders = nlohmann::json::object();
    if (const u64 app = R<u64>(Global(At::App)); app != 0) {
        if (const u64 manager = R<u64>(app + offsetof(GameApp, resource_manager)); manager != 0) {
            for (u32 i = 0, n = R<u32>(manager + offsetof(ResourceManager, extension_loaders.count)); i < n && i < 64; ++i) {
                const u64 e = R<u64>(manager + offsetof(ResourceManager, extension_loaders.data)) + sizeof(ExtensionLoader) * i;
                loaders[reinterpret_cast<const char*>(R<u64>(e))] = {{"address", fmt::format("{:x}", Binding::GameAddressOf(R<u64>(e + offsetof(ExtensionLoader, load_function))))},
                                                                     {"loads", by_extension[std::min<u32>(i, 7)].load()}};
            }
        }
    }
    return {{"enabled", true}, {"extension_loaders", loaders},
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
