// SPDX-License-Identifier: GPL-2.0-or-later
// Guest (engine) access for the engine ownership code (A17d onwards): memory reads and writes, guest calls, the engine's counted objects,
// names, locks, arrays, classes and jobs. Moved out of native_world.cpp on 2026-11-30 so each A17 area has its own file. Every guest call
// passes every register the callee reads (from the callee's asm; see engine-ownership-notes.md, A17d part 2).

#pragma once

#include "arico/binding/game_addresses.h"
#include "arico/binding/allocator.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_object.h"
#include "arico/binding/job.h"
#include "arico/binding/object_functions.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/thread_words.h"
#include "arico/binding/world.h"
#include "platform/native_intrin.h"

#include <atomic>
#include <cstring>
#include <thread>

#include "base/types.h"
#include "arico/binding/game_image.h"

namespace Core::NativeGuest {

template <class T>
inline T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
inline void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
inline u64 Global(u64 address) {
    return NativeDraw::ImageBase() + (address - 0x1000000);
}
template <class... A>
inline u64 CallA(u64 address, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(address))(a...);
}
/// The function in slot `slot` (bytes) of a function table
inline u64 TableSlot(u64 table, u32 slot) {
    return R<u64>(table + slot);
}
/// The function in slot `slot` (bytes) of an object's function table
inline u64 Vcall(u64 object, u32 slot) {
    return TableSlot(R<u64>(object), slot);
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
inline u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}
/// Where a thread's ThreadWords and each of them lie
inline u64 ThreadWordsAt(u64 thread_block = GuestTcb()) {
    return thread_block - sizeof(Binding::ThreadWords);
}
inline u64 ThreadAllocatorPlace(u64 thread_block = GuestTcb()) {
    return ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, allocator);
}
inline u64 ThreadLoaderPlace(u64 thread_block = GuestTcb()) {
    return ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, loader);
}
inline u64 ThreadSleepQueuePlace(u64 thread_block = GuestTcb()) {
    return ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, sleep_queue);
}
inline u64 ThreadKindPlace(u64 thread_block = GuestTcb()) {
    return ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, kind);
}
inline u64 ThreadJobOwnerPlace(u64 thread_block = GuestTcb()) {
    return ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, job_owner);
}
/// The thread destroys objects itself (else they go on the list of late deletes)
inline bool ThreadDestroys(u64 thread_block = GuestTcb()) {
    return (R<u8>(ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, destroys)) & 1) != 0;
}
inline void SetThreadDestroys(u64 thread_block, bool on) {
    W<u8>(ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, destroys), on ? 1 : 0);
}
/// The thread is one that loads
inline bool ThreadLoads(u64 thread_block = GuestTcb()) {
    return (R<u8>(ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, loads)) & 1) != 0;
}
inline void SetThreadLoads(u64 thread_block, bool on) {
    W<u8>(ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, loads), on ? 1 : 0);
}
/// The graphics heap gives this thread its blocks from the top down, however large they are
inline bool ThreadTakesFromTop(u64 thread_block = GuestTcb()) {
    return (R<u8>(ThreadWordsAt(thread_block) + offsetof(Binding::ThreadWords, takes_from_top)) & 1) != 0;
}
/// The wait between lock tries. The engine waits 100 us on a PS4 timer; a Windows sleep of 100 us lasts ~1 ms, which cost ~10 fps in the
/// cave (Modifier, 2026-11-29). Ours: CPU pauses first, then yields.
inline void Backoff(u32& tries) {
    if (++tries < 64) {
        _mm_pause();
    } else {
        std::this_thread::yield();
    }
}
/// A counted engine object's reference dropped (the last one destroys it, vtable + 0x10, on a thread that may; else the deferred delete).
inline void Release(u64 object) {
    if (object == 0 || R<u32>(object + offsetof(Binding::CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(Binding::CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(Binding::ObjectFunctions, destroy)))(object);
    } else {
        CallA(Binding::At::DeferredDelete, object);
    }
}
/// The engine's array spin lock (+ 0x14): 0 -> 1, else 100 us waits.
inline void ArrayLock(u64 array_at) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(array_at + offsetof(Binding::GameArray, lock)));
    u32 tries = 0;
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        Backoff(tries);
    }
}
inline void ArrayUnlock(u64 array_at) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(array_at + offsetof(Binding::GameArray, lock))).compare_exchange_strong(held, 0);
}
/// A counted-pointer array (data + 0, count + 8) emptied: every slot cleared and released, the count to 0 (memory kept).
inline void ArrayReleaseAll(u64 array_at) {
    for (u32 i = 0; i < R<u32>(array_at + offsetof(Binding::GameArray, count)); ++i) {
        const u64 slot = R<u64>(array_at) + 8ull * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    W<u32>(array_at + offsetof(Binding::GameArray, count), 0);
}
/// The class table's recursive lock (+ 0x201028 mutex, + 0x201030 owner, + 0x201038 depth).
inline void ClassLock() {
    const u64 t = R<u64>(Global(Binding::At::ObjectManager));
    const u64 self = CallA(Binding::At::ThreadSelf);
    if (R<u64>(t + offsetof(Binding::ClassRegistry, lock.holder)) != self) {
        CallA(Binding::At::MutexLock, t + offsetof(Binding::ClassRegistry, lock.mutex));
        W<u64>(t + offsetof(Binding::ClassRegistry, lock.holder), self);
    }
    W<s32>(t + offsetof(Binding::ClassRegistry, lock.depth), R<s32>(t + offsetof(Binding::ClassRegistry, lock.depth)) + 1);
}
inline void ClassUnlock() {
    const u64 t = R<u64>(Global(Binding::At::ObjectManager));
    W<s32>(t + offsetof(Binding::ClassRegistry, lock.depth), R<s32>(t + offsetof(Binding::ClassRegistry, lock.depth)) - 1);
    if (R<s32>(t + offsetof(Binding::ClassRegistry, lock.depth)) == 0) {
        W<u64>(t + offsetof(Binding::ClassRegistry, lock.holder), 0);
        CallA(Binding::At::MutexUnlock, t + offsetof(Binding::ClassRegistry, lock.mutex));
    }
}
/// The live objects of a class (its global) gathered into `list` by the engine's enumerator with its filter callback, under the class lock.
inline void GatherClass(u64 list, u64 class_global, u64 filter) {
    ArrayReleaseAll(list);
    ClassLock();
    CallA(Binding::At::Gather, R<u64>(Global(class_global)), Global(filter), list);
    ClassUnlock();
}
/// A job made from a description (function, 0, 0, 0) by the scheduler and handed to the pool once its last creation reference goes.
inline void SubmitJob(u64 job) {
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(job + offsetof(Binding::JobRecord, references))).fetch_sub(1) != 1) {
        return;
    }
    const u64 pool = R<u64>(Global(Binding::At::JobSystem));
    if ((R<u8>(pool + offsetof(Binding::JobPoolRecord, run_at_once)) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(pool, 0x70))(pool, job);
    } else {
        CallA(Binding::At::RunJob, pool, job, u64{0xffffffffu});
    }
}
/// A job from a description (function, second word, 0, 0) with the engine's payload vtable at + 0x30 and `fill` writing its fields from
/// + 0x40; the owner pair at + 0x38 as the engine sets it; handed to the pool.
template <class Fill>
inline void Job(u64 function, u64 second, u64 vtable, Fill fill) {
    // JobCreate (NewJob) reads a dword at + 0x20 too (the engine leaves its stack there): zero here
    struct alignas(8) Description {
        u64 function, second, zero0, zero1, zero2;
    } description{function, second, 0, 0, 0};
    const u64 job = CallA(Binding::At::NewJob, reinterpret_cast<u64>(&description));
    W<u64>(job + offsetof(Binding::JobRecord, group_id), 0);
    W<u64>(job + offsetof(Binding::JobRecord, payload_functions), Global(vtable));
    fill(job);
    const u64 owner = R<u64>(job + offsetof(Binding::JobRecord, group));
    W<u64>(job + offsetof(Binding::JobRecord, group_id), owner != 0 ? (u64{R<u32>(owner + offsetof(Binding::JobOwner, handle_high))} << 32) | R<u32>(owner + offsetof(Binding::JobOwner, handle_low)) : 0);
    SubmitJob(job);
}
/// An object's end of life (EmitterDetach): its body (+ 0x28) told to go (vtable + 0x30) under the world write lock.
inline void Expire(u64 o) {
    const u64 body = R<u64>(o + offsetof(Binding::ObjectComponent, object));
    if (body == 0) {
        return;
    }
    CallA(Binding::At::WorldWriteLock, R<u64>(R<u64>(Global(Binding::At::App)) + offsetof(Binding::GameApp, world)));
    // the owner's remove-component method takes the component too (rsi): it was missing here, which only worked while rsi held it by luck
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(body, 0x30))(body, o);
    const u64 world = R<u64>(R<u64>(Global(Binding::At::App)) + offsetof(Binding::GameApp, world));
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(Binding::World, write_depth))).fetch_sub(1) == 1) {
        W<u64>(world + offsetof(Binding::World, writer_thread), 0);
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + offsetof(Binding::World, readers))).store(0);
    }
    ClassUnlock();
}
/// An object's class chain (+ 0x18, each class's parent at + 0) holds the class in `global`.
inline bool IsClass(u64 object, u64 global) {
    const u64 wanted = R<u64>(Global(global));
    u64 c = R<u64>(object + offsetof(Binding::CountedObject, class_record));
    if (c == wanted) {
        return true;
    }
    for (;;) {
        c = R<u64>(c);
        if (c == wanted) {
            return true;
        }
        if (c == 0) {
            return false;
        }
    }
}
/// The world's read lock (+ 0x23c), skipped by the thread that holds its write lock (+ 0x248).
inline void WorldReadLock(u64 world) {
    if (CallA(Binding::At::ThreadSelf) != R<u64>(world + offsetof(Binding::World, writer_thread))) {
        CallA(Binding::At::ReaderLock, world + offsetof(Binding::World, readers));
    }
}
inline void WorldReadUnlock(u64 world) {
    if (CallA(Binding::At::ThreadSelf) != R<u64>(world + offsetof(Binding::World, writer_thread))) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(Binding::World, readers))).fetch_sub(1);
    }
}
/// The end of the world write lock taken by WorldWriteLock: its depth (+ 0x240) down, at 0 the holder and readers cleared; then the class lock.
inline void WorldWriteUnlock() {
    const u64 world = R<u64>(R<u64>(Global(Binding::At::App)) + offsetof(Binding::GameApp, world));
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(Binding::World, write_depth))).fetch_sub(1) == 1) {
        W<u64>(world + offsetof(Binding::World, writer_thread), 0);
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + offsetof(Binding::World, readers))).store(0);
    }
    ClassUnlock();
}
inline u64 AllocatorAt(u32 index) {
    return R<u64>(Global(Binding::At::Allocators) + 8ull * index);
}
/// The HeapBlockHeader in front of a block, and the first word of it (the kind in the low byte, the allocator's index in the upper half)
inline u64 BlockHeader(u64 block) {
    return block - sizeof(Binding::HeapBlockHeader);
}
inline u32 BlockWord(u64 block) {
    return R<u32>(BlockHeader(block));
}
/// The index of the block's allocator, whatever its kind is
inline u32 AllocatorIndexOf(u64 block) {
    return R<u16>(BlockHeader(block) + offsetof(Binding::HeapBlockHeader, allocator_index));
}
/// The allocator a block came from, 0 = none (kind 10 = the block belongs to one)
inline u64 AllocatorOf(u64 block) {
    const u32 word = BlockWord(block);
    return (word & 0xff) == 10 ? AllocatorAt(word >> 16) : 0;
}
inline void SpinLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    u32 tries = 0;
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        Backoff(tries);
    }
}
inline void SpinUnlock(u64 word) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(held, 0);
}
inline void AddRef(u64 object) {
    if (object != 0 && R<u32>(object + offsetof(Binding::CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + offsetof(Binding::CountedObject, references))).fetch_add(1);
    }
}
inline void VcallVoid(u64 o, u32 slot) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o);
}
/// An engine allocator block freed: blocks with the engine header (kind 10) go back to their allocator, others to the C library.
inline void FreeBlock(u64 data) {
    if (data == 0) {
        return;
    }
    const u32 header = BlockWord(data);
    const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
    if (owner != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(owner, offsetof(Binding::AllocatorFunctions, free)))(owner, data, 1);
    } else {
        W<u8>(BlockHeader(data), static_cast<u8>(header) | 0x80);
        CallA(Binding::At::Free, BlockHeader(data));
    }
}
/// An engine array's count set to 0 and, when it had room, its block shrunk to nothing by its allocator (the engine's clear()).
inline void ShrinkToNothing(u64 a) {
    const u32 capacity = R<u32>(a + offsetof(Binding::GameArray, capacity));
    W<u32>(a + offsetof(Binding::GameArray, count), 0);
    if (capacity == 0) {
        return;
    }
    W<u32>(a + offsetof(Binding::GameArray, capacity), 0);
    const u64 data = R<u64>(a);
    u64 fresh;
    if (data == 0) {
        const u64 owner = AllocatorAt(R<u32>(a + offsetof(Binding::GameArray, allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(Binding::AllocatorFunctions, allocate)))(owner, 0, 8, 1);
    } else {
        const u64 owner = AllocatorOf(data);
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, offsetof(Binding::AllocatorFunctions, resize)))(owner, data, 0, 8, 1);
    }
    W<u64>(a, fresh);
}
/// An engine pointer array (data + 0, count + 8, capacity + 0xc, allocator + 0x10) emptied: every entry released (the count read again
/// each step), then, when it had room, shrunk to nothing by its allocator.
inline void ReleaseAllAndShrink(u64 a) {
    for (u32 i = 0; i < R<u32>(a + offsetof(Binding::GameArray, count)); ++i) {
        const u64 slot = R<u64>(a) + 8ull * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    ShrinkToNothing(a);
}
/// Float compare as the engine's ucomiss + jne: unordered (NaN) counts as equal.
inline bool Differs(float a, float b) {
    return a < b || a > b;
}
inline const char* NameTextOf(u32 id) {
    return reinterpret_cast<const char*>(R<u64>(Global(Binding::At::NameTable) + sizeof(Binding::NameEntry) * id));
}
inline void NameRefRaw(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(Binding::At::NameTable) + sizeof(Binding::NameEntry) * id + offsetof(Binding::NameEntry, references))).fetch_add(1);
}
inline void NameUnref(u32 id) {
    if (id != 0 && std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(Binding::At::NameTable) + sizeof(Binding::NameEntry) * id + offsetof(Binding::NameEntry, references))).fetch_sub(1) == 1) {
        CallA(Binding::At::NameFree, u64{id});
    }
}
/// A name slot cleared (its reference dropped).
inline void NameDrop(u64 slot) {
    if (const u32 id = R<u32>(slot); id != 0) {
        NameUnref(id);
        W<u32>(slot, 0);
    }
}
/// A name slot set to `id` (the engine's order: the new reference first, even for name 0).
inline void NameSet(u64 slot, u32 id) {
    if (R<u32>(slot) == id) {
        return;
    }
    NameRefRaw(id);
    NameDrop(slot);
    W<u32>(slot, id);
}
/// A name looked up from text of known length (hash NameHash, find NameId with create = 0): 0 when unknown.
inline u32 InternFixed(u64 text, u32 length) {
    const u64 hash = CallA(Binding::At::NameHash, text);
    return static_cast<u32>(CallA(Binding::At::NameId, text, hash & 0xffffffffu, u64{length}, u64{0}));
}
/// A counted pointer slot set to `o` (exchanged; the new one referenced, the old one released, unless they are the same).
inline void SwapRef(u64 slot, u64 o) {
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(o);
    if (o != old) {
        AddRef(o);
        Release(old);
    }
}
/// The class's default instance (name 0) from the class table (FindObjectByClassAndName).
inline u64 ClassDefault(u64 class_global) {
    u32 zero = 0;
    return CallA(Binding::At::FindObjectByClassAndName, R<u64>(Global(Binding::At::ObjectManager)), R<u64>(Global(class_global)), reinterpret_cast<u64>(&zero), u64{0});
}
inline u32 ThreadAllocatorIndex() {
    const u64 a = R<u64>(ThreadAllocatorPlace());
    return a != 0 ? R<u32>(a + offsetof(Binding::HeapAllocator, table_index)) : 0;
}
/// The live object behind a name (name table + 0x18), if it is a finished resource (+ 0x16 bit 2) or this is a loading thread.
inline u64 NamedLive(u32 name) {
    const u64 o = R<u64>(Global(Binding::At::NameTable) + sizeof(Binding::NameEntry) * name + offsetof(Binding::NameEntry, object));
    if (o == 0 || ((R<u8>(o + offsetof(Binding::CountedObject, state_bits)) & 4) == 0 && !ThreadLoads())) {
        return 0;
    }
    return o;
}
/// A name kept in one of the engine's function statics (guard byte + id), interned on first use exactly as the engine does.
inline u32 StaticName(u64 guard, u64 slot, u64 text, u32 length) {
    if (R<u8>(Global(guard)) == 0 && static_cast<u32>(CallA(Binding::At::GuardAcquire, Global(guard))) != 0) {
        const u64 hash = CallA(Binding::At::NameHash, Global(text));
        W<u32>(Global(slot), static_cast<u32>(CallA(Binding::At::NameId, Global(text), hash & 0xffffffffu, u64{length}, u64{0})));
        CallA(Binding::At::RegisterAtExit, Global(Binding::At::DestroyNameText), Global(slot), Global(Binding::At::ProgramHandle));
        CallA(Binding::At::GuardRelease, Global(guard));
    }
    return R<u32>(Global(slot));
}
/// The live object of `name` when it is of the class held in global `class_global` (null class = none).
inline u64 NamedOfClass(u32 name, u64 class_global) {
    if (R<u64>(Global(class_global)) == 0) {
        return 0;
    }
    const u64 o = NamedLive(name);
    return o != 0 && IsClass(o, class_global) ? o : 0;
}
/// The next component of `o` (array + 0x58, count + 0x60, read lock + 0x30) of the class in `class_global`, from index `next` on.
inline u64 NextComponent(u64 o, u64 class_global, u32& next) {
    const u64 wanted = R<u64>(Global(class_global));
    CallA(Binding::At::ReaderLock, o + offsetof(Binding::SceneNode, component_lock));
    u64 found = 0;
    for (u32 k = next, n = R<u32>(o + offsetof(Binding::SceneNode, components.count)); k < n; ++k) {
        const u64 c = R<u64>(R<u64>(o + offsetof(Binding::SceneNode, components.data)) + 8ull * k);
        if (c == 0) {
            continue;
        }
        bool match = R<u64>(c + offsetof(Binding::CountedObject, class_record)) == wanted;
        for (u64 cls = R<u64>(c + offsetof(Binding::CountedObject, class_record)); !match && cls != 0;) {
            cls = R<u64>(cls);
            match = cls == wanted;
        }
        if (match) {
            found = c;
            next = k + 1;
            break;
        }
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(o + offsetof(Binding::SceneNode, component_lock))).fetch_sub(1);
    return found;
}

/// One pointer appended to an engine array (data + 0, count + 8, capacity + 0xc, allocator + 0x10); growth count + min(count / 2 + 1,
/// 0x80000), reallocated by the block's owner (header kind 10).
inline void ArrayPush8(u64 array_at, u64 value) {
    const u32 index = R<u32>(array_at + offsetof(Binding::GameArray, count));
    const u32 count = index + 1;
    W<u32>(array_at + offsetof(Binding::GameArray, count), count);
    if (count > R<u32>(array_at + offsetof(Binding::GameArray, capacity))) {
        u32 step = (count >> 1) + 1;
        step = step < 0x80000 ? step : 0x80000;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(array_at + offsetof(Binding::GameArray, capacity), capacity);
        const u64 old = R<u64>(array_at);
        u64 fresh;
        if (old != 0) {
            const u64 a = AllocatorOf(old);
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(Binding::AllocatorFunctions, resize)))(a, old, u64{capacity} * 8, 8, 1);
        } else {
            const u64 a = AllocatorAt(R<u32>(array_at + offsetof(Binding::GameArray, allocator)));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(Binding::AllocatorFunctions, allocate)))(a, u64{capacity} * 8, 8, 1);
        }
        W<u64>(array_at, fresh);
    }
    W<u64>(R<u64>(array_at) + 8ull * index, value);
}
/// The engine's managed-list pattern: an owner with three intrusive lists (new, dropped, live; link: next + `link`, back address + `link` +
/// 8) and the live array. Dropped items end when only the owner holds them, else go live again; new items (under their lock) go
/// live, or straight to dropped; live items only the owner holds move to dropped (swap with the last, then `unlisted`). Returns whether any
/// item moved.
struct ListSet {
    u32 fresh, dropped, live, array, fresh_lock, link;
};
inline void LinkOut(u64 node, u32 link) {
    const u64 next = R<u64>(node + link);
    if (next != 0) {
        W<u64>(next + link + offsetof(Binding::ListLink, previous_slot), R<u64>(node + link + offsetof(Binding::ListLink, previous_slot)));
    }
    if (const u64 back = R<u64>(node + link + offsetof(Binding::ListLink, previous_slot)); back != 0) {
        W<u64>(back, R<u64>(node + link));
    }
    W<u64>(node + link, 0);
    W<u64>(node + link + offsetof(Binding::ListLink, previous_slot), 0);
}
inline void LinkFront(u64 head_at, u64 node, u32 link) {
    if (const u64 first = R<u64>(head_at); first != 0) {
        W<u64>(first + link + offsetof(Binding::ListLink, previous_slot), node + link);
    }
    W<u64>(node + link, R<u64>(head_at));
    W<u64>(node + link + offsetof(Binding::ListLink, previous_slot), head_at);
    W<u64>(head_at, node);
}
inline bool Settle(u64 owner, const ListSet& l, auto end, auto unlisted) {
    bool moved = false;
    const u64 array = owner + l.array;
    for (u64 node = R<u64>(owner + l.dropped); node != 0;) {
        const u64 next = R<u64>(node + l.link);
        LinkOut(node, l.link);
        if (R<u32>(node + offsetof(Binding::CountedObject, references)) == 1) {
            end(node);
        } else {
            LinkFront(owner + l.live, node, l.link);
            ArrayPush8(array, node);
        }
        moved = true;
        node = next;
    }
    SpinLock(owner + l.fresh_lock);
    for (u64 node = R<u64>(owner + l.fresh); node != 0;) {
        const u64 next = R<u64>(node + l.link);
        LinkOut(node, l.link);
        if (R<u32>(node + offsetof(Binding::CountedObject, references)) == 1) {
            LinkFront(owner + l.dropped, node, l.link);
        } else {
            LinkFront(owner + l.live, node, l.link);
            ArrayPush8(array, node);
        }
        moved = true;
        node = next;
    }
    SpinUnlock(owner + l.fresh_lock);
    u32 n = R<u32>(array + offsetof(Binding::GameArray, count));
    for (u32 i = 0; i < n; ++i) {
        const u64 node = R<u64>(R<u64>(array) + 8ull * i);
        if (R<u32>(node + offsetof(Binding::CountedObject, references)) != 1) {
            continue;
        }
        LinkOut(node, l.link);
        LinkFront(owner + l.dropped, node, l.link);
        if (const u32 count = R<u32>(array + offsetof(Binding::GameArray, count)); count - 1 > i) {
            W<u64>(R<u64>(array) + 8ull * i, R<u64>(R<u64>(array) + 8ull * (count - 1)));
        }
        W<u32>(array + offsetof(Binding::GameArray, count), R<u32>(array + offsetof(Binding::GameArray, count)) - 1);
        unlisted(node);
        moved = true;
        --n;
        --i;
    }
    return moved;
}

} // namespace Core::NativeGuest
