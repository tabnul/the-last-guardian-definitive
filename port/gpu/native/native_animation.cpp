// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A12: see native_animation.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdlib>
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

u64 FindHandler(const char* name) {
    const std::string_view n{name};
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
