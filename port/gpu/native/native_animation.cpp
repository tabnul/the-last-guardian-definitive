// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A12: see native_animation.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <atomic>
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

#include "native/native_animation.h"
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
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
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
            reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Global(UpdateModule))(step, module);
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
            W<u32>(x + 0x4c, (flags & ~0x12u) | 1);
        }
        W<u64>(tcb - 0x40, saved_allocator);
    }
    CallEach(R<u64>(x + 0x3a88), R<u32>(x + 0x3a90), 0x18);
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
