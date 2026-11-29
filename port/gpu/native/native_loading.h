// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17b (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the game's resource loading and streaming
// threads done by our code. TLG_LEGACY_ENGINE_LOADING=1 gives them back to the engine.
//
// The loader (the resource manager's loader object, app + 0x38 holds the manager): + 0x10 the "threads done" event flag, + 0x20 / + 0x28 the two
// queues' semaphores, + 0x30 how many loader threads are busy; two request queues of 0x1000 entries (thread 1: entries + 0x38, read + 0x8038, write
// + 0x803c, lock + 0x8040; thread 0: the same + 0x8010), the completion ring (0x400 entries + 0x10058, read + 0x12058, write + 0x1205c, lock
// + 0x12060), the pause barrier + 0x12068, the thread counter + 0x1206c. A request: + 0 its name, + 8 its callback (resource, user, request), + 0x10
// the user value, + 0x18 "call it on the loader thread", + 0x1c "already loaded", + 0x20 the resource (counted), + 0x28 its extra state.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeLoading {

/// A17b, a loader thread's body (ghidra 0x01f7f6c0, rdi = the loader; threads "ResLoader0/1"): its number from + 0x1206c picks its queue; while
/// loading is paused (manager + 0x10c bit 0) it waits 50 ms at a time and counts as busy after 7 waits; with an empty queue it sleeps on the queue's
/// semaphore; else past the pause barrier, busy, one request out of its queue: loaded by the manager (0x01e1fe90) unless already loaded, then its
/// callback run here (or none: dropped), or handed to the completion ring for the frame; then the kick. Ends when the game quits (0x06af673c):
/// "threads done" flag set. Call hook "load_thread".
u64 PS4_SYSV_ABI LoaderThread(u64 loader, u64, u64, u64, u64, u64, u64, u64);

/// A17b, the kick (ghidra 0x01f7feb0, rdi = the loader): with no loader thread busy, a queue that holds requests wakes its thread; then every request
/// on the completion ring has its callback run and is freed; the app's "loading" mark (app + 0x50, + 0x1b8) cleared. Call hook "load_kick".
u64 PS4_SYSV_ABI Kick(u64 loader, u64, u64, u64, u64, u64, u64, u64);

/// A17b, the frame's resource task (ghidra 0x01d0b590, no arguments): file watcher events, the kick, the "still loading" state and the "loaded"
/// notice. Call hook "load_resource_task".
u64 PS4_SYSV_ABI ResourceTask(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17b, how many requests wait in the two queues (ghidra 0x01e1fab0, rdi = the loader). Call hook "load_pending".
u64 PS4_SYSV_ABI Pending(u64 loader, u64, u64, u64, u64, u64, u64, u64);

/// A17b, a resource request (ghidra 0x01e1f190: manager, out object, name, flags; bit 0 load, bit 1 reload): on a loader thread first the wait
/// for GPU memory (mip maps dropped); one request per name at a time (the in-flight list); an existing object is the answer unless a load is
/// asked; a load finds the data file "<root>/<name>.<ext>" and runs the loader registered for its extension. Call hook "load_request".
u64 PS4_SYSV_ABI Request(u64 manager, u64 out, u64 name_ptr, u64 flags, u64, u64, u64, u64);

/// A17b, a request whose object goes into a counted slot (ghidra 0x01e1fe90). Call hook "load_load".
u64 PS4_SYSV_ABI Load(u64 manager, u64 slot, u64 name_ptr, u64 flags, u64, u64, u64, u64);

/// A17b, the PlayGo watcher thread (ghidra 0x01dd5500): chunk locations asked again whenever woken. Call hook "load_playgo_thread".
u64 PS4_SYSV_ABI PlayGoThread(u64 playgo, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeLoading
