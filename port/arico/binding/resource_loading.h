// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: resource loading. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/recursive_lock.h"

namespace Core::Binding {

/// loads the game's files and lets them go
struct ResourceManager {
    u8 unused_000[0x20];
    u64 default_object; ///< stands for a texture or object that is not there
    u64 watcher_events; ///< queue of the development file watcher, 0 = none
    u64 fallback_texture; ///< address of a Texture; used while a texture is missing and for one-colour pictures
    u64 empty_texture; ///< for a texture without data
    u8 unused_040[0x10];
    u64 default_fur_texture;
    u8 unused_058[0x28];
    GameArray shared_textures;
    u8 unused_098[0x30];
    GameArray extension_loaders; ///< ExtensionLoader entries
    GameArray names_in_flight; ///< names some thread is loading now
    u64 loader; ///< the ResourceLoader
    u32 still_loading; ///< 1 = a thread is busy or requests wait
    u8 unused_104[0x4];
    u32 cleared_word; ///< 0 when the main loop ends
    u32 state_bits; ///< 1 = loading paused, 2 = waiting for GPU memory, 4 = mip maps were dropped, 8 = never wait for memory
    u32 input_repeat;
    u8 unused_114[0x4];
    u64 loaded_hook; ///< function told about each loaded resource
    u64 loaded_hook_value;
    u64 all_loaded_callback; ///< called once when nothing loads any more
    u64 all_loaded_value;
};
static_assert(offsetof(ResourceManager, default_object) == 0x20);
static_assert(offsetof(ResourceManager, watcher_events) == 0x28);
static_assert(offsetof(ResourceManager, fallback_texture) == 0x30);
static_assert(offsetof(ResourceManager, empty_texture) == 0x38);
static_assert(offsetof(ResourceManager, default_fur_texture) == 0x50);
static_assert(offsetof(ResourceManager, shared_textures) == 0x80);
static_assert(offsetof(ResourceManager, extension_loaders) == 0xc8);
static_assert(offsetof(ResourceManager, names_in_flight) == 0xe0);
static_assert(offsetof(ResourceManager, loader) == 0xf8);
static_assert(offsetof(ResourceManager, still_loading) == 0x100);
static_assert(offsetof(ResourceManager, cleared_word) == 0x108);
static_assert(offsetof(ResourceManager, state_bits) == 0x10c);
static_assert(offsetof(ResourceManager, input_repeat) == 0x110);
static_assert(offsetof(ResourceManager, loaded_hook) == 0x118);
static_assert(offsetof(ResourceManager, loaded_hook_value) == 0x120);
static_assert(offsetof(ResourceManager, all_loaded_callback) == 0x128);
static_assert(offsetof(ResourceManager, all_loaded_value) == 0x130);

/// the objects of one kind of resource in chains; the materials are walked through it
struct ResourceTable {
    u8 unused_000[0x60];
    u64 chain_heads; ///< address of chain_count ResourceTableLink addresses
    u32 chain_count;
    u8 unused_06c[0x24];
    RecursiveLock lock; ///< held while the chains are walked
};
static_assert(offsetof(ResourceTable, chain_heads) == 0x60);
static_assert(offsetof(ResourceTable, chain_count) == 0x68);
static_assert(offsetof(ResourceTable, lock) == 0x90);

struct ResourceTableLink {
    u8 unused_000[0x8];
    u64 object; ///< address of the CountedObject
    u64 next; ///< address of the next ResourceTableLink
};
static_assert(offsetof(ResourceTableLink, object) == 0x8);
static_assert(offsetof(ResourceTableLink, next) == 0x10);

/// a ring of requests for one loader thread
struct RequestQueue {
    u64 entries[0x1000]; ///< LoadRequest addresses
    u32 read_index;
    u32 write_index;
    u32 lock;
    u8 unused_800c[0x4];
};
static_assert(offsetof(RequestQueue, entries) == 0x0);
static_assert(offsetof(RequestQueue, read_index) == 0x8000);
static_assert(offsetof(RequestQueue, write_index) == 0x8004);
static_assert(offsetof(RequestQueue, lock) == 0x8008);
static_assert(sizeof(RequestQueue) == 0x8010);

struct ResourceLoader {
    u8 unused_000[0x10];
    u64 quit_event; ///< set when a loader thread ends
    u8 unused_018[0x8];
    u64 semaphores[2]; ///< one per queue, wakes its thread
    u32 busy_threads;
    u8 unused_034[0x4];
    RequestQueue queues[2];
    u64 done_ring[0x400]; ///< requests whose callback runs in the frame
    u32 done_read_index;
    u32 done_write_index;
    u32 done_lock;
    u8 unused_12064[0x4];
    u32 pause_barrier;
    u32 threads_started;
};
static_assert(offsetof(ResourceLoader, quit_event) == 0x10);
static_assert(offsetof(ResourceLoader, semaphores) == 0x20);
static_assert(offsetof(ResourceLoader, busy_threads) == 0x30);
static_assert(offsetof(ResourceLoader, queues) == 0x38);
static_assert(offsetof(ResourceLoader, done_ring) == 0x10058);
static_assert(offsetof(ResourceLoader, done_read_index) == 0x12058);
static_assert(offsetof(ResourceLoader, done_write_index) == 0x1205c);
static_assert(offsetof(ResourceLoader, done_lock) == 0x12060);
static_assert(offsetof(ResourceLoader, pause_barrier) == 0x12068);
static_assert(offsetof(ResourceLoader, threads_started) == 0x1206c);

struct LoadRequest {
    u32 name;
    u8 unused_004[0x4];
    u64 callback; ///< function that hears the result
    u64 callback_value;
    u32 callback_on_loader; ///< not 0: the callback runs on the loader thread, not in the frame
    u32 no_load; ///< not 0: only the callback, nothing is loaded
    u64 resource;
    u64 extra;
};
static_assert(offsetof(LoadRequest, name) == 0x0);
static_assert(offsetof(LoadRequest, callback) == 0x8);
static_assert(offsetof(LoadRequest, callback_value) == 0x10);
static_assert(offsetof(LoadRequest, callback_on_loader) == 0x18);
static_assert(offsetof(LoadRequest, no_load) == 0x1c);
static_assert(offsetof(LoadRequest, resource) == 0x20);
static_assert(offsetof(LoadRequest, extra) == 0x28);

/// what a loader thread keeps for itself
struct LoaderThreadRecord {
    u8 unused_000[0x8];
    u32 class_table_mark; ///< position in the class table to go back to after a load
    u8 unused_00c[0x4];
    u32 allocator_index;
    u32 count;
};
static_assert(offsetof(LoaderThreadRecord, class_table_mark) == 0x8);
static_assert(offsetof(LoaderThreadRecord, allocator_index) == 0x10);
static_assert(offsetof(LoaderThreadRecord, count) == 0x14);
static_assert(sizeof(LoaderThreadRecord) == 0x18);

struct ExtensionLoader {
    u64 extension; ///< text
    u8 unused_008[0x8];
    u64 load_function;
};
static_assert(offsetof(ExtensionLoader, extension) == 0x0);
static_assert(offsetof(ExtensionLoader, load_function) == 0x10);
static_assert(sizeof(ExtensionLoader) == 0x18);

/// a changed file, as the watcher reports it
struct FileEvent {
    u8 unused_000[0xc];
    u32 type;
    u8 unused_010[0x8];
    u32 name;
    u32 file_name;
};
static_assert(offsetof(FileEvent, type) == 0xc);
static_assert(offsetof(FileEvent, name) == 0x18);
static_assert(offsetof(FileEvent, file_name) == 0x1c);

struct FileListEntry {
    u32 kind; ///< 1 = folder
    u32 name;
    u8 unused_008[0x20];
};
static_assert(offsetof(FileListEntry, kind) == 0x0);
static_assert(offsetof(FileListEntry, name) == 0x4);
static_assert(sizeof(FileListEntry) == 0x28);

/// the PlayGo object: which parts of the game are on the local disk
struct DiscInstall {
    u8 unused_000[0x8];
    u32 handle;
    u8 unused_00c[0x8];
    u8 chunk_places[0x1b]; ///< 3 = on the local disk
    u8 unused_02f[0x9];
    u64 semaphore;
    u8 unused_040[0x8];
    u32 state; ///< 2 = stop
};
static_assert(offsetof(DiscInstall, handle) == 0x8);
static_assert(offsetof(DiscInstall, chunk_places) == 0x14);
static_assert(offsetof(DiscInstall, semaphore) == 0x38);
static_assert(offsetof(DiscInstall, state) == 0x48);

} // namespace Core::Binding
