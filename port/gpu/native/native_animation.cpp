// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A12: see native_animation.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "native/trims.h"
#include "native/native_intrin.h"

#include <array>
#include <atomic>
#include <optional>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_c_path.h"
#include "native/native_animation.h"
#include "native/new_engine/after_physics.h"
#include "native/new_engine/engine.h"
#include "native/native_draw.h"
#include "native/native_hooks.h"

namespace Core::NativeAnimation {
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
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_ANIMATION"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// TLG_LEGACY_ENGINE_CALL_ARGS=1: the two key blends called with the first key only (the state before 2026-12-03, issue 188).
bool OldCallArgs() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_CALL_ARGS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

bool VerifyOn(const char* what) {
    static const std::string modes = [] { const char* e = std::getenv("TLG_VKB_ANIM_VERIFY"); return e != nullptr ? std::string{e} : std::string{}; }();
    return modes.find(what) != std::string::npos;
}

constexpr u64 App = 0x069a1b40, Allocators = 0x069ac2c0, JobSystem = 0x069f2b40;
constexpr u64 MutexLock = 0x024bdbf8, MutexUnlock = 0x024bdbb8, LibcQsort = 0x024bd948;
constexpr u64 UnregisterModule = 0x01cdcd90, DeferredDelete = 0x01cd54c0, UpdateModule = 0x01cbeb80;
constexpr u64 NewJobGroup = 0x01e45da0, NewJob = 0x01e462c0, SubmitJob = 0x01e46050, ReleaseGroup = 0x01e4bd50, FreeJob = 0x01e4baf0;
constexpr u64 LibcFree = 0x024bdc08, AnimChildType = 0x0691f218, IdleStepA = 0x0159e070, IdleStepB = 0x01ca3700;
constexpr u64 CharacterJob = 0x01caa310, CharacterJobVtable = 0x026e7b80, PostPhysicsJob = 0x01caa360, PostPhysicsJobVtable = 0x026e7ba0;

std::atomic<u64> sortv_runs{0}, sortv_same{0}, sortv_differ{0};
thread_local std::vector<u64> sort_expected, sort_input;
std::atomic<bool> sort_first_taken{false};
std::string sort_first;
std::atomic<u64> post_ticks{0}, post_jobs{0}, idle_ticks{0}, idle_buffers{0}, idle_children{0};
std::mutex class_mutex;
std::map<std::pair<u64, u64>, u64> class_counts; // debug census: (slot + 0x48 or + 0x58 target, slot + 0x50 target) per character job
std::atomic<u64> ticks{0}, released{0}, added{0}, removed{0}, updated{0}, jobs{0}, stages{0}, engine_ticks{0};

extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

void Call1(u64 ghidra, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ghidra))(a);
}

/// The engine's spin lock word: 0 -> 1, else a 100 us sleep and again.
void SpinLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    Core::Trims::LockWait wait{Core::Trims::Place::Animation};
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        wait.Step();
    }
}
void SpinUnlock(u64 word) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(held, 0);
}

/// One reference of a 32-bit counted engine object dropped; the last one destroys it (direct on a thread that may, else the engine's deferred delete).
void ReleaseRef32(u64 object) {
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    } else {
        Call1(DeferredDelete, object);
    }
}

/// The modules' intrusive list: next at + 0x38, + 0x40 the address of the slot that points at the node.
void Unlink(u64 node) {
    const u64 next = R<u64>(node + 0x38), slot = R<u64>(node + 0x40);
    if (next != 0) {
        W<u64>(next + 0x40, slot);
    }
    if (slot != 0) {
        W<u64>(slot, next);
    }
    W<u64>(node + 0x38, 0);
    W<u64>(node + 0x40, 0);
}
void PushFront(u64 node, u64 head) {
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + 0x40, node + 0x38);
    }
    W<u64>(node + 0x38, first);
    W<u64>(node + 0x40, head);
    W<u64>(head, node);
}

/// An engine pointer array {items, u32 count, u32 capacity, u32 allocator id}: one pointer appended, the engine's growth.
void Append(u64 array, u64 value) {
    const u32 index = R<u32>(array + 8), wanted = index + 1;
    W<u32>(array + 8, wanted);
    if (wanted > R<u32>(array + 0xc)) {
        u32 step = (wanted >> 1) + 1;
        step = step > 0x7ffff ? 0x80000 : step;
        const u32 grown = step + wanted;
        const u32 capacity = grown > 0x1ffffffe ? 0x1fffffff : grown;
        W<u32>(array + 0xc, capacity);
        u64 items = R<u64>(array);
        if (items == 0) {
            const u64 allocator = R<u64>(Global(Allocators) + 8ull * R<u32>(array + 0x10));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(allocator, 0x20))(allocator, u64{capacity} << 3, 8, 1);
        } else {
            const u32 header = R<u32>(items - 0x10);
            const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(Allocators) + 8ull * (header >> 16)) : 0;
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x28))(allocator, items, u64{capacity} << 3, 8);
        }
        W<u64>(array, items);
    }
    W<u64>(R<u64>(array) + 8ull * index, value);
}
/// The element at `index` replaced by the last one (when it is not the last), the count one less.
void SwapRemove(u64 array, u32 index) {
    const u32 count = R<u32>(array + 8);
    if (index < count - 1) {
        W<u64>(R<u64>(array) + 8ull * index, R<u64>(R<u64>(array) + 8ull * (count - 1)));
    }
    W<u32>(array + 8, count - 1);
}

/// One module set of the manager: lists of released (`released_head`), new (`new_head`) and live modules (`live_head`), the live array, the copy of its
/// count, the lock words. The character set's live modules also go into the manager's sorted array (+ 0xb8).
struct ModuleSet {
    u64 new_head, released_head, live_head, live, count_copy, list_lock, set_lock;
    bool characters;
};

void Refresh(u64 manager, const ModuleSet& set) {
    const u64 sorted = manager + 0xb8;
    SpinLock(set.set_lock);
    // modules released last tick: dropped (the character set first takes them out of the engine's tables)
    for (u64 node = R<u64>(set.released_head); node != 0;) {
        const u64 next = R<u64>(node + 0x38);
        Unlink(node);
        if (R<u32>(node + 8) == 1) {
            if (set.characters) {
                Call1(UnregisterModule, node);
                if (R<u32>(node + 8) != 0xdeadc0deu) {
                    ReleaseRef32(node);
                }
            } else {
                ReleaseRef32(node);
            }
            released.fetch_add(1, std::memory_order_relaxed);
        } else {
            PushFront(node, set.live_head);
            Append(set.live, node);
            if (set.characters) {
                Append(sorted, node);
            }
        }
        node = next;
    }
    // modules added since: the ones only the set holds wait one tick on the released list, the rest go live
    SpinLock(set.list_lock);
    for (u64 node = R<u64>(set.new_head); node != 0;) {
        const u64 next = R<u64>(node + 0x38);
        Unlink(node);
        if (R<u32>(node + 8) == 1) {
            PushFront(node, set.released_head);
        } else {
            PushFront(node, set.live_head);
            Append(set.live, node);
            if (set.characters) {
                Append(sorted, node);
            }
            added.fetch_add(1, std::memory_order_relaxed);
        }
        node = next;
    }
    SpinUnlock(set.list_lock);
    // live modules only the set still holds: to the released list
    u32 kept = 0;
    u32 bound = R<u32>(set.live + 8);
    if (bound != 0) {
        u32 i = 0;
        do {
            const u64 node = R<u64>(R<u64>(set.live) + 8ull * static_cast<s32>(i));
            if (R<u32>(node + 8) == 1) {
                Unlink(node);
                PushFront(node, set.released_head);
                SwapRemove(set.live, i);
                if (set.characters) {
                    const u32 count = R<u32>(sorted + 8);
                    u32 found = 0xffffffffu;
                    for (u32 k = 0; k < count; ++k) {
                        if (R<u64>(R<u64>(sorted) + 8ull * k) == node) {
                            found = k;
                            break;
                        }
                    }
                    if (found < count - 1) {
                        W<u64>(R<u64>(sorted) + 8ull * found, R<u64>(R<u64>(sorted) + 8ull * (count - 1)));
                    }
                    W<u32>(sorted + 8, count - 1); // as the engine: one less even when the module was not found
                }
                removed.fetch_add(1, std::memory_order_relaxed);
                --bound;
                --i;
            }
            ++i;
        } while (i < bound);
        kept = R<u32>(set.live + 8);
    }
    W<u32>(set.count_copy, kept);
    SpinUnlock(set.set_lock);
}

/// The engine's comparator of the character extensions (-1 or 1, never 0): stage (+ 0x54) up, priority (+ 0x58) down, then the object address.
s32 Compare(u64 a, u64 b) {
    s32 d = static_cast<s32>(R<u32>(a + 0x54) - R<u32>(b + 0x54));
    if (d == 0) {
        d = static_cast<s32>(R<u32>(b + 0x58) - R<u32>(a + 0x58));
        if (d == 0) {
            d = static_cast<s32>(static_cast<u32>((a - b) >> 5) * 0xdc852f7du);
        }
    }
    return d > 0 ? 1 : -1;
}
s32 PS4_SYSV_ABI CompareItems(const u64* a, const u64* b) {
    return Compare(*a, *b);
}
/// The character extensions sorted with the platform's qsort (the game's libc): the address tie break is not a true order (the objects are not evenly
/// spaced), so the order within one stage and priority is qsort's own, and only the same qsort gives the engine's order.
void SortItems(u64 items, u32 count) {
    if (count < 2) {
        return;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(LibcQsort))(items, count, 8, reinterpret_cast<u64>(&CompareItems));
}
void SortCharacters(u64 sorted) {
    SortItems(R<u64>(sorted), R<u32>(sorted + 8));
}

/// The job group entry of a handle {index, generation}: the job system's table slot when the generation matches.
u64 GroupEntry(u64 handle) {
    if (handle == 0) {
        return 0;
    }
    const u64 table = R<u64>(R<u64>(Global(JobSystem)) + 0xa0);
    const u64 entry = table + 0x28ull * static_cast<s32>(static_cast<u32>(handle));
    return R<u32>(entry + 0x1c) == static_cast<u32>(handle >> 32) ? entry : 0;
}
void AddUse(u64 entry) {
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(entry + 0x18)).fetch_add(1);
}

/// The engine's job descriptor (FUN_01e462c0): callback, kind (bits 0xd clear: the job is a child of the running job), the group entry it signals, the sync
/// word it waits on and the mask the worker tests that word with.
struct JobDescriptor {
    u64 callback;
    u32 kind, unused;
    u64 signal, sync;
    u32 mask;
};

/// The engine's job pointer dropped after its start (the job system's free).
void DropJob(u64 job) {
    if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(job + 0x28)).fetch_sub(1) != 1) {
        return;
    }
    const u64 job_system = R<u64>(Global(JobSystem));
    if ((R<u8>(job_system + 0x100) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Virtual(job_system, 0x70))(job_system, job);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(FreeJob))(job_system, job, 0xffffffffu);
    }
}
/// A job's callback object (+ 0x30): vtable, its group handle (from the job's counter), the extension, the frame step.
void FillJob(u64 job, u64 vtable, u64 ext, u32 step) {
    W<u64>(job + 0x38, 0);
    W<u64>(job + 0x30, Global(vtable));
    W<u64>(job + 0x40, ext);
    W<u32>(job + 0x48, step);
    const u64 counter = R<u64>(job + 0x10);
    W<u64>(job + 0x38, counter != 0 ? (u64{R<u32>(counter + 0x1c)} << 32) | R<u32>(counter + 0x20) : 0);
}

void StartCharacterJobs(u64 manager) {
    const u64 sorted = manager + 0xb8;
    const u32 count = R<u32>(sorted + 8);
    if (count == 0) {
        return;
    }
    const u32 step = R<u32>(R<u64>(Global(App)) + 0x19c);
    const u64 job_system = R<u64>(Global(JobSystem));
    const u64 first = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(NewJobGroup))();
    if (const u64 entry = GroupEntry(first); entry != 0) {
        AddUse(entry);
    }
    const u64* items = reinterpret_cast<const u64*>(R<u64>(sorted));
    u64 previous = 0, current = first;
    u32 stage = 0;
    for (u32 i = 0; i < count; ++i) {
        const u64 ext = items[i];
        const u32 ext_stage = R<u32>(ext + 0x54);
        if (previous == 0 || ext_stage != stage) { // a new stage: its jobs run after the last stage's group
            const u64 group = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(NewJobGroup))();
            previous = current;
            current = group;
            stage = ext_stage;
            stages.fetch_add(1, std::memory_order_relaxed);
        }
        if (ticks.load(std::memory_order_relaxed) % 64 == 0) {
            const u64 vt = R<u64>(ext);
            const u64 tick_slot = R<u32>(ext + 0x30) != 0 ? R<u64>(vt + 0x48) : R<u64>(vt + 0x58);
            std::scoped_lock lock{class_mutex};
            ++class_counts[{tick_slot - NativeDraw::ImageBase() + 0x1000000, R<u64>(vt + 0x50) - NativeDraw::ImageBase() + 0x1000000}];
        }
        JobDescriptor desc{};
        const u32 flags = R<u32>(ext + 0x4c);
        desc.callback = Global(CharacterJob);
        desc.kind = (flags & 0x20) != 0 ? 0x50 : 0x20;
        desc.signal = GroupEntry(current);
        if (desc.signal != 0) {
            AddUse(desc.signal);
        }
        desc.sync = (flags & 2) != 0 ? ext + 0x8c : ext + 0x90; // the extension's sync word: the job waits while it is set
        desc.mask = 0xffffffffu;
        const u64 job = reinterpret_cast<u64(PS4_SYSV_ABI*)(JobDescriptor*)>(Global(NewJob))(&desc);
        FillJob(job, CharacterJobVtable, ext, step);
        u64 handle = job;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64*)>(Global(SubmitJob))(previous, &handle);
        DropJob(job);
        if (desc.signal != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(ReleaseGroup))(job_system, desc.signal);
        }
        jobs.fetch_add(1, std::memory_order_relaxed);
    }
    if (const u64 entry = GroupEntry(first); entry != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(ReleaseGroup))(R<u64>(Global(JobSystem)), entry);
    }
}

using CallHook = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64);
} // namespace

void PlayProperty(float step, u64 module); // A12f, below

u64 PS4_SYSV_ABI AnimationTick(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 return_address, u64 caller_rsp) {
    static const CallHook k2_note = reinterpret_cast<CallHook>(NativeDraw::FindHandler("k2_animation_tick"));
    if (k2_note != nullptr) {
        k2_note(a0, a1, a2, a3, a4, a5, return_address, caller_rsp); // the K2 census note at the task's start (debug; returns 0)
    }
    if (LegacyOn() || VerifyOn("sort")) {
        engine_ticks.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 manager = R<u64>(R<u64>(Global(App)) + 0xb8);
    const u64 mutex = manager + 8;
    using Mutex = s32(PS4_SYSV_ABI*)(u64);

    reinterpret_cast<Mutex>(Global(MutexLock))(mutex);
    W<u32>(manager + 0x10, 1);
    Refresh(manager, ModuleSet{manager + 0x48, manager + 0x50, manager + 0x58, manager + 0x60, manager + 0x78, manager + 0x7c, manager + 0x74, true});
    W<u32>(manager + 0x10, 0);
    reinterpret_cast<Mutex>(Global(MutexUnlock))(mutex);

    SortCharacters(manager + 0xb8);

    const float step = R<float>(R<u64>(Global(App)) + 0x19c);
    reinterpret_cast<Mutex>(Global(MutexLock))(mutex);
    W<u32>(manager + 0x10, 1);
    Refresh(manager, ModuleSet{manager + 0x80, manager + 0x88, manager + 0x90, manager + 0x98, manager + 0xb0, manager + 0xb4, manager + 0xac, false});
    W<u32>(manager + 0x10, 0);
    reinterpret_cast<Mutex>(Global(MutexUnlock))(mutex);

    // the update modules, once each with the frame step
    const u32 modules = R<u32>(manager + 0xa0);
    for (u32 i = 0; i < modules; ++i) {
        const u64 module = R<u64>(R<u64>(manager + 0x98) + 8ull * static_cast<s32>(i));
        if (R<u32>(module + 0x30) != 0) {
            PlayProperty(step, module); // A12f: the engine's 0x01cbeb80
            updated.fetch_add(1, std::memory_order_relaxed);
        }
    }

    StartCharacterJobs(manager);
    ticks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI PostPhysicsTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A12b (0x01d0f1a0): one child job of the running task per active character extension (callback 0x01caa360: the extension's post-physics slot + 0x50
    // unless its flag + 0x4c bit 2 is set). The engine leaves the descriptor's mask unwritten: the job has no sync word, so the mask is never read.
    if (LegacyOn()) {
        return 0;
    }
    const u64 app = R<u64>(Global(App));
    const u64 manager = R<u64>(app + 0xb8);
    const u32 count = R<u32>(manager + 0xc0);
    const u32 step = R<u32>(app + 0x19c);
    for (u32 i = 0; i < count; ++i) {
        const u64 ext = R<u64>(R<u64>(manager + 0xb8) + 8ull * static_cast<s32>(i));
        if (R<u32>(ext + 0x30) == 0) {
            continue;
        }
        JobDescriptor desc{};
        desc.callback = Global(PostPhysicsJob);
        const u64 job = reinterpret_cast<u64(PS4_SYSV_ABI*)(JobDescriptor*)>(Global(NewJob))(&desc);
        FillJob(job, PostPhysicsJobVtable, ext, step);
        DropJob(job);
        post_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    post_ticks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// An engine heap block freed: through its allocator when its header (- 0x10) names one, else the C library's free with the header's freed bit set.
void FreeBlock(u64 block) {
    const u32 header = R<u32>(block - 0x10);
    if ((header & 0xff) == 10) {
        if (const u64 allocator = R<u64>(Global(Allocators) + 8ull * (header >> 16)); allocator != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Virtual(allocator, 0x30))(allocator, block, 1);
            return;
        }
    }
    W<u8>(block - 0x10, static_cast<u8>(header) | 0x80);
    Call1(LibcFree, block - 0x10);
}
/// Is the engine object of the class whose type record is at the global `type` (its type chain from + 0x18)?
bool IsA(u64 object, u64 type) {
    const u64 wanted = R<u64>(Global(type));
    for (u64 t = R<u64>(object + 0x18); t != 0; t = R<u64>(t)) {
        if (t == wanted) {
            return true;
        }
    }
    return false;
}

u64 PS4_SYSV_ABI IdleCharacterTick(u64 ext, u64, u64, u64, u64, u64, u64, u64) {
    // A12c (0x0159de60, the character extension's slot + 0x58: its animation job when the extension is not active, + 0x30 == 0), under the extension's spin
    // lock + 0x94: the pose buffer + 0x4db0 freed (when it holds entries) and dropped, the child animation objects of the right class (+ 0x68 list) told
    // through their slot + 0x58, then the two engine steps the active tick also ends with (0x0159e070 on + 0x46a0, 0x01ca3700).
    if (LegacyOn()) {
        return 0;
    }
    SpinLock(ext + 0x94);
    if (const u64 buffer = R<u64>(ext + 0x4db0); buffer != 0 && R<u32>(ext + 0x4db8) != 0) {
        FreeBlock(buffer);
        idle_buffers.fetch_add(1, std::memory_order_relaxed);
    }
    W<u64>(ext + 0x4db0, 0);
    if (const u64 children = R<u64>(ext + 0x68); children != 0) {
        const u32 count = R<u32>(children + 0x50);
        for (u32 i = 0; i < count; ++i) {
            const u64 child = R<u64>(R<u64>(children + 0x48) + 8ull * static_cast<s32>(i));
            if (child != 0 && IsA(child, AnimChildType)) {
                Call1(Virtual(child, 0x58) - NativeDraw::ImageBase() + 0x1000000, child);
                idle_children.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    Call1(IdleStepA, ext + 0x46a0);
    Call1(IdleStepB, ext);
    SpinUnlock(ext + 0x94);
    idle_ticks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI SortVerifyBefore(GuestHooks::MidContext* c) {
    // 0x01d0e6ed, the engine's tick before its qsort of the character extensions (r13 = manager): our sort of a copy
    if (!VerifyOn("sort")) {
        return 0;
    }
    const u64 sorted = c->r13 + 0xb8;
    const u32 count = R<u32>(sorted + 8);
    sort_expected.assign(reinterpret_cast<const u64*>(R<u64>(sorted)), reinterpret_cast<const u64*>(R<u64>(sorted)) + count);
    sort_input = sort_expected;
    SortItems(reinterpret_cast<u64>(sort_expected.data()), count);
    return 0;
}
u64 PS4_SYSV_ABI SortVerifyAfter(GuestHooks::MidContext* c) {
    // 0x01d0e712, after the engine's qsort: its order against ours
    if (!VerifyOn("sort")) {
        return 0;
    }
    const u64 sorted = c->r13 + 0xb8;
    const u32 count = R<u32>(sorted + 8);
    const bool same = count == sort_expected.size() && (count == 0 || std::memcmp(sort_expected.data(), reinterpret_cast<const void*>(R<u64>(sorted)), 8ull * count) == 0);
    if (!same && !sort_first_taken.exchange(true)) {
        std::string t = "in:";
        for (const u64 v : sort_input) {
            t += " " + std::to_string(v & 0xffffff) + "/" + std::to_string(static_cast<s32>(R<u32>(v + 0x54))) + "/" + std::to_string(static_cast<s32>(R<u32>(v + 0x58)));
        }
        t += " | engine:";
        for (u32 i = 0; i < count; ++i) {
            const u64 v = R<u64>(R<u64>(sorted) + 8ull * i);
            t += " " + std::to_string(v & 0xffffff) + "/" + std::to_string(static_cast<s32>(R<u32>(v + 0x54))) + "/" + std::to_string(static_cast<s32>(R<u32>(v + 0x58)));
        }
        t += " | ours:";
        for (const u64 v : sort_expected) {
            t += " " + std::to_string(v & 0xffffff);
        }
        sort_first = t;
    }
    sortv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? sortv_same : sortv_differ).fetch_add(1, std::memory_order_relaxed);
    return 0;
}


namespace {
std::atomic<u64> body_runs{0}, body_evaluated{0}, body_moved{0}, body_turned{0};

/// The engine's stack frame of 0x015a3130 mirrored byte for byte (records point into each other): At(off) = the engine's rbp - off.
struct Frame {
    alignas(32) u8 bytes[0x940] = {};
    u64 At(u32 off) {
        return reinterpret_cast<u64>(bytes) + sizeof(bytes) - off;
    }
};
template <class... A>
u64 CallA(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
void CallEach(u64 list, u32 count, u64 slot) {
    for (u32 i = 0; i < count; ++i) {
        const u64 object = R<u64>(list + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, slot))(object);
    }
}
void Copy16(u64 to, u64 from) {
    std::memcpy(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), 16);
}
/// x86 "equal" of ucomiss: equal or unordered.
bool SameOrNan(float a, float b) {
    return a == b || a != a || b != b;
}

constexpr u64 AnimType = 0x069ae2e0, AnimOf = 0x01d73040, EvaluateGraph = 0x01cceb00, RotateVector = 0x01272150, MulQuat = 0x01270d70;
constexpr u64 DestroyPose = 0x01cc69b0, ApplyRoot = 0x01cac060, FinishAnim = 0x01e258b0, DetachEntity = 0x01d1d1b0, ReaderLock = 0x0120d030;
constexpr u64 IdentityQuat = 0x06843fb0, RecordConstant = 0x024fb9e0, MinStep = 0x024ee174, LengthMin = 0x024ee178, AttachType = 0x068803a0;
} // namespace

u64 PS4_SYSV_ABI PostPhysicsBody(GuestHooks::MidContext* c) {
    // A12d (0x015a3130, an animation extension's post-physics step, slot + 0x50, mid hook at its entry; xmm0 = the step): pre hooks (+ 0x3a70, slot
    // + 0x18); with a step and a pose to evaluate: under the extension's lock (+ 0x94) and its allocator on the thread (TCB - 0x40 = + 0x180), the
    // animation graph evaluated into the pose (record 'XAIT', 0x01cceb00), the pose stage callbacks run (record 'XAAS', list + 0x198), the pending poses
    // freed (+ 0x3a28), the root motion applied to the entity (+ 0x28: position by + 0x160 x the scale, rotation by + 0x170, marked moved + 0x20 bit 0),
    // the next pose taken (+ 0x4dd8 <- + 0x4a20), flags; post hooks (+ 0x3a88, slot + 0x18). Continues at a bare `ret` (0x01e4cfe0): back to the caller.
    if (LegacyOn()) {
        return 0;
    }
    const u64 x = c->rdi;
    float step;
    std::memcpy(&step, c->ymm[0], 4);
    if ((R<u8>(x + 0x4c) & 8) != 0) {
        step = R<float>(R<u64>(Global(App)) + 0x194);
    }
    const NewEngine::Piece piece{"after physics", x, R<u32>(x + 0x54), R<u32>(x + 0x4c)};
    CallEach(R<u64>(x + 0x3a70), R<u32>(x + 0x3a78), 0x18);
    if (std::fabs(step) >= R<float>(Global(MinStep)) && R<u64>(x + 0x60) != 0 && R<u64>(x + 0x68) != 0 && R<u32>(x + 0x30) != 0 &&
        (R<u16>(x + 0x4c) & 0x1001) == 0) {
        const float local_step = step + R<float>(x + 0x4e08);
        const u64 tcb = GuestTcb();
        u64 saved_allocator = R<u64>(tcb - 0x40);
        if (saved_allocator == 0) {
            saved_allocator = R<u64>(Global(Allocators));
            W<u64>(tcb - 0x40, saved_allocator);
        }
        W<u64>(tcb - 0x40, R<u64>(x + 0x180));
        const u64 entity = R<u64>(x + 0x28);
        const u64 anim = entity != 0 && IsA(entity, AnimType) ? CallA(AnimOf, entity) : 0;
        SpinLock(x + 0x94);
        Frame f;
        if (const u64 stages = R<u64>(x + 0x198); stages != 0) {
            W<u32>(stages + 4, 0);
            // record 'XAIT' (rbp - 0x210): the graph evaluation
            W<u32>(f.At(0x8a8), 0);
            W<u64>(f.At(0x8a0), R<u64>(x + 0x198));
            W<u32>(f.At(0x210), 0x54494158);
            W<u32>(f.At(0x20c), 3);
            W<u32>(f.At(0x208), 0xffffffffu);
            W<float>(f.At(0x204), local_step);
            W<u64>(f.At(0x200), 0);
            W<u64>(f.At(0x1f8), R<u64>(x + 0x180));
            W<u64>(f.At(0x1e8), entity);
            W<u64>(f.At(0x1e0), 0);
            W<u32>(f.At(0x1d8), 0);
            W<u64>(f.At(0x1d0), R<u64>(x + 0x188));
            W<u64>(f.At(0x1c8), x + 0x3ea0);
            W<u32>(f.At(0x138), 0);
            W<u32>(f.At(0x120), 0xbf800000u);
            W<u32>(f.At(0x11c), 0xbf800000u);
            W<u32>(f.At(0x118), 0xffffffffu);
            W<u64>(f.At(0x110), R<u64>(x + 0x190));
            W<u64>(f.At(0x100), f.At(0x8a8));
            W<u64>(f.At(0xa8), x + 0x2a08);
            W<u64>(f.At(0x98), x + 0x3a28);
            W<u64>(f.At(0x60), x + 0x46a0);
            W<u64>(f.At(0x40), 0);
            if (entity != 0) {
                Copy16(f.At(0x80), entity + 0x120);
                Copy16(f.At(0x70), entity + 0x140);
            } else {
                Copy16(f.At(0x80), Global(IdentityQuat));
                Copy16(f.At(0x70), Global(IdentityQuat));
            }
            W<u32>(f.At(0xa0), 1);
            CallA(EvaluateGraph, f.At(0x210), R<u64>(x + 0x68));
            W<u32>(x + 0x4e20, R<u32>(x + 0x4e20) + 1);
            body_evaluated.fetch_add(1, std::memory_order_relaxed);
            // record 'XAAS' (rbp - 0x890): the pose stages
            W<u32>(f.At(0x890), 0x53414158);
            W<u32>(f.At(0x88c), 3);
            W<u32>(f.At(0x888), 0xffffffffu);
            W<float>(f.At(0x884), local_step);
            W<u64>(f.At(0x880), 0);
            W<u64>(f.At(0x878), R<u64>(x + 0x180));
            W<u64>(f.At(0x860), 0);
            W<u32>(f.At(0x858), 0);
            W<u32>(f.At(0x7b8), 0);
            W<u64>(f.At(0x798), R<u64>(x + 0x198));
            W<u64>(f.At(0x7a0), R<u64>(x + 0x4db0));
            W<u64>(f.At(0x788), R<u64>(x + 0x98));
            W<u64>(f.At(0x708), 0);
            W<u64>(f.At(0x278), ~0ull); // two stacks of 16-byte entries, top index -1 = empty
            W<u64>(f.At(0x270), ~0ull);
            W<u32>(f.At(0x280), 0);
            W<u32>(f.At(0x27c), 0);
            W<u32>(f.At(0x268), 0);
            std::memcpy(reinterpret_cast<void*>(f.At(0x250)), reinterpret_cast<const void*>(Global(RecordConstant)), 32);
            W<u64>(f.At(0x230), x + 0x46a0);
            W<u32>(f.At(0x218), 0xffffffffu);
            // the entity's rotation inverse applied to the root motion (+ 0x160)
            W<float>(f.At(0x8d0), -R<float>(entity + 0x110));
            W<float>(f.At(0x8cc), -R<float>(entity + 0x114));
            W<float>(f.At(0x8c8), -R<float>(entity + 0x118));
            W<u32>(f.At(0x8c4), R<u32>(entity + 0x11c));
            CallA(RotateVector, f.At(0x8c0), x + 0x160, f.At(0x8d0));
            if (const s32 top = R<s32>(f.At(0x278)); top < 15) {
                Copy16(f.At(0x890) + 0x220 + 16ll * top, f.At(0x8c0));
                W<s32>(f.At(0x278), top + 1);
            }
            if (const s32 top = R<s32>(f.At(0x274)); top <= 14) {
                Copy16(f.At(0x890) + 0x320 + 16ll * top, x + 0x170);
                W<s32>(f.At(0x274), top + 1);
            }
            W<u64>(f.At(0x790), x + 0x2a08);
            W<u64>(f.At(0x868), entity);
            Copy16(f.At(0x250), entity + 0x120);
            Copy16(f.At(0x240), entity + 0x140);
            W<u64>(f.At(0x260), x + 0xa0);
            const u64 list = R<u64>(f.At(0x798));
            for (u32 i = 0, n = R<u32>(list + 4); i < n; ++i) {
                const u64 entry = list + 0x18 + 0x60ull * i;
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(entry - 0x10))(f.At(0x890), entry);
            }
        }
        // the pending poses freed
        for (u32 i = 0, n = R<u32>(x + 0x3a30); i < n; ++i) {
            const u64 slot = R<u64>(x + 0x3a28) + 8ull * i;
            CallA(DestroyPose, R<u64>(slot));
            if (const u64 pose = R<u64>(slot); pose != 0) {
                const u32 header = R<u32>(pose - 0x10);
                const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(Allocators) + 8ull * (header >> 16)) : 0;
                if (allocator != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Virtual(allocator, 0x30))(allocator, pose, 1);
                } else {
                    W<u8>(pose - 0x10, static_cast<u8>(header) | 0x80);
                    CallA(LibcFree, pose - 0x10);
                }
            }
        }
        W<u32>(x + 0x3a30, 0);
        // root motion onto the entity
        if (anim != 0 && R<u64>(x + 0x98) != 0) {
            CallA(ApplyRoot, R<u64>(x + 0x98), anim + 0x238);
            CallA(FinishAnim, anim);
            const float scale = R<float>(anim + 0x258);
            const float ox = R<float>(entity + 0xf0), oy = R<float>(entity + 0xf4), oz = R<float>(entity + 0xf8);
            float nx = scale * R<float>(x + 0x160);
            float ny = scale * R<float>(x + 0x164);
            float nz = scale * R<float>(x + 0x168);
            nx = nx + ox;
            ny = ny + oy;
            nz = nz + oz;
            if (!(SameOrNan(nx, ox) && SameOrNan(oy, ny) && SameOrNan(oz, nz))) {
                W<float>(entity + 0xf0, nx);
                W<float>(entity + 0xf4, ny);
                W<float>(entity + 0xf8, nz);
                W<u8>(entity + 0x20, R<u8>(entity + 0x20) | 1);
                body_moved.fetch_add(1, std::memory_order_relaxed);
            }
            CallA(MulQuat, f.At(0x890), entity + 0x110, x + 0x170);
            float q[4];
            std::memcpy(q, reinterpret_cast<const void*>(f.At(0x890)), 16);
            float len = q[0] * q[0];
            const float yy = q[1] * q[1];
            len = yy + len;
            float zw = q[2] * q[2];
            const float ww = q[3] * q[3];
            zw = zw + ww;
            len = len + zw;
            if (len > R<float>(Global(LengthMin))) {
                const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len)));
                const float half = r * R<float>(Global(LengthMin) + 4);
                float t = r * r;
                t = t * len;
                t = t + R<float>(Global(LengthMin) + 8);
                const float inv = t * half;
                for (float& v : q) {
                    v = inv * v;
                }
            } else {
                std::memcpy(q, reinterpret_cast<const void*>(Global(IdentityQuat)), 16);
            }
            if (!(SameOrNan(q[0], R<float>(entity + 0x110)) && SameOrNan(q[1], R<float>(entity + 0x114)) && SameOrNan(q[2], R<float>(entity + 0x118)) &&
                  SameOrNan(q[3], R<float>(entity + 0x11c)))) {
                std::memcpy(reinterpret_cast<void*>(entity + 0x110), q, 16);
                W<u8>(entity + 0x20, R<u8>(entity + 0x20) | 1);
                body_turned.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // attachments: a matching attachment (+ 0x58 / + 0x60 under the reader count + 0x30, class 0x068803a0) runs the attach transforms (results
        // unused by the engine past the math call)
        if (R<u32>(x + 0x4af8) != 0) {
            CallA(ReaderLock, entity + 0x30);
            u64 found = 0;
            for (u32 i = 0, n = R<u32>(entity + 0x60); i < n && found == 0; ++i) {
                const u64 item = R<u64>(R<u64>(entity + 0x58) + 8ull * static_cast<s32>(i));
                if (item != 0 && IsA(item, AttachType)) {
                    found = item;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(entity + 0x30)).fetch_sub(1);
            if (anim != 0 && found != 0 && R<u32>(R<u64>(x + 0x4aa8) + 0x48) != 0) {
                for (u32 i = 0; i < R<u32>(R<u64>(x + 0x4aa8) + 0x48); ++i) {
                    if (i >= 4 && R<u32>(x + 0x4afc) == 1) {
                        break;
                    }
                    const u64 bone = R<u64>(R<u64>(x + 0x4aa8) + 0x40) + 0x90ull * static_cast<s32>(i);
                    if (R<u32>(bone + 0xc) != 0) {
                        CallA(MulQuat, f.At(0x8e0), entity + 0x110, bone + 0x50);
                    }
                }
            }
        }
        // the next pose: + 0x4dd8 <- + 0x4a20 (counted references)
        const u64 next = R<u64>(x + 0x4a20);
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(x + 0x4dd8)).exchange(next);
        if (next != old) {
            if (next != 0 && R<u32>(next + 8) != 0xdeadc0deu) {
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(next + 8)).fetch_add(1);
            }
            if (old != 0 && R<u32>(old + 8) != 0xdeadc0deu) {
                ReleaseRef32(old);
            }
        }
        SpinUnlock(x + 0x94);
        u32 flags = R<u32>(x + 0x4c);
        if (static_cast<s8>(flags) < 0 && R<u32>(x + 0x2a00) == 2 && R<u64>(x + 0x28) != 0) {
            CallA(DetachEntity, R<u64>(x + 0x28));
            flags = R<u32>(x + 0x4c);
        }
        if ((flags & 0x10) != 0) {
            W<u32>(x + 0x4c, (flags & ~0x10u) | 1); // issue 66: and 0xffffffee, or 1 (015a3ce8); bit 1 (on the query lock list) stays
        }
        W<u64>(tcb - 0x40, saved_allocator);
    }
    if (const u64 skins = R<u64>(x + 0x3a88); !NewEngine::AfterPhysics::Skins(skins, R<u32>(x + 0x3a90))) {
        CallEach(skins, R<u32>(x + 0x3a90), 0x18);
    }
    body_runs.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01e4cfe0); // a bare `ret`: back to the caller
}

// ===== A12e: 0x015a0160, the active character tick (asm in scratchpad ac2.asm). Labels L_xxxx = engine address 0x015axxxx.
namespace {
std::atomic<u64> active_runs{0}, active_rebuilds{0}, active_evals{0}, active_culled{0}, active_events{0}, active_ns{0}, active_lock_ns{0};

/// The engine's 0x6180-byte frame below its 32-aligned rsp: S(off) = rsp + off.
struct BigFrame {
    alignas(32) u8 bytes[0x6180] = {};
    u64 S(u32 off) {
        return reinterpret_cast<u64>(bytes) + off;
    }
};
/// One more reference to a name-table entry (0x02716230 + 0x20 x id: count + 0x10).
void NameRef(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(0x02716230) + 0x20ull * id + 0x10)).fetch_add(1);
}
/// One reference dropped; the last frees the name (0x01e45a60).
void NameUnref(u32 id) {
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(0x02716230) + 0x20ull * id + 0x10)).fetch_sub(1) == 1) {
        CallA(0x01e45a60, u64{id});
    }
}
/// FreeBlock (above) for a block that may be null.
void FreeIfAny(u64 block) {
    if (block != 0) {
        FreeBlock(block);
    }
}
/// The app's reader count on its world (app + 0x108: + 0x23c count, + 0x248 the writer thread, who skips it).
void WorldReadBegin() {
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    if (CallA(0x024bdbd8) != R<u64>(world + 0x248)) {
        CallA(0x0120d030, world + 0x23c);
    }
}
void WorldReadEnd() {
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    if (CallA(0x024bdbd8) != R<u64>(world + 0x248)) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + 0x23c)).fetch_sub(1);
    }
}
/// A counted pointer slot set to `value` (exchange), the new one referenced, the old one released.
void SetCounted(u64 slot, u64 value) {
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(value);
    if (value == old) {
        return;
    }
    if (value != 0 && R<u32>(value + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(value + 8)).fetch_add(1);
    }
    if (old != 0 && R<u32>(old + 8) != 0xdeadc0deu) {
        ReleaseRef32(old);
    }
}
constexpr u64 TypeAnimEntity = 0x069ae2e0, TypeRigEntity = 0x069b1a20;
} // namespace

/// A12e (0x015a0160, the character animation extension's active tick, mid hook at its entry; xmm0 = the step). It shares its address with the K2
/// hook K2_TaskObject (the lock-list fix): hooks on one address chain, the later installed runs first, and this one returns past the function, so
/// its hooks.json entry must stay BEFORE K2_TaskObject (K2 runs first, returns 0, then this).
u64 PS4_SYSV_ABI ActiveTick(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 x = c->rdi;
    const NewEngine::Piece piece{"animation", x, R<u32>(x + 0x54), R<u32>(x + 0x4c)};
    const auto t0 = std::chrono::steady_clock::now();
    struct Timer {
        std::chrono::steady_clock::time_point t;
        ~Timer() { active_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count(), std::memory_order_relaxed); }
    } timer{t0};
    float step;
    std::memcpy(&step, c->ymm[0], 4);
    if ((R<u8>(x + 0x4c) & 8) != 0) {
        step = R<float>(R<u64>(Global(App)) + 0x194);
    }
    CallEach(R<u64>(x + 0x3a40), R<u32>(x + 0x3a48), 0x18);
    BigFrame f;
    const u64 tcb = GuestTcb();
    u64 entity = 0, saved_allocator = 0, rebuilt_block = 0, rebuilt_made = 0;
    u32 guided_result = 0; // the engine's eax into 0x015a2425
    if (!(std::fabs(step) >= R<float>(Global(0x024ee164))) || R<u64>(x + 0x60) == 0 || R<u32>(x + 0x30) == 0 || (R<u32>(x + 0x4c) & 1) != 0) {
        goto L_2df3;
    }
    entity = R<u64>(x + 0x28);
    {
        // the tick holds a reference on the entity
        if (entity != 0 && R<u32>(entity + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(entity + 8)).fetch_add(1);
        }
        // distance cull flag (+ 0x4c bit 12): set when the camera is farther than + 0x4e10 + K170, cleared when closer than + 0x4e10
        const float limit = R<float>(x + 0x4e10);
        u32 flags = R<u32>(x + 0x4c);
        const bool check = (entity != 0 && 0.0f < limit) || (flags & 0x1000) != 0;
        if (check) {
            const u64 camera = R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2c8);
            float dx = R<float>(camera + 0x120) - R<float>(entity + 0x120);
            float dy = R<float>(camera + 0x124) - R<float>(entity + 0x124);
            float dz = R<float>(camera + 0x128) - R<float>(entity + 0x128);
            dx = dx * dx;
            dy = dy * dy;
            float s = dy + dx;
            dz = dz * dz;
            s = s + dz;
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
            float a = r * r;
            float r2 = r * R<float>(Global(0x024ee16c));
            a = a * s;
            a = a + R<float>(Global(0x024ee168));
            r2 = r2 * s;
            a = a * r2;
            const float distance = s == 0.0f ? 0.0f : a;
            if ((flags & 0x1000) == 0) {
                const float far_limit = limit + R<float>(Global(0x024ee170));
                if (distance > far_limit) {
                    W<u32>(x + 0x4c, flags | 0x1000);
                }
            } else {
                if (!(limit < 0.0f || limit != limit) && distance >= limit) {
                    active_culled.fetch_add(1, std::memory_order_relaxed);
                    TLG_C_PATH("a12e_distance_cull", "character {:#x} culled at distance {}", x, distance);
                    goto L_2d8b;
                }
                W<u32>(x + 0x4c, flags & ~0x1000u);
            }
        }
        const u32 carried = R<u32>(x + 0x4e04);
        W<u32>(x + 0x4e08, carried);
        W<u32>(x + 0x4e04, 0);
        W<u32>(f.S(0x78), carried);
        WorldReadBegin();
        CallA(0x01d1b320, entity);
        WorldReadEnd();
        saved_allocator = R<u64>(tcb - 0x40);
        if (saved_allocator == 0) {
            saved_allocator = R<u64>(Global(Allocators));
            W<u64>(tcb - 0x40, saved_allocator);
        }
        W<u64>(f.S(0x50), saved_allocator);
        W<u64>(tcb - 0x40, R<u64>(x + 0x180));
        // the rig's named channels re-bound when their count changed (+ 0x4ab8 vs rig + 0x30): names + 0x4ab0 / + 0x4ac8 / + 0x4ae0
        const u64 rig = R<u64>(x + 0x4aa8);
        W<u64>(f.S(0x88), rig);
        if (rig != 0) {
            const u32 n = R<u32>(x + 0x4ab8);
            W<u32>(f.S(0x80), n);
            if (R<u32>(rig + 0x30) != n && n == R<u32>(x + 0x4ad0) && n != 0 && R<u32>(x + 0x4ad0) != 0) {
                CallA(0x0162bb90, rig);
                for (u32 i = 0; i < n; ++i) {
                    const u32 a = R<u32>(R<u64>(x + 0x4ab0) + 4ull * static_cast<s32>(i));
                    NameRef(a);
                    const u32 b = R<u32>(R<u64>(x + 0x4ac8) + 4ull * static_cast<s32>(i));
                    NameRef(b);
                    W<u32>(f.S(0x5150), b);
                    const u32 cc = R<u32>(R<u64>(x + 0x4ae0) + 4ull * static_cast<s32>(i));
                    NameRef(cc);
                    W<u32>(f.S(0x4140), cc);
                    CallA(0x0162b890, rig, u64{a}, f.S(0x5150), f.S(0x4140));
                    if (cc != 0) {
                        NameUnref(cc);
                        W<u32>(f.S(0x4140), 0);
                    }
                    if (b != 0) {
                        NameUnref(b);
                        W<u32>(f.S(0x5150), 0);
                    }
                    if (a != 0) {
                        NameUnref(a);
                    }
                }
                if (const u64 e2 = R<u64>(x + 0x28); e2 != 0 && IsA(e2, TypeAnimEntity)) {
                    if (const u64 anim = CallA(AnimOf, e2); anim != 0) {
                        CallA(0x0162bca0, rig, anim);
                    }
                }
            }
        }
    }
    {
        const auto l0 = std::chrono::steady_clock::now();
        SpinLock(x + 0x94);
        active_lock_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - l0).count(), std::memory_order_relaxed);
    }
    CallA(0x015a2e80, x + 0x46a0);
    W<u64>(f.S(0x88), x + 0x46a0);
    {
        // a graph change (+ 0x60 new, + 0x68 current): the old graph's exit record 'XAER' to its node's exit handler (+ 0xda0 table), state freed
        const u64 graph = R<u64>(x + 0x60), current = R<u64>(x + 0x68);
        if (current == graph) {
            goto L_0b2f;
        }
        if (current != 0) {
            const u64 rec = f.S(0x5150);
            W<u32>(rec, 0x52454158);
            W<u32>(rec + 4, 0);
            W<u32>(rec + 8, 0xffffffffu);
            W<u32>(rec + 0xc, 0);
            W<u64>(rec + 0x10, 0);
            W<u64>(rec + 0x18, R<u64>(x + 0x180));
            std::memset(reinterpret_cast<void*>(rec + 0x28), 0, 16);
            W<u32>(rec + 0x38, 0);
            const u64 table = R<u64>(x + 0x188);
            W<u64>(rec + 0x40, table);
            W<u64>(rec + 0x48, x + 0xda0);
            W<u32>(rec + 0xd8, 0);
            W<u64>(rec + 0xf0, x + 0x19a0);
            for (u32 i = 0, n = R<u32>(table + 8); i < n; ++i) {
                if (R<u64>(R<u64>(table + 0x10) + 8ull * i) == current) {
                    W<u32>(rec + 0x38, i);
                    break;
                }
            }
            if (const u64 node = R<u64>(current + 0x28); node != 0) {
                if (const s32 kind = R<s32>(node + 0x24); kind != 0) {
                    if (const u64 handler = R<u64>(x + 0xda0 + 8ll * kind); handler != 0) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(handler)(rec, node);
                    }
                }
            }
            FreeIfAny(R<u64>(x + 0x188));
            if (const u64 state = R<u64>(x + 0x190); state != 0) {
                CallA(0x01ca94b0, state);
                FreeIfAny(state);
            }
            W<u64>(x + 0x188, 0);
            W<u64>(x + 0x190, 0);
        }
        // no graph: the pose copied from the entity's animation (same bone count) or a rig entity's bones
        if (R<u64>(x + 0x60) == 0) {
            const u64 pose = R<u64>(x + 0x98), e = R<u64>(x + 0x28);
            if (pose != 0 && e != 0) {
                if (IsA(e, TypeAnimEntity)) {
                    if (const u64 anim = CallA(AnimOf, e); anim != 0) {
                        const u64 src = R<u64>(anim + 0x250), dst = R<u64>(x + 0x98);
                        const s32 n = R<s32>(src);
                        if (static_cast<u32>(n) == R<u32>(dst)) {
                            const s32 last = n - 1 < 0 ? 0 : n - 1;
                            std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), (static_cast<u32>(last) << 6) + 0x50u);
                        }
                    }
                } else if (IsA(e, TypeRigEntity)) {
                    const u32 n = R<u32>(pose);
                    if (n - 1 < R<u32>(e + 0x48)) {
                        u64 out = pose + 0x30;
                        for (u32 i = 0; i != n; ++i) {
                            const u64 bone = R<u64>(R<u64>(e + 0x40) + 8ull * static_cast<s32>(i));
                            Copy16(out - 0x20, bone + 0xf0);
                            Copy16(out - 0x10, bone + 0x110);
                            Copy16(out, bone + 0x100);
                            W<u32>(out + 0x10, 0);
                            W<u32>(out + 0x14, R<u32>(bone + 0x210));
                            out += 0x40;
                        }
                    }
                }
            }
        }
        FreeIfAny(R<u64>(x + 0x198));
        W<u64>(x + 0x198, 0);
        SetCounted(x + 0x68, R<u64>(x + 0x60));
    }
L_0b2f:
    if (R<u64>(x + 0x68) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(x, 0x68))(x);
    }
    if (R<u64>(x + 0x180) == 0) {
        SetCounted(x + 0x68, 0);
        goto L_2d64;
    }
    if (const u64 e = R<u64>(x + 0x28); e != 0 && IsA(e, TypeAnimEntity)) {
        if (const u64 anim = CallA(AnimOf, e); anim != 0 && R<u32>(anim + 0x240) != R<u32>(x + 0xd0)) {
            CallA(0x01cd3ed0, x + 0xa0);
            CallA(0x01cd4ae0, x + 0xa0, R<u64>(x + 0x180), anim, u64{0}, u64{0}, u64{1});
        }
    }
    if (R<u64>(x + 0x68) == 0) {
        goto L_2425;
    }
    // ---- continues at 0x015a0c8d (next section)
    {
        // ---- 0x015a0c8d: the graph's state needs a rebuild when it has none (+ 0x188), its version changed (+ 0x90), or a watcher (+ 0x70 list,
        // 0x01ca9810 per item with the entity) asks for it
        const u64 current = R<u64>(x + 0x68);
        const u64 table = R<u64>(x + 0x188);
        bool rebuild = table == 0;
        u32 changed = table != 0 && R<u32>(table) != R<u32>(current + 0x90) ? 1u : 0u;
        W<u64>(f.S(0x80), current);
        const float carried = R<float>(f.S(0x78));
        u32 asked = 0;
        if (const u32 n = R<u32>(x + 0x78); n != 0) {
            for (u64 p = R<u64>(x + 0x70), end = p + 8ull * n; p != end;) {
                const u64 item = R<u64>(p);
                if (item != 0 && R<u32>(item + 8) != 0xdeadc0deu) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(item + 8)).fetch_add(1);
                }
                const u32 r = static_cast<u32>(CallA(0x01ca9810, item, entity));
                if (r != 0) {
                    asked = 1;
                }
                if (item != 0 && R<u32>(item + 8) != 0xdeadc0deu) {
                    ReleaseRef32(item);
                }
                p += 8;
                if (r != 0) {
                    break;
                }
            }
        }
        step = carried + step; // the step carried from the last tick (+ 0x4e04) added
        rebuild = rebuild || (asked | changed) != 0;
        if (!rebuild) {
            goto L_183d;
        }
        active_rebuilds.fetch_add(1, std::memory_order_relaxed);
        // the watcher list emptied
        for (u32 i = 0; i < R<u32>(x + 0x78); ++i) {
            const u64 slot = R<u64>(x + 0x70) + 8ull * i;
            if (const u64 item = R<u64>(slot); item != 0) {
                W<u64>(slot, 0);
                if (R<u32>(item + 8) != 0xdeadc0deu) {
                    ReleaseRef32(item);
                }
            }
        }
        W<u32>(x + 0x78, 0);
        WorldReadBegin();
        const u64 allocator = R<u64>(x + 0x180);
        const auto make_record = [&](u64 visitor_a_vtable, u64 visitor_b_vtable, bool first) {
            const u64 rec = f.S(0x5150);
            W<u32>(rec, 0x434f4158); // 'XAOC'
            W<u32>(rec + 4, 0);
            W<u32>(rec + 8, 0xffffffffu);
            W<u32>(rec + 0xc, 0);
            W<u64>(rec + 0x10, 0);
            W<u64>(rec + 0x18, allocator);
            W<u64>(rec + 0x28, entity);
            W<u64>(rec + 0x30, 0);
            W<u32>(rec + 0x38, 0);
            W<u64>(rec + 0x40, 0);
            W<u64>(rec + 0x48, x + 0x5a0);
            W<u32>(rec + 0xd8, 0);
            W<u64>(rec + 0xf0, f.S(0x4140));
            W<u64>(rec + 0xf8, f.S(0x3138));
            W<u64>(rec + 0x100, x + 0x15a0);
            W<u64>(rec + 0x108, first ? x + 0x70 : 0);
            W<u64>(f.S(0x4140), Global(visitor_a_vtable));
            W<u64>(f.S(0x3138), Global(visitor_b_vtable));
        };
        const auto visit = [&] {
            if (const s32 kind = R<s32>(current + 0x24); kind != 0) {
                if (const u64 handler = R<u64>(x + 0x5a0 + 8ll * kind); handler != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(handler)(f.S(0x5150), current);
                }
            }
        };
        // pass 1: the visitors count what the graph needs
        make_record(0x026e8278, 0x026e7b10, true);
        W<u64>(f.S(0x4148), 0);
        W<u64>(f.S(0x3140), 0);
        visit();
        // the state block: header 0x30, then lo x 8, lo x 4, lo bytes (16-aligned), then hi bytes
        const u64 counts = R<u64>(f.S(0x4148));
        const u32 lo = static_cast<u32>(counts), hi = static_cast<u32>(counts >> 32);
        const u32 at_b = 8 * lo + 0x30, at_c = 4 * lo + 8 * lo + 0x30, at_d = (lo + at_c + 0xf) & ~0xfu, total = hi + at_d;
        u64 block = 0;
        if (total != 0) {
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, total, 0x20, 1);
        }
        std::memset(reinterpret_cast<void*>(block), 0, total);
        W<u32>(block + 4, total);
        W<u32>(block + 8, R<u32>(f.S(0x4148)));
        W<u64>(block + 0x10, block + 0x30);
        W<u64>(block + 0x18, block + at_b);
        W<u64>(block + 0x20, block + at_c);
        W<u64>(block + 0x28, block + at_d);
        const u64 made = CallA(0x01ca9320, f.S(0x3138), allocator);
        W<u64>(f.S(0x78), made);
        rebuilt_block = block;
        rebuilt_made = made;
        // pass 2: the visitors fill the block
        make_record(0x026e8290, 0x026e7b30, false);
        W<u32>(f.S(0x4148), 0);
        W<u32>(f.S(0x3140), 0);
        W<u64>(f.S(0x4150), block);
        W<u64>(f.S(0x3148), made);
        visit();
        WorldReadEnd();
        if (R<u64>(x + 0x188) == 0) {
            goto L_172c;
        }
        // ---- continues at 0x015a121e
        // ---- 0x015a121e: the graph (re)started: an 'XAIT' record with the node dispatch table (0x400 bytes at S(0x5150)) to 0x01cc4020
        {
            const u64 state = R<u64>(x + 0x190), table = R<u64>(x + 0x188);
            const u64 hook = (R<u32>(x + 0x4de0) != 0 || R<u32>(x + 0x4df0) != 0) ? Global(0x01601990) : 0;
            const u64 dispatch = f.S(0x5150);
            std::memset(reinterpret_cast<void*>(dispatch), 0, 0x400);
            // node kind -> handler, as the engine lays it out (offsets from the table start)
            constexpr std::pair<u32, u64> handlers[] = {
                {0x008, 0x01cc53f0}, {0x010, 0x01cc5db0}, {0x028, 0x01cc5fa0}, {0x030, 0x01cc61d0}, {0x100, 0x01cc4020}, {0x110, 0x01cc25c0},
                {0x118, 0x01cc4230}, {0x120, 0x01cc4910}, {0x128, 0x01cc4b30}, {0x130, 0x01cc4d70}, {0x138, 0x01cc4fd0}, {0x140, 0x01cc5210},
                {0x208, 0x01606fe0}, {0x210, 0x01cc4d70}, {0x218, 0x01cc4fd0}, {0x220, 0x01cc5210}, {0x228, 0x01cc4d70}, {0x230, 0x0160ab00},
                {0x238, 0x0160e020}, {0x240, 0x016106e0}, {0x248, 0x016199c0}, {0x258, 0x0161e160}, {0x260, 0x01602180}, {0x268, 0x01603e30},
                {0x270, 0x01606270}, {0x278, 0x01605e10}, {0x280, 0x01606900}, {0x288, 0x016233e0}, {0x290, 0x01622100}, {0x298, 0x01620520},
                {0x2a0, 0x0160ffb0}, {0x2a8, 0x0161be80}, {0x2b0, 0x0161c900}, {0x2b8, 0x0161c4b0}, {0x2c0, 0x01619260},
            };
            for (const auto& [off, fn] : handlers) {
                W<u64>(dispatch + off, Global(fn));
            }
            const u64 rec = f.S(0x4140);
            W<u32>(rec, 0x54494158); // 'XAIT'
            W<u32>(rec + 4, 2);
            W<u32>(rec + 8, 0xffffffffu);
            W<float>(rec + 0xc, step);
            W<u64>(rec + 0x10, 0);
            W<u64>(rec + 0x18, allocator);
            W<u64>(rec + 0x28, entity);
            W<u64>(rec + 0x30, 0);
            W<u32>(rec + 0x38, 0);
            W<u64>(rec + 0x40, table);
            W<u64>(rec + 0x48, dispatch);
            W<u32>(rec + 0xd8, 0);
            W<u32>(rec + 0xf0, 0xbf800000u);
            W<u32>(rec + 0xf4, 0xbf800000u);
            W<u32>(rec + 0xf8, 0xffffffffu);
            W<u64>(rec + 0x100, state);
            W<u64>(rec + 0x108, 0);
            std::memset(reinterpret_cast<void*>(rec + 0x118), 0, 16);
            W<u64>(rec + 0x128, 0);
            W<u64>(rec + 0x130, x + 0x5a0);
            W<u64>(rec + 0x138, x + 0xda0);
            W<u64>(rec + 0x140, x + 0x11a0);
            W<u64>(rec + 0x148, x + 0x15a0);
            W<u64>(rec + 0x150, x + 0x19a0);
            W<u64>(rec + 0x158, x + 0x42a0);
            std::memset(reinterpret_cast<void*>(rec + 0x160), 0, 16);
            W<u32>(rec + 0x170, 0);
            W<u64>(rec + 0x178, 0);
            W<u64>(rec + 0x180, hook);
            W<u64>(rec + 0x188, block);
            W<u32>(rec + 0x190, 0);
            W<u64>(rec + 0x198, block);
            CallA(0x01cc4020, rec, current);
            // then the node's enter record 'XAER' (handlers + 0xda0)
            const u64 er = f.S(0x5150);
            const u64 table2 = R<u64>(x + 0x188);
            W<u32>(er, 0x52454158);
            W<u32>(er + 4, 0);
            W<u32>(er + 8, 0xffffffffu);
            W<u32>(er + 0xc, 0);
            W<u64>(er + 0x10, 0);
            W<u64>(er + 0x18, R<u64>(x + 0x180));
            std::memset(reinterpret_cast<void*>(er + 0x28), 0, 16);
            W<u32>(er + 0x38, 0);
            W<u64>(er + 0x40, table2);
            W<u64>(er + 0x48, x + 0xda0);
            W<u32>(er + 0xd8, 0);
            W<u64>(er + 0xf0, x + 0x19a0);
            for (u32 i = 0, n = R<u32>(table2 + 8); i < n; ++i) {
                if (R<u64>(R<u64>(table2 + 0x10) + 8ull * i) == current) {
                    W<u32>(er + 0x38, i);
                    break;
                }
            }
            if (const u64 node = R<u64>(current + 0x28); node != 0) {
                if (const s32 kind = R<s32>(node + 0x24); kind != 0) {
                    if (const u64 handler = R<u64>(x + 0xda0 + 8ll * kind); handler != 0) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(handler)(er, node);
                    }
                }
            }
        }
        goto L_1786;
    }
L_172c:
    goto L_17cc;
L_1786:
    // ---- continues at 0x015a1786 (rax = R(x + 0x188), r13 = entity, r15 = x + 0x190)
    FreeIfAny(R<u64>(x + 0x188));
L_17cc:
    {
        // the rebuilt state block and visitor result take the place of the old ones (+ 0x188 version stamp, + 0x190)
        if (const u64 old = R<u64>(x + 0x190); old != 0) {
            CallA(0x01ca94b0, old);
            FreeIfAny(old);
        }
        W<u32>(rebuilt_block, R<u32>(R<u64>(f.S(0x80)) + 0x90));
        W<u64>(x + 0x188, rebuilt_block);
        W<u64>(x + 0x190, rebuilt_made);
    }
L_183d:
    if (R<u64>(x + 0x68) == 0 || R<u64>(x + 0x188) == 0) {
        goto L_2425;
    }
    {
        // ---- 0x015a185d: the evaluation proper
        if (R<u64>(x + 0x4db0) == 0) {
            W<u32>(x + 0x4db8, R<u64>(entity + 0x18) != R<u64>(Global(TypeAnimEntity)) ? 1u : 0u);
            W<u64>(x + 0x4db0, CallA(0x01ca5600, x));
        }
        W<u32>(x + 0x29e4, 0);
        std::memset(reinterpret_cast<void*>(x + 0x25d4), 0, 16);
        CallA(0x0127a110, x + 0x29e8, u64{0});
        u64 stages = R<u64>(x + 0x198);
        if (stages == 0) {
            // the pose stage list: + 0x50 nodes x 256 bytes (0x200 .. 0x10000), header 8 bytes then 0x60-byte entries
            const u32 want = R<u32>(R<u64>(x + 0x68) + 0x50) << 8;
            const u32 size = want < 0x200 ? 0x200u : (want < 0x10000 ? want : 0x10000u);
            const u64 allocator = R<u64>(x + 0x180);
            stages = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, size, 0x20, 1);
            const u32 count = (size - 8) / 0x60;
            W<u32>(stages, count);
            W<u32>(stages + 4, 0);
            std::memset(reinterpret_cast<void*>(stages + 8), 0, u64{count} * 0x60);
            W<u64>(x + 0x198, stages);
        }
        W<u32>(stages + 4, 0);
        W<u32>(f.S(0x3138), 0);
        W<u64>(f.S(0x3140), R<u64>(x + 0x198));
        const u64 rec = f.S(0x4140);
        W<u32>(rec, 0x54494158); // 'XAIT'
        W<u32>(rec + 4, 2);
        W<u32>(rec + 8, 0xffffffffu);
        const u32 flags = R<u32>(x + 0x4c);
        W<float>(rec + 0xc, (flags & 0x10) != 0 ? 0.0f : step);
        W<u64>(rec + 0x10, 0);
        W<u64>(rec + 0x18, R<u64>(x + 0x180));
        W<u64>(rec + 0x28, entity);
        W<u64>(rec + 0x30, 0);
        W<u32>(rec + 0x38, 0);
        W<u64>(rec + 0x40, R<u64>(x + 0x188));
        W<u64>(rec + 0x48, x + 0x9a0);
        W<u32>(rec + 0xd8, 0);
        W<u32>(rec + 0xf0, 0xbf800000u);
        W<u32>(rec + 0xf4, 0xbf800000u);
        W<u32>(rec + 0xf8, 0xffffffffu);
        W<u64>(rec + 0x100, R<u64>(x + 0x190));
        W<u64>(rec + 0x108, 0);
        W<u32>(rec + 0x154, 0);
        W<u64>(rec + 0x160, 0);
        W<u32>(rec + 0x174, 0);
        std::memset(reinterpret_cast<void*>(rec + 0x1b8), 0, 16);
        W<u64>(rec + 0x110, f.S(0x3138));
        W<u64>(rec + 0x118, x + 0x25c4);
        W<u64>(rec + 0x120, x + 0x29e8);
        W<u64>(rec + 0x128, x + 0x3aa0);
        W<u64>(rec + 0x130, x + 0x5a0);
        W<u64>(rec + 0x138, x + 0xda0);
        W<u64>(rec + 0x140, x + 0x11a0);
        W<u64>(rec + 0x148, x + 0x15a0);
        W<u64>(rec + 0x150, x + 0x19a0);
        W<u64>(rec + 0x158, x + 0x42a0);
        W<u64>(rec + 0x168, x + 0x2a08);
        W<u32>(rec + 0x170, ((flags >> 4) & 0x20) | 1);
        W<u64>(rec + 0x178, x + 0x3a28);
        W<u64>(rec + 0x180, (R<u32>(x + 0x4de0) != 0 || R<u32>(x + 0x4df0) != 0) ? Global(0x01601990) : 0);
        if (entity != 0) {
            Copy16(rec + 0x190, entity + 0x120);
            Copy16(rec + 0x1a0, entity + 0x140);
        } else {
            Copy16(rec + 0x190, Global(IdentityQuat));
            Copy16(rec + 0x1a0, Global(IdentityQuat));
        }
        W<u64>(rec + 0x1b0, x + 0x46a0);
        W<u32>(rec + 0x1c8, 0);
        W<u64>(rec + 0x1d0, 0);
        if (R<u64>(x + 0x4db0) == 0) {
            goto L_1cad;
        }
        CallA(EvaluateGraph, rec, R<u64>(x + 0x68));
        active_evals.fetch_add(1, std::memory_order_relaxed);
        W<u32>(x + 0x2a00, R<u32>(rec + 0xd8));
        // ---- continues at 0x015a1c80
        {
            const u64 stages_now = R<u64>(x + 0x198);
            const float used = static_cast<float>(static_cast<s64>(R<u32>(stages_now + 4)));
            const float count = static_cast<float>(static_cast<s64>(R<u32>(stages_now)));
            W<float>(x + 0x4e0c, used / count); // stage list fill
            W<u32>(x + 0x4e1c, R<u32>(x + 0x4e1c) + 1);
        }
    }
L_1cad:
    {
        // ---- 0x015a1cad: the next pose: the last entry of + 0x4a30 (count + 0x4a38, 16-byte {pose, counted}) or none
        if (const u32 n = R<u32>(x + 0x4a38); n != 0) {
            const u64 entry = R<u64>(x + 0x4a30) + 16ll * static_cast<s32>(n - 1);
            SetCounted(x + 0x4a20, R<u64>(entry + 8));
            W<u64>(x + 0x4a28, R<u64>(entry));
        } else {
            SetCounted(x + 0x4a20, 0);
            W<u64>(x + 0x4a28, 0);
        }
        // a character flagged for the guide (+ 0x4c bit 10) asks the AI world (0x0188c460); a yes marks its attachment (class 0x06866278, + 0x12c)
        u32 guided = 0;
        if ((R<u8>(x + 0x4d) & 4) != 0) {
            guided = static_cast<u32>(CallA(0x0188c460, R<u64>(R<u64>(Global(0x06832568)) + 0x70), x));
            if (guided != 0) {
                const u64 e = R<u64>(x + 0x28);
                CallA(ReaderLock, e + 0x30);
                u64 found = 0;
                for (u32 i = 0, n = R<u32>(e + 0x60); i < n && found == 0; ++i) {
                    const u64 item = R<u64>(R<u64>(e + 0x58) + 8ull * static_cast<s32>(i));
                    if (item != 0 && IsA(item, 0x06866278)) {
                        found = item;
                    }
                }
                std::atomic_ref<s32>(*reinterpret_cast<s32*>(e + 0x30)).fetch_sub(1);
                if (found != 0) {
                    W<u32>(found + 0x12c, 1);
                }
            }
        }
        W<u32>(f.S(0x48), guided);
        // record 'XAAS': the pose stages run (+ 0x198 list)
        const u64 rec = f.S(0x5150);
        const u64 stages = R<u64>(x + 0x198);
        W<u32>(rec, 0x53414158);
        W<u32>(rec + 4, 2);
        W<u32>(rec + 8, 0xffffffffu);
        W<float>(rec + 0xc, step);
        W<u64>(rec + 0x10, 0);
        W<u64>(rec + 0x18, R<u64>(x + 0x180));
        W<u64>(rec + 0x28, entity);
        W<u64>(rec + 0x30, 0);
        W<u32>(rec + 0x38, 0);
        std::memset(reinterpret_cast<void*>(rec + 0x40), 0, 16);
        W<u32>(rec + 0xd8, 0);
        W<u64>(rec + 0xf0, R<u64>(x + 0x4db0));
        W<u64>(rec + 0xf8, stages);
        W<u64>(rec + 0x100, x + 0x2a08);
        W<u64>(rec + 0x610, ~0ull); // the two 16-entry stacks (top index -1 = empty) and a third index
        W<u64>(rec + 0x618, ~0ull);
        W<u64>(rec + 0x620, ~0ull);
        W<u32>(rec + 0x628, 0);
        W<u64>(rec + 0x630, 0);
        if (entity != 0) {
            Copy16(rec + 0x640, entity + 0x120);
            Copy16(rec + 0x650, entity + 0x140);
        } else {
            Copy16(rec + 0x640, Global(IdentityQuat));
            Copy16(rec + 0x650, Global(IdentityQuat));
        }
        W<u64>(rec + 0x660, x + 0x46a0);
        std::memset(reinterpret_cast<void*>(rec + 0x668), 0, 16);
        W<u32>(rec + 0x678, 0xffffffffu);
        if (R<u64>(x + 0x4db0) == 0) {
            goto L_2421;
        }
        for (u32 i = 0, n = R<u32>(stages + 4); i < n; ++i) {
            const u64 entry = stages + 0x18 + 0x60ull * i;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(entry - 0x10))(rec, entry);
        }
        if (R<s32>(rec + 0x610) < 0) {
            goto L_2421;
        }
        // ---- continues at 0x015a20d0
        // ---- 0x015a20d0: the stage results (XAAS stacks): the finished pose (+ 0x610 stack of pointers at + 0x108)
        const s32 top_pose = R<s32>(rec + 0x610);
        const u64 pose_out = R<u64>(rec + 0x108 + 8ll * top_pose);
        W<s32>(rec + 0x610, top_pose - 1);
        if (pose_out == 0) {
            goto L_2421;
        }
        const u32 bones = R<u32>(pose_out);
        const u32 pose_bytes = (static_cast<u32>(static_cast<s32>(bones) - 1 < 0 ? 0 : static_cast<s32>(bones) - 1) << 6) + 0x50;
        bool copied = false;
        if (const u64 pose = R<u64>(x + 0x98); pose != 0) {
            if (R<u32>(pose) == bones) {
                std::memcpy(reinterpret_cast<void*>(pose), reinterpret_cast<const void*>(pose_out), pose_bytes);
                copied = true;
            } else {
                FreeBlock(pose);
            }
        }
        if (!copied) {
            u64 allocator = R<u64>(x + 0x180);
            if (allocator == 0) {
                allocator = R<u64>(tcb - 0x40);
                if (allocator == 0) {
                    allocator = R<u64>(Global(Allocators));
                    W<u64>(tcb - 0x40, allocator);
                }
            }
            const u64 pose = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, pose_bytes, 0x10, 1);
            std::memcpy(reinterpret_cast<void*>(pose), reinterpret_cast<const void*>(pose_out), pose_bytes);
            W<u64>(x + 0x98, pose);
        }
        // the bone matrices for the renderer (+ 0xd8, + 0xd0 bones, dirty bytes + 0xe8)
        if (const u32 n = R<u32>(x + 0xd0); n != 0 && bones == n) {
            std::memcpy(reinterpret_cast<void*>(R<u64>(x + 0xd8)), reinterpret_cast<const void*>(pose_out + 0x10), u64{n} << 6);
            W<u32>(x + 0xf0, 1);
            for (u32 i = 0; i < R<u32>(x + 0xd0); ++i) {
                W<u8>(R<u64>(x + 0xe8) + i, 2);
            }
            W<u32>(x + 0xf4, 0);
        }
        FreeBlock(pose_out);
        // root motion (+ 0x618 stack: translation, + 0x61c stack: rotation, identity 0x02511bd0 when empty), in the entity's frame
        const u64 tops = R<u64>(rec + 0x618);
        const s32 top_move = static_cast<s32>(tops), top_turn = static_cast<s32>(tops >> 32);
        std::memset(reinterpret_cast<void*>(f.S(0x100)), 0, 16);
        if (top_move >= 0) {
            Copy16(f.S(0x100), rec + 0x210 + 16ll * top_move);
            W<s32>(rec + 0x618, top_move - 1);
        }
        Copy16(x + 0x140, f.S(0x100));
        if (top_turn >= 0) {
            Copy16(x + 0x150, rec + 0x310 + 16ll * top_turn);
            W<s32>(rec + 0x61c, top_turn - 1);
        } else {
            Copy16(x + 0x150, Global(0x02511bd0));
        }
        CallA(RotateVector, f.S(0xf0), x + 0x140, entity + 0x110);
        Copy16(x + 0x160, f.S(0xf0));
        Copy16(x + 0x170, x + 0x150);
        // a spare buffer pair (+ 0x614 stack) freed
        const s32 top_spare = R<s32>(rec + 0x614);
        if (top_spare < 0) {
            goto L_2421;
        }
        const u64 spare = R<u64>(rec + 0x188 + 8ll * top_spare);
        W<s32>(rec + 0x614, top_spare - 1);
        if (spare != 0) {
            FreeIfAny(R<u64>(spare));
            FreeBlock(spare);
        }
    }
L_2421:
    guided_result = R<u32>(f.S(0x48));
L_2425:
    W<u32>(f.S(0x48), guided_result);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(x, 0x78))(x);
    {
        // ---- 0x015a243b: condition results (+ 0x4de8, + 0x4df0 entries of 16 bytes {name a, name b, last true, last exists}):
        // a change posts the event "ConditionResult.a[.b].True/False/NotExist" (0x01d2c2b0 on app + 0xd0)
        const u32 n = R<u32>(x + 0x4df0);
        for (u32 i = 0; i < n; ++i) {
            const u64 entry = R<u64>(x + 0x4de8) + 16ll * static_cast<s32>(i);
            CallA(0x015a2ff0, x, entry, u64{R<u32>(entry + 4)}, f.S(0x11c), f.S(0x118));
            const u32 exists = R<u32>(f.S(0x11c)), truth = R<u32>(f.S(0x118));
            const u64 e = R<u64>(x + 0x4de8) + 16ll * static_cast<s32>(i);
            const u32 last_exists = R<u32>(e + 0xc);
            const char* format = nullptr;
            u64 buffer = 0;
            const u32 a = R<u32>(e), b = R<u32>(e + 4);
            if (exists != 0) {
                if (last_exists == 0 || R<u32>(e + 8) != truth) {
                    if (truth != 0) {
                        format = b != 0 ? "ConditionResult.%s.%s.True" : "ConditionResult.%s.True";
                        buffer = f.S(b != 0 ? 0x4140 : 0x5150);
                    } else {
                        format = b != 0 ? "ConditionResult.%s.%s.False" : "ConditionResult.%s.False";
                        buffer = f.S(b != 0 ? 0x2130 : 0x3138);
                    }
                }
            } else if (last_exists != 0) {
                format = b != 0 ? "ConditionResult.%s.%s.NotExist" : "ConditionResult.%s.NotExist";
                buffer = f.S(b != 0 ? 0x120 : 0x1128);
            }
            u32 id = 0;
            if (format != nullptr) {
                const char* text_a = reinterpret_cast<const char*>(R<u64>(Global(0x02716230) + 0x20ull * a));
                char* out = reinterpret_cast<char*>(buffer);
                if (b != 0) {
                    std::snprintf(out, 0x1000, format, text_a, reinterpret_cast<const char*>(R<u64>(Global(0x02716230) + 0x20ull * b)));
                } else {
                    std::snprintf(out, 0x1000, format, text_a);
                }
                if (out[0] != 0) {
                    const u32 hash = static_cast<u32>(CallA(0x01e45080, buffer));
                    id = static_cast<u32>(CallA(0x01e45240, buffer, u64{hash}, u64{std::strlen(out)}, u64{0}));
                }
            }
            if (id != 0) {
                NameRef(id);
                NameUnref(id);
                const u64 app = R<u64>(Global(App));
                const u32 owner = R<u32>(R<u64>(x + 0x28) + 0xc);
                NameRef(id);
                NameRef(owner);
                NameRef(a);
                u64 saved = R<u64>(tcb - 0x40);
                const u64 base = R<u64>(Global(Allocators));
                if (saved == 0) {
                    saved = base;
                }
                W<u64>(tcb - 0x40, base);
                const u64 event = CallA(0x024bd918, u64{0x18});
                W<u32>(event + 8, 0);
                W<u64>(event, Global(0x026cfa80));
                NameRef(id);
                W<u32>(event + 0xc, id);
                NameRef(owner);
                W<u32>(event + 0x10, owner);
                NameRef(a);
                W<u32>(event + 0x14, a);
                CallA(0x01d2c2b0, R<u64>(app + 0xd0), event);
                active_events.fetch_add(1, std::memory_order_relaxed);
                if (const u32 refs = R<u32>(event + 8); refs == 0 || refs == 0xdeadc0deu) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(event, 0x8))(event);
                }
                W<u64>(tcb - 0x40, saved);
                if (a != 0) {
                    NameUnref(a);
                }
                if (owner != 0) {
                    NameUnref(owner);
                }
                NameUnref(id);
            }
            const u64 e2 = R<u64>(x + 0x4de8) + 16ll * static_cast<s32>(i);
            W<u32>(e2 + 0xc, exists);
            W<u32>(e2 + 8, truth);
            if (id != 0) {
                NameUnref(id);
            }
        }
        // the guide flag: the guided answer above, or the current guide state (+ 0x4a08 list, key 0x06843fc0, + 0x38 vs 0x06843fc4)
        u32 guide = 0;
        if (const u32 m = R<u32>(x + 0x4a10); m != 0) {
            const u32 key = R<u32>(Global(0x06843fc0));
            for (u32 i = 0; i < m; ++i) {
                const u64 item = R<u64>(R<u64>(x + 0x4a08) + 8ll * static_cast<s32>(i));
                if (R<u32>(item + 0x34) == key) {
                    const u32 state = R<u32>(item + 0x38);
                    if (state != 0) {
                        NameRef(state);
                        guide = state == R<u32>(Global(0x06843fc4)) ? 1u : 0u;
                        NameUnref(state);
                    } else {
                        guide = R<u32>(Global(0x06843fc4)) == 0 ? 1u : 0u;
                    }
                    break;
                }
            }
        }
        if ((guide | R<u32>(f.S(0x48))) != 0) {
            const u64 e = R<u64>(x + 0x28);
            CallA(ReaderLock, e + 0x30);
            u64 found = 0;
            for (u32 i = 0, k = R<u32>(e + 0x60); i < k && found == 0; ++i) {
                const u64 item = R<u64>(R<u64>(e + 0x58) + 8ll * static_cast<s32>(i));
                if (item != 0 && IsA(item, 0x069af820)) {
                    found = item;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(e + 0x30)).fetch_sub(1);
            if (found != 0) {
                W<u8>(found + 0x4c, R<u8>(found + 0x4c) | 1);
            }
            W<u64>(f.S(0x5150), 0);
            WorldReadBegin();
            CallA(0x015b6d30, e, f.S(0x5150));
            WorldReadEnd();
            if (const u64 list = R<u64>(f.S(0x5150)); list != 0) {
                for (u32 i = 0; i < R<u32>(list + 0x40); ++i) {
                    const u64 target = R<u64>(R<u64>(R<u64>(list + 0x38) + 8ll * static_cast<s32>(i)) + 0xa0);
                    const s32 slot = R<s32>(target + 0x468) ^ 1;
                    W<u32>(target + 0x460 + 4ll * slot, 0x3c);
                }
            }
        }
        // the next pose's look target named on the entity's look attachment (class 0x0687d320, + 0x4c)
        if (R<u64>(x + 0x4a20) != 0) {
            CallA(ReaderLock, entity + 0x30);
            u64 look = 0;
            for (u32 i = 0, k = R<u32>(entity + 0x60); i < k && look == 0; ++i) {
                const u64 item = R<u64>(R<u64>(entity + 0x58) + 8ll * static_cast<s32>(i));
                if (item != 0 && IsA(item, 0x0687d320)) {
                    look = item;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(entity + 0x30)).fetch_sub(1);
            const u64 next = R<u64>(x + 0x4a20);
            if (R<u32>(next + 0xb0) != 0 && look != 0) {
                if (const u64 target = R<u64>(R<u64>(next + 0xa8)); target != 0) {
                    const u32 name = R<u32>(target + 0x24);
                    if (R<u32>(look + 0x4c) != name) {
                        NameRef(name);
                        if (const u32 old = R<u32>(look + 0x4c); old != 0) {
                            NameUnref(old);
                            W<u32>(look + 0x4c, 0);
                        }
                        W<u32>(look + 0x4c, name);
                    }
                }
            }
        }
    }
L_2d64:
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(x + 0x94)).store(0);
    W<u64>(tcb - 0x40, R<u64>(f.S(0x50)));
L_2d8b:
    if (entity != 0 && R<u32>(entity + 8) != 0xdeadc0deu) {
        ReleaseRef32(entity);
    }
L_2df3:
    CallEach(R<u64>(x + 0x3a58), R<u32>(x + 0x3a60), 0x18);
    active_runs.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01e4cfe0);
}

// ===== A12f: 0x01cbeb80, the property animation player (one update module of the animation manager; asm in scratchpad pa.asm).
namespace {
std::atomic<u64> prop_runs{0}, prop_written{0}, prop_skipped{0}, prop_no_target{0};
std::array<std::atomic<u64>, 6> prop_modes{};
std::atomic<u64> propv_runs{0}, propv_same{0}, propv_differ{0};
std::atomic<bool> propv_first_taken{false};
std::string propv_first;
/// Same-run check (TLG_VKB_ANIM_VERIFY=prop): the property slot and the target's dirty word as they were before our player wrote them.
thread_local u64 pv_target = 0, pv_slot = 0;
thread_local u8 pv_slot_before[16];
thread_local u32 pv_dirty_before = 0;

/// A clip's key: kind (0 step, 1 linear, 2 cubic), value index, in-tangent index, out-tangent index, time.
struct Key {
    u64 at;
    u16 Kind() const { return R<u16>(at); }
    u16 Value() const { return R<u16>(at + 2); }
    u16 InTangent() const { return R<u16>(at + 4); }
    u16 OutTangent() const { return R<u16>(at + 6); }
    float Time() const { return R<float>(at + 8); }
};
/// Where a time falls in a clip's key list (+ 0x28, + 0x30 keys), starting from the clip's hint (+ 0x48), which it moves on as the engine does.
/// Returns the key before and the one after (the one after can be the end when the search did not move).
std::pair<Key, Key> FindKeys(u64 clip, float t) {
    const u64 keys = R<u64>(clip + 0x28);
    const u32 n = R<u32>(clip + 0x30);
    u32 counter = R<u32>(clip + 0x48);
    u64 start = keys + 12ull * (counter % n);
    if (!(t >= R<float>(start + 8))) {
        counter = 0;
        W<u32>(clip + 0x48, 0);
        start = keys;
    }
    const u64 end = keys + 12ull * n;
    u64 next = start + 12;
    if (next < end) {
        ++counter;
        while (t > R<float>(next + 8)) {
            W<u32>(clip + 0x48, counter);
            next += 12;
            ++counter;
            if (next >= end) {
                break;
            }
        }
        start = next - 12;
    }
    return {Key{start}, Key{next}};
}
/// A sampled clip (no keys): the sample index for a time (rate + 0x40, sample count + 0x58; the length + 0x44 rewritten as the engine does).
u64 SampleIndex(u64 clip, u32 count, float t) {
    const float rate = R<float>(clip + 0x40);
    W<float>(clip + 0x44, static_cast<float>(u64{count}) / rate);
    const float at = rate * t;
    const float last = static_cast<float>(u64{count - 1});
    if (!(at >= 0.0f)) {
        return 0;
    }
    const float clamped = _mm_cvtss_f32(_mm_min_ss(_mm_set_ss(at), _mm_set_ss(last)));
    const float rounded = clamped + R<float>(Global(0x024f1648));
    return static_cast<u64>(static_cast<s64>(static_cast<s32>(_mm_cvttss_si64(_mm_set_ss(rounded)))));
}
/// Which value of a clip a time picks before any blending between keys: the sampled index, the first key's value (t <= 0 or one key) or the last key's
/// (t at or past the length); nullopt when the keys have to be searched.
std::optional<u64> DirectIndex(u64 clip, u32 count, float t) {
    const u32 n = R<u32>(clip + 0x30);
    if (n == 0) {
        return SampleIndex(clip, count, t);
    }
    const u64 keys = R<u64>(clip + 0x28);
    if (!(t > 0.0f) || n == 1) {
        return u64{R<u16>(keys + 2)};
    }
    if (t >= R<float>(clip + 0x44)) {
        return u64{R<u16>(keys + 12ull * (n - 1) + 2)};
    }
    return std::nullopt;
}
/// The cubic (Hermite) weights of the engine between two keys: value before, value after, out-tangent before, in-tangent after.
struct Hermite {
    float h0, h1, h2, h3;
};
Hermite HermiteWeights(float t, Key a, Key b) {
    const float dt = t - a.Time();
    const float inv = 1.0f / (b.Time() - a.Time());
    const float s = dt * inv;
    const float inv2 = inv + inv;
    const float s2 = s * s;
    const float s2s = s2 - s;
    float h1 = dt * inv2;
    h1 = h1 - s2;
    const float h3 = s2s * s;
    h1 = h1 - s2s;
    h1 = h1 * s;
    float h2 = s2s - s;
    h2 = h2 * s;
    h2 = h2 + s;
    return {1.0f - h1, h1, h2, h3};
}
/// One component: (h1 v1 + h2 t0) + (h0 v0 + h3 t1), the engine's order.
float HermiteAt(const Hermite& h, float v0, float v1, float t0, float t1) {
    const float left = h.h1 * v1 + h.h2 * t0;
    const float right = h.h0 * v0 + h.h3 * t1;
    return left + right;
}
float Blend(float to, float from, float weight) {
    float d = to - from;
    d = d * weight;
    return d + from;
}
/// Fast 1/sqrt as the engine writes it: rsqrt and one step ((r r) x - 3) (r -0.5).
float InvSqrtStep(float x) {
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
    float a = r * r;
    const float b = r * R<float>(Global(0x024f1658));
    a = a * x;
    a = a + R<float>(Global(0x024f165c));
    return a * b;
}

/// An object-pointer property (type 0xc): the engine "assigns" the slot its own value when the object is of the property's class (+ 0x18 class id,
/// looked up in the class table 0x069ae948); counted slots take a reference, release the old. A no-op unless the slot changes under it.
void SelfAssignObject(u64 slot, u32 flags, u32 class_id) {
    const u64 current = R<u64>(slot);
    if ((flags & 0x20000) != 0) {
        if (current == 0) {
            W<u64>(slot, 0);
        }
        return;
    }
    std::atomic_ref<u64> word(*reinterpret_cast<u64*>(slot));
    if (current == 0) {
        const u64 old = word.exchange(0);
        if (old != 0 && R<u32>(old + 8) != 0xdeadc0deu) {
            ReleaseRef32(old);
        }
        return;
    }
    u64 cls = 0;
    for (u64 e = R<u64>(R<u64>(Global(0x069ae948)) + 8ull * (class_id & 0x1ff)); e != 0; e = R<u64>(e + 0x10)) {
        if (R<u32>(e) == class_id) {
            cls = R<u64>(e + 8);
            break;
        }
    }
    u64 t = R<u64>(current + 0x18);
    while (t != cls) {
        t = R<u64>(t);
        if (t == cls) {
            break;
        }
        if (t == 0) {
            return;
        }
    }
    const u64 old = word.exchange(current);
    if (old == current) {
        return;
    }
    if (R<u32>(current + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(current + 8)).fetch_add(1);
    }
    if (old != 0 && R<u32>(old + 8) != 0xdeadc0deu) {
        ReleaseRef32(old);
    }
}

/// The values of one clip at a time, under the clip's reader count (+ 0x4c): 2, 3 or 4 floats, or an 8-byte colour.
void ReadVec2(u64 clip, float t, float out[2]) {
    out[0] = out[1] = 0.0f;
    const u32 count = R<u32>(clip + 0x58);
    if (count == 0) {
        return;
    }
    const u64 values = R<u64>(clip + 0x50);
    if (const auto i = DirectIndex(clip, count, t)) {
        out[0] = R<float>(values + 8 * *i);
        out[1] = R<float>(values + 8 * *i + 4);
        return;
    }
    const auto [a, b] = FindKeys(clip, t);
    const u64 va = values + 8ull * a.Value();
    if (a.Kind() == 2) {
        const Hermite h = HermiteWeights(t, a, b);
        const u64 tangents = R<u64>(clip + 0x68), vb = values + 8ull * b.Value();
        const u64 ta = tangents + 8ull * a.OutTangent(), tb = tangents + 8ull * b.InTangent();
        for (int c = 0; c < 2; ++c) {
            out[c] = HermiteAt(h, R<float>(va + 4 * c), R<float>(vb + 4 * c), R<float>(ta + 4 * c), R<float>(tb + 4 * c));
        }
    } else if (a.Kind() == 1) {
        const float u = (t - a.Time()) / (b.Time() - a.Time());
        const float v = 1.0f - u;
        const u64 vb = values + 8ull * b.Value();
        for (int c = 0; c < 2; ++c) {
            out[c] = v * R<float>(va + 4 * c) + u * R<float>(vb + 4 * c);
        }
    } else {
        out[0] = R<float>(va);
        out[1] = R<float>(va + 4);
    }
}
void ReadVec3(u64 clip, float t, float out[3]) {
    out[0] = out[1] = out[2] = 0.0f;
    const u32 count = R<u32>(clip + 0x58);
    if (count == 0) {
        return;
    }
    const u64 values = R<u64>(clip + 0x50);
    if (const auto i = DirectIndex(clip, count, t)) {
        for (int c = 0; c < 3; ++c) {
            out[c] = R<float>(values + 12 * *i + 4 * c);
        }
        return;
    }
    const auto [a, b] = FindKeys(clip, t);
    const u64 va = values + 12ull * a.Value();
    if (a.Kind() == 2) {
        const Hermite h = HermiteWeights(t, a, b);
        const u64 tangents = R<u64>(clip + 0x68), vb = values + 12ull * b.Value();
        const u64 ta = tangents + 12ull * a.OutTangent(), tb = tangents + 12ull * b.InTangent();
        for (int c = 0; c < 3; ++c) {
            out[c] = HermiteAt(h, R<float>(va + 4 * c), R<float>(vb + 4 * c), R<float>(ta + 4 * c), R<float>(tb + 4 * c));
        }
    } else if (a.Kind() == 1) {
        const float u = (t - a.Time()) / (b.Time() - a.Time());
        const float v = 1.0f - u;
        const u64 vb = values + 12ull * b.Value();
        for (int c = 0; c < 3; ++c) {
            out[c] = v * R<float>(va + 4 * c) + u * R<float>(vb + 4 * c);
        }
    } else {
        for (int c = 0; c < 3; ++c) {
            out[c] = R<float>(va + 4 * c);
        }
    }
}
void ReadQuat(u64 clip, float t, u64 out) {
    const u32 count = R<u32>(clip + 0x58);
    if (count == 0) {
        Copy16(out, Global(0x025249d0)); // (0, 0, 0, 1)
        return;
    }
    if (const auto i = DirectIndex(clip, count, t)) {
        Copy16(out, R<u64>(clip + 0x50) + 16 * *i);
        return;
    }
    const auto [a, b] = FindKeys(clip, t);
    // The blend reads both keys (the second for a linear or cubic key), as the engine's own call site passes them.
    // LEGACY(TLG_LEGACY_ENGINE_CALL_ARGS): =1 passes only the first (the callee then reads whatever the fourth register holds).
    if (OldCallArgs()) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float)>(Global(0x01cc0fc0))(out, clip, a.at, t);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, float)>(Global(0x01cc0fc0))(out, clip, a.at, b.at, t);
    }
}
u64 ReadColor(u64 clip, float t) {
    const u32 count = R<u32>(clip + 0x58);
    if (count == 0) {
        return 0x3f800000ff000000ull; // opaque black, intensity 1
    }
    if (const auto i = DirectIndex(clip, count, t)) {
        return R<u64>(R<u64>(clip + 0x50) + 8 * *i);
    }
    const auto [a, b] = FindKeys(clip, t);
    // The colour blend reads both keys, as the engine's own call site passes them. LEGACY(TLG_LEGACY_ENGINE_CALL_ARGS): =1 passes only the first.
    if (OldCallArgs()) {
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x01cc1db0))(clip, a.at, t);
    }
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, float)>(Global(0x01cc1db0))(clip, a.at, b.at, t);
}
void ClipReadBegin(u64 clip) {
    CallA(ReaderLock, clip + 0x4c);
}
void ClipReadEnd(u64 clip) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(clip + 0x4c)).fetch_sub(1);
}
float EvalFloat(u64 clip, float t) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64)>(Global(0x0120ce20))(t, clip);
}
void EvalVec4(u64 clip, float t, u64 out) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x01cc0ca0))(out, clip, t);
}
/// The colour property (type 9: BGRA8 at + 0, intensity at + 4) blended towards 4 floats (r, g, b, a in 0..1 times intensity): the colour part
/// renormalised so its largest length is 1 and the rest goes to the intensity.
void BlendColorFloats(u64 slot, const float o[4], float w) {
    const float k = R<float>(Global(0x024f1668)); // 1/255
    const u32 cur = R<u32>(slot);
    const float scale = k * R<float>(slot + 4);
    const float c2 = scale * static_cast<float>(static_cast<s32>((cur >> 16) & 0xff));
    const float c1 = static_cast<float>(static_cast<s32>((cur >> 8) & 0xff)) * scale;
    const float c0 = static_cast<float>(static_cast<s32>(cur & 0xff)) * scale;
    const float c3 = static_cast<float>(static_cast<s32>(cur >> 24)) * k;
    const float r = Blend(o[0], c2, w), g = Blend(o[1], c1, w), b = Blend(o[2], c0, w), a = Blend(o[3], c3, w);
    float len2 = r * r;
    len2 = g * g + len2;
    len2 = len2 + b * b;
    const float rs = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
    float p = rs * rs;
    float q = rs * R<float>(Global(0x024f1658));
    p = p * len2;
    p = p + R<float>(Global(0x024f165c));
    q = q * len2;
    const float len = len2 == 0.0f ? 0.0f : p * q;
    const float big = _mm_cvtss_f32(_mm_max_ss(_mm_set_ss(len), _mm_set_ss(1.0f)));
    const float f255 = R<float>(Global(0x024f164c)), half = R<float>(Global(0x024f1648));
    const float inv = 1.0f / big;
    const u32 out_a = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(a * f255 + half))) << 24;
    const u32 out_g = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(g * f255 * inv + half))) & 0xff;
    const u32 out_r = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(r * f255 * inv + half))) & 0xff;
    const u32 out_b = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(b * f255 * inv + half))) & 0xff;
    W<u32>(slot, out_a | (out_g << 8) | (out_r << 16) | out_b);
    W<float>(slot + 4, big);
}
/// The colour property blended byte by byte towards a packed colour + intensity (mode 5).
void BlendColorBytes(u64 slot, u32 cur, float cur_intensity, u64 value, float w) {
    const float half = R<float>(Global(0x024f1648)), f255 = R<float>(Global(0x024f164c));
    const u32 v = static_cast<u32>(value);
    float value_intensity;
    const u32 vi = static_cast<u32>(value >> 32);
    std::memcpy(&value_intensity, &vi, 4);
    u64 out = 0;
    for (int byte = 0; byte < 4; ++byte) {
        const float c = static_cast<float>(static_cast<s32>((cur >> (8 * byte)) & 0xff));
        const float to = static_cast<float>(static_cast<s32>((v >> (8 * byte)) & 0xff));
        float d = to - c;
        d = d * w;
        const float sum = (c + half) + d;
        const u32 b = sum < 0.0f || sum != sum ? 0u : (static_cast<u32>(_mm_cvttss_si32(_mm_min_ss(_mm_set_ss(sum), _mm_set_ss(f255)))) & 0xff);
        out |= u64{b} << (8 * byte);
    }
    const float intensity = Blend(value_intensity, cur_intensity, w);
    u32 ib;
    std::memcpy(&ib, &intensity, 4);
    W<u64>(slot, out | (u64{ib} << 32));
}
/// A quaternion property (type 7 with flag 0x20) turned towards the clip's rotation: shortest way; slerp below a cosine of 0.95, else a
/// normalised lerp (identity when it collapses).
void BlendQuat(u64 slot, u64 q_at, float w) {
    float c[4], q[4];
    std::memcpy(c, reinterpret_cast<const void*>(slot), 16);
    std::memcpy(q, reinterpret_cast<const void*>(q_at), 16);
    float dot = q[1] * c[1] + q[0] * c[0];
    dot = dot + (q[2] * c[2] + q[3] * c[3]);
    if (!(dot >= 0.0f)) {
        for (float& v : q) {
            v = -v;
        }
    }
    const float adot = std::fabs(dot);
    float out[4];
    if (!(adot >= R<float>(Global(0x024f1650)))) {
        const float x = adot < -1.0f ? -1.0f : _mm_cvtss_f32(_mm_min_ss(_mm_set_ss(adot), _mm_set_ss(1.0f)));
        const float angle = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(0x024bda68))(x);
        float s = adot * adot;
        s = 1.0f - s;
        const float inv_sin = InvSqrtStep(s);
        const auto sine = reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(0x024bda08)); // _FSin(x, 0, 0)
        const float a = sine(angle * (1.0f - w), 0, 0) * inv_sin;
        const float b = sine(angle * w, 0, 0) * inv_sin;
        for (int i = 0; i < 4; ++i) {
            out[i] = b * q[i] + a * c[i];
        }
    } else {
        float dot2 = q[1] * c[1] + q[0] * c[0];
        dot2 = (q[2] * c[2] + q[3] * c[3]) + dot2;
        if (!(dot2 >= 0.0f)) {
            for (float& v : q) {
                v = -v;
            }
        }
        for (int i = 0; i < 4; ++i) {
            out[i] = Blend(q[i], c[i], w);
        }
        float len2 = out[1] * out[1] + out[0] * out[0];
        len2 = len2 + (out[2] * out[2] + out[3] * out[3]);
        if (len2 > R<float>(Global(0x024f1654))) {
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
            const float b = r * R<float>(Global(0x024f1658));
            float a = r * r;
            a = a * len2;
            a = a + R<float>(Global(0x024f165c));
            a = a * b;
            for (float& v : out) {
                v = a * v;
            }
        } else {
            std::memcpy(out, reinterpret_cast<const void*>(Global(0x025249d0)), 16);
        }
    }
    std::memcpy(reinterpret_cast<void*>(slot), out, 16);
}
} // namespace

void PlayPropertyOurs(float step, u64 m);
/// TLG_VKB_ANIM_VERIFY=prop: ours first, its results kept and its writes undone, then the engine's 0x01cbeb80 on the same input; module, clip hint
/// and length, property slot and dirty word compared bit for bit.
void PlayProperty(float step, u64 m) {
    if (!VerifyOn("prop")) {
        PlayPropertyOurs(step, m);
        return;
    }
    const u64 clip = R<u64>(m + 0x48);
    u8 m_before[0x70], c_before[8] = {};
    std::memcpy(m_before, reinterpret_cast<const void*>(m), sizeof(m_before));
    if (clip != 0) {
        std::memcpy(c_before, reinterpret_cast<const void*>(clip + 0x44), 8);
    }
    pv_target = pv_slot = 0;
    PlayPropertyOurs(step, m);
    const u64 target = pv_target, slot = pv_slot;
    u8 m_ours[0x70], c_ours[8] = {}, s_ours[16] = {};
    u32 d_ours = 0;
    std::memcpy(m_ours, reinterpret_cast<const void*>(m), sizeof(m_ours));
    if (clip != 0) {
        std::memcpy(c_ours, reinterpret_cast<const void*>(clip + 0x44), 8);
        std::memcpy(reinterpret_cast<void*>(clip + 0x44), c_before, 8);
    }
    if (slot != 0) {
        std::memcpy(s_ours, reinterpret_cast<const void*>(slot), 16);
        d_ours = R<u32>(target + 0x20);
        std::memcpy(reinterpret_cast<void*>(slot), pv_slot_before, 16);
        W<u32>(target + 0x20, pv_dirty_before);
    }
    std::memcpy(reinterpret_cast<void*>(m), m_before, sizeof(m_before));
    reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Global(UpdateModule))(step, m);
    bool same = std::memcmp(m_ours, reinterpret_cast<const void*>(m), sizeof(m_ours)) == 0;
    if (clip != 0) {
        same = same && std::memcmp(c_ours, reinterpret_cast<const void*>(clip + 0x44), 8) == 0;
    }
    if (slot != 0) {
        same = same && std::memcmp(s_ours, reinterpret_cast<const void*>(slot), 16) == 0 && d_ours == R<u32>(target + 0x20);
    }
    propv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? propv_same : propv_differ).fetch_add(1, std::memory_order_relaxed);
    if (!same && !propv_first_taken.exchange(true)) {
        std::string d = fmt::format("mode {} slot {:x}: ours", clip != 0 ? R<u32>(clip + 0x24) : 99u, slot);
        for (u8 b : s_ours) {
            d += fmt::format(" {:02x}", b);
        }
        d += " engine";
        for (int i = 0; slot != 0 && i < 16; ++i) {
            d += fmt::format(" {:02x}", R<u8>(slot + i));
        }
        d += fmt::format(" dirty {:x}/{:x}; module same {}", d_ours, slot != 0 ? R<u32>(target + 0x20) : 0u, std::memcmp(m_ours, reinterpret_cast<const void*>(m), sizeof(m_ours)) == 0);
        propv_first = d;
    }
}

void PlayPropertyOurs(float step, u64 m) {
    // A12f (0x01cbeb80): one property animation (module m: clip + 0x48, command + 0x64, flags + 0x60, time + 0x68, weight + 0x5c, member name + 0x58,
    // target + 0x50 or the owner + 0x28). The command (1 play, 2 pause, 3 resume, 4 no loop, 5 stop) sets the flags; a playing clip advances its time,
    // loops or finishes; the clip's value at that time is blended by the weight into the target's property, found by name through the target type's
    // reflection (0x01d893b0: type, flags, dirty bits, offset, class); the dirty bits go to the target (+ 0x20).
    const u64 clip = R<u64>(m + 0x48);
    if (clip == 0) {
        return;
    }
    prop_runs.fetch_add(1, std::memory_order_relaxed);
    const u32 command = R<u32>(m + 0x64);
    u32 flags = R<u32>(m + 0x60);
    switch (command) {
    case 1:
        W<u32>(m + 0x68, 0);
        flags = (flags & ~0x28u) + 8;
        if ((R<u32>(m + 0x60) & 2) != 0) {
            flags = (flags - 8) | 0x18;
        } else {
            flags &= ~0x30u;
        }
        W<u32>(m + 0x60, flags);
        break;
    case 2:
        flags &= ~8u;
        W<u32>(m + 0x60, flags);
        break;
    case 3:
        flags |= 8;
        W<u32>(m + 0x60, flags);
        break;
    case 4:
        flags &= ~0x10u;
        W<u32>(m + 0x60, flags);
        break;
    case 5:
        W<u32>(m + 0x68, 0);
        step = 0.0f;
        flags = (flags & ~0x28u) | 8;
        W<u32>(m + 0x60, flags);
        break;
    default:
        break;
    }
    if ((flags & 0x28) == 8) {
        float time = R<float>(m + 0x68);
        if ((flags & 4) != 0) {
            time = time + step;
            W<float>(m + 0x68, time);
        }
        const float length = R<float>(clip + 0x44);
        float t = 0.0f;
        if (!(R<float>(Global(0x024f1644)) >= length)) {
            t = time;
            if ((flags & 0x10) != 0) {
                t = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bdb68))(time, length);
            }
        }
        if (t >= length) {
            W<u32>(m + 0x60, flags | 0x20);
            W<float>(m + 0x68, length);
        }
        u32 name = R<u32>(m + 0x58);
        NameRef(name);
        u64 target = R<u64>(m + 0x50);
        if (target == 0) {
            const char* text = reinterpret_cast<const char*>(R<u64>(Global(0x02716230) + 0x20ull * name));
            if (std::strchr(text, '.') == nullptr) {
                target = R<u64>(m + 0x28);
            } else {
                // "object.member": the object by name (0x01e1ca70 -> {found, object name, member name}), the member name used from here on
                u32 parts[8] = {};
                CallA(0x01e1ca70, reinterpret_cast<u64>(parts), m, m + 0x58);
                const u32 found = parts[0], object_name = parts[1], member = parts[2];
                if (found != 0) {
                    if (name != member) {
                        NameRef(member);
                        if (name != 0) {
                            NameUnref(name);
                        }
                        name = member;
                    }
                    const u64 object = R<u64>(Global(0x02716230) + 0x20ull * object_name + 0x18);
                    if (object != 0 && ((R<u8>(object + 0x16) & 4) != 0 || (R<u8>(GuestTcb() - 0x38) & 1) == 1)) {
                        target = object;
                    }
                }
                if (member != 0) {
                    NameUnref(member);
                }
                if (object_name != 0) {
                    NameUnref(object_name);
                }
                if (found != 0) {
                    NameUnref(found);
                }
            }
        }
        if (target == 0) {
            prop_no_target.fetch_add(1, std::memory_order_relaxed);
            if (name != 0) {
                NameUnref(name);
            }
        } else if (name != 0) {
            // the reflection record: + 0 type, + 4 flags, + 8 dirty bits, + 0x10 offset, + 0x14 / + 0x18 names (+ 0x18 the class of an object member), + 0x20
            alignas(16) u8 info[0x28] = {};
            const u64 ri = reinterpret_cast<u64>(info);
            u32 name_slot = name;
            const u32 ok = static_cast<u32>(CallA(0x01d893b0, R<u64>(target + 0x18), reinterpret_cast<u64>(&name_slot), ri));
            name = name_slot;
            const u32 mode = R<u32>(clip + 0x24);
            bool dirty = false;
            pv_target = target;
            pv_slot = target + R<u32>(ri + 0x10);
            std::memcpy(pv_slot_before, reinterpret_cast<const void*>(pv_slot), 16);
            pv_dirty_before = R<u32>(target + 0x20);
            if (ok != 0 && mode <= 5) {
                prop_modes[mode].fetch_add(1, std::memory_order_relaxed);
                const u32 type = R<u32>(ri), pflags = R<u32>(ri + 4);
                switch (mode) {
                case 1:
                    TLG_C_PATH("a12f_blend_mode1", "property blend mode 1 type {}", type);
                    break;
                case 2:
                    TLG_C_PATH("a12f_blend_mode2", "property blend mode 2 type {}", type);
                    break;
                case 3:
                    TLG_C_PATH("a12f_blend_mode3", "property blend mode 3 type {}", type);
                    break;
                case 4:
                    TLG_C_PATH("a12f_blend_mode4", "property blend mode 4 type {}", type);
                    break;
                case 5:
                    TLG_C_PATH("a12f_blend_mode5", "property blend mode 5 type {}", type);
                    break;
                default:
                    break;
                }
                const u64 slot = target + R<u32>(ri + 0x10);
                const float w = R<float>(m + 0x5c);
                const auto other = [&] {
                    // any other member type: marked dirty unless it is type 0 with a record of kind 3
                    if (type != 0) {
                        return true;
                    }
                    const u64 p = R<u64>(ri + 0x20);
                    return p == 0 || R<u32>(p + 8) != 3;
                };
                if (mode == 0 && type == 9) {
                    // the colour's intensity follows the float curve (not marked dirty)
                    const float v = EvalFloat(clip, t);
                    const float cur = R<float>(slot + 4);
                    W<float>(slot + 4, Blend(v, cur, w));
                } else if (mode == 3 && type == 9) {
                    alignas(16) float o[4];
                    EvalVec4(clip, t, reinterpret_cast<u64>(o));
                    BlendColorFloats(slot, o, w);
                } else if ((pflags & 1) != 0) {
                } else if ((pflags & 0x10000) != 0) {
                    dirty = true;
                } else if (type == 0xc) {
                    SelfAssignObject(slot, pflags, R<u32>(ri + 0x18));
                    dirty = true;
                } else if (mode == 0) {
                    if (type == 4) {
                        const float cur = R<float>(slot);
                        const float v = EvalFloat(clip, t);
                        W<float>(slot, Blend(v, cur, w));
                        dirty = true;
                    } else {
                        dirty = other();
                    }
                } else if (mode == 1) {
                    if (type == 5) {
                        const float c0 = R<float>(slot), c1 = R<float>(slot + 4);
                        float v[2];
                        ClipReadBegin(clip);
                        ReadVec2(clip, t, v);
                        ClipReadEnd(clip);
                        W<float>(slot, Blend(v[0], c0, w));
                        W<float>(slot + 4, Blend(v[1], c1, w));
                        dirty = true;
                    } else {
                        dirty = other();
                    }
                } else if (mode == 2) {
                    if (type == 6) {
                        const float c0 = R<float>(slot), c1 = R<float>(slot + 4), c2 = R<float>(slot + 8);
                        float v[3];
                        ClipReadBegin(clip);
                        ReadVec3(clip, t, v);
                        ClipReadEnd(clip);
                        W<float>(slot, Blend(v[0], c0, w));
                        W<float>(slot + 4, Blend(v[1], c1, w));
                        W<float>(slot + 8, Blend(v[2], c2, w));
                        dirty = true;
                    } else {
                        dirty = other();
                    }
                } else if (mode == 3) {
                    if (type == 7) {
                        if ((pflags & 0x20) == 0) {
                            alignas(16) float c[4], o[4];
                            std::memcpy(c, reinterpret_cast<const void*>(slot), 16);
                            EvalVec4(clip, t, reinterpret_cast<u64>(o));
                            for (int i = 0; i < 4; ++i) {
                                c[i] = Blend(o[i], c[i], w);
                            }
                            std::memcpy(reinterpret_cast<void*>(slot), c, 16);
                        }
                        dirty = true;
                    } else {
                        dirty = other();
                    }
                } else if (mode == 4) {
                    if (type == 7) {
                        if ((pflags & 0x20) != 0) {
                            alignas(16) u8 q[16];
                            ClipReadBegin(clip);
                            ReadQuat(clip, t, reinterpret_cast<u64>(q));
                            ClipReadEnd(clip);
                            BlendQuat(slot, reinterpret_cast<u64>(q), w);
                        }
                        dirty = true;
                    } else {
                        dirty = other();
                    }
                } else { // mode 5
                    if (type == 9) {
                        const u32 cur = R<u32>(slot);
                        const float cur_intensity = R<float>(slot + 4);
                        ClipReadBegin(clip);
                        const u64 value = ReadColor(clip, t);
                        ClipReadEnd(clip);
                        BlendColorBytes(slot, cur, cur_intensity, value, w);
                        dirty = true;
                    } else {
                        dirty = other();
                    }
                }
            }
            if (dirty) {
                W<u32>(target + 0x20, R<u32>(target + 0x20) | R<u32>(ri + 8));
                prop_written.fetch_add(1, std::memory_order_relaxed);
            } else {
                prop_skipped.fetch_add(1, std::memory_order_relaxed);
            }
            if (const u32 b = R<u32>(ri + 0x18); b != 0) {
                NameUnref(b);
            }
            if (const u32 a = R<u32>(ri + 0x14); a != 0) {
                NameUnref(a);
            }
            if (name != 0) {
                NameUnref(name);
            }
        }
    }
    if (R<u32>(m + 0x64) == 5) {
        W<u32>(m + 0x60, (R<u32>(m + 0x60) & ~0x28u) | 0x20);
    }
    W<u32>(m + 0x64, 0);
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "anim_active_tick") {
        return reinterpret_cast<u64>(&ActiveTick);
    }
    if (n == "anim_post_physics_body") {
        return reinterpret_cast<u64>(&PostPhysicsBody);
    }
    if (n == "anim_idle_tick") {
        return reinterpret_cast<u64>(&IdleCharacterTick);
    }
    if (n == "anim_post_physics") {
        return reinterpret_cast<u64>(&PostPhysicsTick);
    }
    if (n == "anim_sort_verify") {
        return reinterpret_cast<u64>(&SortVerifyBefore);
    }
    if (n == "anim_sort_verify_end") {
        return reinterpret_cast<u64>(&SortVerifyAfter);
    }
    if (n == "anim_tick") {
        return reinterpret_cast<u64>(&AnimationTick);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"tick", {{"ticks", ticks.load()}, {"engine_ticks", engine_ticks.load()}, {"released", released.load()}, {"added", added.load()},
                      {"removed", removed.load()}, {"updated", updated.load()}, {"jobs", jobs.load()}, {"stages", stages.load()}}},
            {"post_physics", {{"ticks", post_ticks.load()}, {"jobs", post_jobs.load()}}},
            {"post_physics_body", {{"runs", body_runs.load()}, {"evaluated", body_evaluated.load()}, {"moved", body_moved.load()}, {"turned", body_turned.load()}}},
            {"active_tick", {{"runs", active_runs.load()}, {"rebuilds", active_rebuilds.load()}, {"evaluated", active_evals.load()}, {"culled", active_culled.load()},
                             {"events", active_events.load()}, {"ms", active_ns.load() / 1000000}, {"lock_ms", active_lock_ns.load() / 1000000}}},
            {"property", {{"runs", prop_runs.load()}, {"written", prop_written.load()}, {"skipped", prop_skipped.load()}, {"no_target", prop_no_target.load()},
                          {"verify", {{"runs", propv_runs.load()}, {"same", propv_same.load()}, {"differ", propv_differ.load()}, {"first", propv_first_taken.load() ? propv_first : std::string{}}}},
                          {"modes", {prop_modes[0].load(), prop_modes[1].load(), prop_modes[2].load(), prop_modes[3].load(), prop_modes[4].load(), prop_modes[5].load()}}}},
            {"idle_tick", {{"ticks", idle_ticks.load()}, {"buffers", idle_buffers.load()}, {"children", idle_children.load()}}},
            {"classes", [] {
                 nlohmann::json out = nlohmann::json::array();
                 std::scoped_lock lock{class_mutex};
                 for (const auto& [k, v] : class_counts) {
                     out.push_back({fmt::format("{:x}", k.first), fmt::format("{:x}", k.second), v});
                 }
                 return out;
             }()},
            {"sort_verify", {{"runs", sortv_runs.load()}, {"same", sortv_same.load()}, {"differ", sortv_differ.load()}, {"first", sort_first_taken.load() ? sort_first : std::string{}}}}};
}

} // namespace Core::NativeAnimation
