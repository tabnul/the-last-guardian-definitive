// SPDX-License-Identifier: GPL-2.0-or-later
// See native_animation.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include "arico/binding/native_guest.h"
#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"
#include "arico/diag/trims.h"

#include <array>
#include <atomic>
#include <optional>
#include <cmath>
#include <chrono>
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

#include "arico/binding/animation.h"
#include "arico/binding/animation_frames.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/job.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/systems/native_animation.h"
#include "arico/systems/native_frame_rates.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_hooks.h"
#include "arico/systems/new_engine/after_physics.h"
#include "arico/systems/new_engine/engine.h"

namespace Core::NativeAnimation {
using namespace Core::Binding;
namespace {

using NativeGuest::AllocatorAt;
using NativeGuest::AllocatorOf;
using NativeGuest::CallA;
using NativeGuest::FreeBlock;
using NativeGuest::Global;
using NativeGuest::GuestTcb;
using NativeGuest::R;
using NativeGuest::ThreadAllocatorPlace;
using NativeGuest::ThreadDestroys;
using NativeGuest::ThreadLoads;
using NativeGuest::Vcall;
using NativeGuest::W;
bool VerifyOn(const char* what) {
    static const std::string modes = std::string(Core::Diag::Text("TLG_VKB_ANIM_VERIFY", ""));
    return modes.find(what) != std::string::npos;
}

std::atomic<u64> sortv_runs{0}, sortv_same{0}, sortv_differ{0};
thread_local std::vector<u64> sort_expected, sort_input;
std::atomic<bool> sort_first_taken{false};
std::string sort_first;
std::atomic<u64> post_ticks{0}, post_jobs{0}, bone_ticks{0}, idle_ticks{0}, idle_buffers{0}, idle_children{0};
std::mutex class_mutex;
std::map<std::pair<u64, u64>, u64> class_counts; // debug census: (slot + 0x48 or + 0x58 target, slot + 0x50 target) per character job
std::atomic<u64> ticks{0}, released{0}, added{0}, removed{0}, updated{0}, jobs{0}, stages{0}, engine_ticks{0};

void Call1(u64 address, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(address))(a);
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
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        Call1(At::DeferredDelete, object);
    }
}

/// The modules' intrusive list: next at + 0x38, + 0x40 the address of the slot that points at the node.
void Unlink(u64 node) {
    const u64 next = R<u64>(node + offsetof(UpdateModuleRecord, link.next)), slot = R<u64>(node + offsetof(UpdateModuleRecord, link.previous_slot));
    if (next != 0) {
        W<u64>(next + offsetof(UpdateModuleRecord, link.previous_slot), slot);
    }
    if (slot != 0) {
        W<u64>(slot, next);
    }
    W<u64>(node + offsetof(UpdateModuleRecord, link.next), 0);
    W<u64>(node + offsetof(UpdateModuleRecord, link.previous_slot), 0);
}
void PushFront(u64 node, u64 head) {
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + offsetof(UpdateModuleRecord, link.previous_slot), node + offsetof(UpdateModuleRecord, link));
    }
    W<u64>(node + offsetof(UpdateModuleRecord, link.next), first);
    W<u64>(node + offsetof(UpdateModuleRecord, link.previous_slot), head);
    W<u64>(head, node);
}

/// An engine pointer array {items, u32 count, u32 capacity, u32 allocator id}: one pointer appended, the engine's growth.
void Append(u64 array, u64 value) {
    const u32 index = R<u32>(array + offsetof(GameArray, count)), wanted = index + 1;
    W<u32>(array + offsetof(GameArray, count), wanted);
    if (wanted > R<u32>(array + offsetof(GameArray, capacity))) {
        u32 step = (wanted >> 1) + 1;
        step = step > 0x7ffff ? 0x80000 : step;
        const u32 grown = step + wanted;
        const u32 capacity = grown > 0x1ffffffe ? 0x1fffffff : grown;
        W<u32>(array + offsetof(GameArray, capacity), capacity);
        u64 items = R<u64>(array);
        if (items == 0) {
            const u64 allocator = AllocatorAt(R<u32>(array + offsetof(GameArray, allocator)));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, u64{capacity} << 3, 8, 1);
        } else {
            const u64 allocator = AllocatorOf(items);
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, items, u64{capacity} << 3, 8);
        }
        W<u64>(array, items);
    }
    W<u64>(R<u64>(array) + 8ull * index, value);
}
/// The element at `index` replaced by the last one (when it is not the last), the count one less.
void SwapRemove(u64 array, u32 index) {
    const u32 count = R<u32>(array + offsetof(GameArray, count));
    if (index < count - 1) {
        W<u64>(R<u64>(array) + 8ull * index, R<u64>(R<u64>(array) + 8ull * (count - 1)));
    }
    W<u32>(array + offsetof(GameArray, count), count - 1);
}

/// One module set of the manager: lists of released (`released_head`), new (`new_head`) and live modules (`live_head`), the live array, the copy of its
/// count, the lock words. The character set's live modules also go into the manager's sorted array (+ 0xb8).
struct ModuleSet {
    u64 new_head, released_head, live_head, live, count_copy, list_lock, set_lock;
    bool characters;
};

void Refresh(u64 manager, const ModuleSet& set) {
    const u64 sorted = manager + offsetof(AnimationManager, sorted_characters);
    SpinLock(set.set_lock);
    // modules released last tick: dropped (the character set first takes them out of the engine's tables)
    for (u64 node = R<u64>(set.released_head); node != 0;) {
        const u64 next = R<u64>(node + offsetof(UpdateModuleRecord, link.next));
        Unlink(node);
        if (R<u32>(node + offsetof(UpdateModuleRecord, references)) == 1) {
            if (set.characters) {
                Call1(At::UnregisterModule, node);
                if (R<u32>(node + offsetof(UpdateModuleRecord, references)) != 0xdeadc0deu) {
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
        const u64 next = R<u64>(node + offsetof(UpdateModuleRecord, link.next));
        Unlink(node);
        if (R<u32>(node + offsetof(UpdateModuleRecord, references)) == 1) {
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
    u32 bound = R<u32>(set.live + offsetof(GameArray, count));
    if (bound != 0) {
        u32 i = 0;
        do {
            const u64 node = R<u64>(R<u64>(set.live) + 8ull * static_cast<s32>(i));
            if (R<u32>(node + offsetof(UpdateModuleRecord, references)) == 1) {
                Unlink(node);
                PushFront(node, set.released_head);
                SwapRemove(set.live, i);
                if (set.characters) {
                    const u32 count = R<u32>(sorted + offsetof(GameArray, count));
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
                    W<u32>(sorted + offsetof(GameArray, count), count - 1); // as the engine: one less even when the module was not found
                }
                removed.fetch_add(1, std::memory_order_relaxed);
                --bound;
                --i;
            }
            ++i;
        } while (i < bound);
        kept = R<u32>(set.live + offsetof(GameArray, count));
    }
    W<u32>(set.count_copy, kept);
    SpinUnlock(set.set_lock);
}

/// The engine's comparator of the character extensions (-1 or 1, never 0): stage (+ 0x54) up, priority (+ 0x58) down, then the object address.
s32 Compare(u64 a, u64 b) {
    s32 d = static_cast<s32>(R<u32>(a + offsetof(CharacterAnimation, stage)) - R<u32>(b + offsetof(CharacterAnimation, stage)));
    if (d == 0) {
        d = static_cast<s32>(R<u32>(b + offsetof(CharacterAnimation, priority)) - R<u32>(a + offsetof(CharacterAnimation, priority)));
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
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::Sort))(items, count, 8, reinterpret_cast<u64>(&CompareItems));
}
void SortCharacters(u64 sorted) {
    SortItems(R<u64>(sorted), R<u32>(sorted + offsetof(GameArray, count)));
}

/// The job group entry of a handle {index, generation}: the job system's table slot when the generation matches.
u64 GroupEntry(u64 handle) {
    if (handle == 0) {
        return 0;
    }
    const u64 table = R<u64>(R<u64>(Global(At::JobSystem)) + offsetof(JobPoolRecord, groups));
    const u64 entry = table + sizeof(JobGroup) * static_cast<s32>(static_cast<u32>(handle));
    return R<u32>(entry + offsetof(JobGroup, generation)) == static_cast<u32>(handle >> 32) ? entry : 0;
}
void AddUse(u64 entry) {
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(entry + offsetof(JobGroup, waiting))).fetch_add(1);
}

/// The engine's job descriptor (NewJob): callback, kind (bits 0xd clear: the job is a child of the running job), the group entry it signals, the sync
/// word it waits on and the mask the worker tests that word with.
struct JobDescriptor {
    u64 callback;
    u32 kind, unused;
    u64 signal, sync;
    u32 mask;
};

/// The engine's job pointer dropped after its start (the job system's free).
void DropJob(u64 job) {
    if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(job + offsetof(JobRecord, references))).fetch_sub(1) != 1) {
        return;
    }
    const u64 job_system = R<u64>(Global(At::JobSystem));
    if ((R<u8>(job_system + offsetof(JobPoolRecord, run_at_once)) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(job_system, offsetof(JobPoolFunctions, submit)))(job_system, job);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(At::RunJob))(job_system, job, 0xffffffffu);
    }
}
/// A job's callback object (+ 0x30): vtable, its group handle (from the job's counter), the extension, the frame step.
void FillJob(u64 job, u64 vtable, u64 ext, u32 step) {
    W<u64>(job + offsetof(JobRecord, group_id), 0);
    W<u64>(job + offsetof(JobRecord, payload_functions), Global(vtable));
    W<u64>(job + offsetof(ObjectJob, object), ext);
    W<u32>(job + offsetof(ObjectJob, step_time), step);
    const u64 counter = R<u64>(job + offsetof(JobRecord, group));
    W<u64>(job + offsetof(JobRecord, group_id), counter != 0 ? (u64{R<u32>(counter + offsetof(JobGroup, generation))} << 32) | R<u32>(counter + offsetof(JobGroup, index)) : 0);
}

void StartCharacterJobs(u64 manager) {
    const u64 sorted = manager + offsetof(AnimationManager, sorted_characters);
    const u32 count = R<u32>(sorted + offsetof(GameArray, count));
    if (count == 0) {
        return;
    }
    const u32 step = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    const u64 job_system = R<u64>(Global(At::JobSystem));
    const u64 first = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(At::NewJobGroup))();
    if (const u64 entry = GroupEntry(first); entry != 0) {
        AddUse(entry);
    }
    const u64* items = reinterpret_cast<const u64*>(R<u64>(sorted));
    u64 previous = 0, current = first;
    u32 stage = 0;
    for (u32 i = 0; i < count; ++i) {
        const u64 ext = items[i];
        const u32 ext_stage = R<u32>(ext + offsetof(CharacterAnimation, stage));
        if (previous == 0 || ext_stage != stage) { // a new stage: its jobs run after the last stage's group
            const u64 group = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(At::NewJobGroup))();
            previous = current;
            current = group;
            stage = ext_stage;
            stages.fetch_add(1, std::memory_order_relaxed);
        }
        if (ticks.load(std::memory_order_relaxed) % 64 == 0) {
            const u64 vt = R<u64>(ext);
            const u64 tick_slot = R<u32>(ext + offsetof(CharacterAnimation, enabled)) != 0 ? R<u64>(vt + offsetof(AnimationFunctions, tick)) : R<u64>(vt + offsetof(AnimationFunctions, tick_disabled));
            std::scoped_lock lock{class_mutex};
            ++class_counts[{Binding::GameAddressOf(tick_slot), Binding::GameAddressOf(R<u64>(vt + offsetof(AnimationFunctions, after_physics)))}];
        }
        JobDescriptor desc{};
        const u32 flags = R<u32>(ext + offsetof(CharacterAnimation, flags));
        desc.callback = Global(At::CharacterJob);
        desc.kind = (flags & 0x20) != 0 ? 0x50 : 0x20;
        desc.signal = GroupEntry(current);
        if (desc.signal != 0) {
            AddUse(desc.signal);
        }
        desc.sync = (flags & 2) != 0 ? ext + offsetof(CharacterAnimation, stopped_lock) : ext + offsetof(CharacterAnimation, camera_lock); // the extension's sync word: the job waits while it is set
        desc.mask = 0xffffffffu;
        const u64 job = reinterpret_cast<u64(PS4_SYSV_ABI*)(JobDescriptor*)>(Global(At::NewJob))(&desc);
        FillJob(job, At::CharacterJobFunctions, ext, step);
        u64 handle = job;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64*)>(Global(At::SubmitJob))(previous, &handle);
        DropJob(job);
        if (desc.signal != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::ReleaseGroup))(job_system, desc.signal);
        }
        jobs.fetch_add(1, std::memory_order_relaxed);
    }
    if (const u64 entry = GroupEntry(first); entry != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::ReleaseGroup))(R<u64>(Global(At::JobSystem)), entry);
    }
}

} // namespace

void PlayProperty(float step, u64 module); // A12f, below

u64 PS4_SYSV_ABI AnimationTick(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 return_address, u64 caller_rsp) {
    if (VerifyOn("sort")) {
        engine_ticks.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 manager = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, animation_manager));
    const u64 mutex = manager + offsetof(AnimationManager, mutex);
    using Mutex = s32(PS4_SYSV_ABI*)(u64);

    reinterpret_cast<Mutex>(Global(At::MutexLock))(mutex);
    W<u32>(manager + offsetof(AnimationManager, refreshing), 1);
    Refresh(manager, ModuleSet{manager + offsetof(AnimationManager, characters), manager + offsetof(AnimationManager, characters.to_drop), manager + offsetof(AnimationManager, characters.kept), manager + offsetof(AnimationManager, characters.entries), manager + offsetof(AnimationManager, characters.entry_count), manager + offsetof(AnimationManager, characters.file_lock), manager + offsetof(AnimationManager, characters.entries.lock), true});
    W<u32>(manager + offsetof(AnimationManager, refreshing), 0);
    reinterpret_cast<Mutex>(Global(At::MutexUnlock))(mutex);

    SortCharacters(manager + offsetof(AnimationManager, sorted_characters));

    const float step = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    reinterpret_cast<Mutex>(Global(At::MutexLock))(mutex);
    W<u32>(manager + offsetof(AnimationManager, refreshing), 1);
    Refresh(manager, ModuleSet{manager + offsetof(AnimationManager, properties), manager + offsetof(AnimationManager, properties.to_drop), manager + offsetof(AnimationManager, properties.kept), manager + offsetof(AnimationManager, properties.entries), manager + offsetof(AnimationManager, properties.entry_count), manager + offsetof(AnimationManager, properties.file_lock), manager + offsetof(AnimationManager, properties.entries.lock), false});
    W<u32>(manager + offsetof(AnimationManager, refreshing), 0);
    reinterpret_cast<Mutex>(Global(At::MutexUnlock))(mutex);

    // the update modules, once each with the frame step
    const u32 modules = R<u32>(manager + offsetof(AnimationManager, properties.entries.count));
    for (u32 i = 0; i < modules; ++i) {
        const u64 module = R<u64>(R<u64>(manager + offsetof(AnimationManager, properties.entries.data)) + 8ull * static_cast<s32>(i));
        if (R<u32>(module + offsetof(UpdateModuleRecord, enabled)) != 0) {
            PlayProperty(step, module); // A12f: the engine's UpdateModule
            updated.fetch_add(1, std::memory_order_relaxed);
        }
    }

    StartCharacterJobs(manager);
    ticks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI PostPhysicsTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A12b: one child job of the running task per active character extension (callback PostPhysicsJob: the extension's post-physics slot + 0x50
    // unless its flag + 0x4c bit 2 is set). The engine leaves the descriptor's mask unwritten: the job has no sync word, so the mask is never read.
    const u64 app = R<u64>(Global(At::App));
    const u64 manager = R<u64>(app + offsetof(GameApp, animation_manager));
    const u32 count = R<u32>(manager + offsetof(AnimationManager, sorted_characters.count));
    const u32 step = R<u32>(app + offsetof(GameApp, scaled_step));
    for (u32 i = 0; i < count; ++i) {
        const u64 ext = R<u64>(R<u64>(manager + offsetof(AnimationManager, sorted_characters.data)) + 8ull * static_cast<s32>(i));
        if (R<u32>(ext + offsetof(CharacterAnimation, enabled)) == 0) {
            continue;
        }
        JobDescriptor desc{};
        desc.callback = Global(At::PostPhysicsJob);
        const u64 job = reinterpret_cast<u64(PS4_SYSV_ABI*)(JobDescriptor*)>(Global(At::NewJob))(&desc);
        FillJob(job, At::PostPhysicsJobFunctions, ext, step);
        DropJob(job);
        post_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    post_ticks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// Is the engine object of the class whose type record is at the global `type` (its type chain from + 0x18)?
bool IsA(u64 object, u64 type) {
    const u64 wanted = R<u64>(Global(type));
    for (u64 t = R<u64>(object + offsetof(CountedObject, class_record)); t != 0; t = R<u64>(t)) {
        if (t == wanted) {
            return true;
        }
    }
    return false;
}

u64 PS4_SYSV_ABI IdleCharacterTick(u64 ext, u64, u64, u64, u64, u64, u64, u64) {
    // A12c (the character extension's slot + 0x58: its animation job when the extension is not active, + 0x30 == 0), under the extension's spin
    // lock + 0x94: the pose buffer + 0x4db0 freed (when it holds entries) and dropped, the child animation objects of the right class (+ 0x68 list) told
    // through their slot + 0x58, then the two engine steps the active tick also ends with (IdleStepA on + 0x46a0, IdleStepB).
    SpinLock(ext + offsetof(CharacterAnimation, lock));
    if (const u64 buffer = R<u64>(ext + offsetof(CharacterAnimation, pose_buffer)); buffer != 0 && R<u32>(ext + offsetof(CharacterAnimation, owns_pose_buffer)) != 0) {
        FreeBlock(buffer);
        idle_buffers.fetch_add(1, std::memory_order_relaxed);
    }
    W<u64>(ext + offsetof(CharacterAnimation, pose_buffer), 0);
    if (const u64 children = R<u64>(ext + offsetof(CharacterAnimation, graph)); children != 0) {
        const u32 count = R<u32>(children + offsetof(AnimationGraph, nodes.count));
        for (u32 i = 0; i < count; ++i) {
            const u64 child = R<u64>(R<u64>(children + offsetof(AnimationGraph, nodes.data)) + 8ull * static_cast<s32>(i));
            if (child != 0 && IsA(child, At::AnimChildClass)) {
                Call1(Binding::GameAddressOf(Vcall(child, offsetof(AnimChildFunctions, idle))), child);
                idle_children.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    Call1(At::IdleStepA, ext + offsetof(CharacterAnimation, area_d));
    Call1(At::IdleStepB, ext);
    SpinUnlock(ext + offsetof(CharacterAnimation, lock));
    idle_ticks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI SortVerifyBefore(GuestHooks::MidContext* c) {
    // the engine's tick before its qsort of the character extensions (r13 = manager): our sort of a copy
    if (!VerifyOn("sort")) {
        return 0;
    }
    const u64 sorted = c->r13 + offsetof(AnimationManager, sorted_characters);
    const u32 count = R<u32>(sorted + offsetof(GameArray, count));
    sort_expected.assign(reinterpret_cast<const u64*>(R<u64>(sorted)), reinterpret_cast<const u64*>(R<u64>(sorted)) + count);
    sort_input = sort_expected;
    SortItems(reinterpret_cast<u64>(sort_expected.data()), count);
    return 0;
}
u64 PS4_SYSV_ABI SortVerifyAfter(GuestHooks::MidContext* c) {
    // after the engine's qsort: its order against ours
    if (!VerifyOn("sort")) {
        return 0;
    }
    const u64 sorted = c->r13 + offsetof(AnimationManager, sorted_characters);
    const u32 count = R<u32>(sorted + offsetof(GameArray, count));
    const bool same = count == sort_expected.size() && (count == 0 || std::memcmp(sort_expected.data(), reinterpret_cast<const void*>(R<u64>(sorted)), 8ull * count) == 0);
    if (!same && !sort_first_taken.exchange(true)) {
        std::string t = "in:";
        for (const u64 v : sort_input) {
            t += " " + std::to_string(v & 0xffffff) + "/" + std::to_string(static_cast<s32>(R<u32>(v + offsetof(CharacterAnimation, stage)))) + "/" + std::to_string(static_cast<s32>(R<u32>(v + offsetof(CharacterAnimation, priority))));
        }
        t += " | engine:";
        for (u32 i = 0; i < count; ++i) {
            const u64 v = R<u64>(R<u64>(sorted) + 8ull * i);
            t += " " + std::to_string(v & 0xffffff) + "/" + std::to_string(static_cast<s32>(R<u32>(v + offsetof(CharacterAnimation, stage)))) + "/" + std::to_string(static_cast<s32>(R<u32>(v + offsetof(CharacterAnimation, priority))));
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

/// The working memory of the engine's own function (records point into each other): At(offset of a PostPhysicsFrame field).
struct Frame {
    alignas(32) u8 bytes[sizeof(PostPhysicsFrame)] = {};
    u64 At(u32 off) {
        return reinterpret_cast<u64>(bytes) + off;
    }
};
void CallEach(u64 list, u32 count, u64 slot) {
    for (u32 i = 0; i < count; ++i) {
        const u64 object = R<u64>(list + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, slot))(object);
    }
}
void Copy16(u64 to, u64 from) {
    std::memcpy(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), 16);
}
/// x86 "equal" of ucomiss: equal or unordered.
bool SameOrNan(float a, float b) {
    return a == b || a != a || b != b;
}

} // namespace

u64 PS4_SYSV_ABI PostPhysicsBody(GuestHooks::MidContext* c) {
    // A12d (an animation extension's post-physics step, slot + 0x50, mid hook at its entry; xmm0 = the step): pre hooks (+ 0x3a70, slot
    // + 0x18); with a step and a pose to evaluate: under the extension's lock (+ 0x94) and its allocator on the thread (TCB - 0x40 = + 0x180), the
    // animation graph evaluated into the pose (record 'XAIT', EvaluateGraph), the pose stage callbacks run (record 'XAAS', list + 0x198), the pending poses
    // freed (+ 0x3a28), the root motion applied to the entity (+ 0x28: position by + 0x160 x the scale, rotation by + 0x170, marked moved + 0x20 bit 0),
    // the next pose taken (+ 0x4dd8 <- + 0x4a20), flags; post hooks (+ 0x3a88, slot + 0x18). Continues at a bare `ret` (ReturnOnly): back to the caller.
    const u64 x = c->rdi;
    float step;
    std::memcpy(&step, c->ymm[0], 4);
    if ((R<u8>(x + offsetof(CharacterAnimation, flags)) & 8) != 0) {
        step = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, real_step));
    }
    const NewEngine::Piece piece{"after physics", x, R<u32>(x + offsetof(CharacterAnimation, stage)), R<u32>(x + offsetof(CharacterAnimation, flags))};
    CallEach(R<u64>(x + offsetof(CharacterAnimation, before_post_physics.data)), R<u32>(x + offsetof(CharacterAnimation, before_post_physics.count)), offsetof(AnimationListenerFunctions, step));
    if (std::fabs(step) >= R<float>(Global(At::PoseMinStep)) && R<u64>(x + offsetof(CharacterAnimation, new_graph)) != 0 && R<u64>(x + offsetof(CharacterAnimation, graph)) != 0 && R<u32>(x + offsetof(CharacterAnimation, enabled)) != 0 &&
        (R<u16>(x + offsetof(CharacterAnimation, flags)) & 0x1001) == 0) {
        const float local_step = step + R<float>(x + offsetof(CharacterAnimation, last_carried_step));
        const u64 tcb = GuestTcb();
        u64 saved_allocator = R<u64>(ThreadAllocatorPlace(tcb));
        if (saved_allocator == 0) {
            saved_allocator = R<u64>(Global(At::Allocators));
            W<u64>(ThreadAllocatorPlace(tcb), saved_allocator);
        }
        W<u64>(ThreadAllocatorPlace(tcb), R<u64>(x + offsetof(CharacterAnimation, allocator)));
        const u64 entity = R<u64>(x + offsetof(CharacterAnimation, node));
        const u64 anim = entity != 0 && IsA(entity, At::AnimEntityClass) ? CallA(At::AnimOf, entity) : 0;
        SpinLock(x + offsetof(CharacterAnimation, lock));
        Frame f;
        if (const u64 stages = R<u64>(x + offsetof(CharacterAnimation, pose_stages)); stages != 0) {
            W<u32>(stages + offsetof(PoseStageList, count), 0);
            // record 'XAIT' (rbp - 0x210): the graph evaluation
            W<u32>(f.At(offsetof(PostPhysicsFrame, stage_place.state)), 0);
            W<u64>(f.At(offsetof(PostPhysicsFrame, stage_place.stages)), R<u64>(x + offsetof(CharacterAnimation, pose_stages)));
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call)), 0x54494158);
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.call.phase)), 3);
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.call.word_a)), 0xffffffffu);
            W<float>(f.At(offsetof(PostPhysicsFrame, tick_call.call.step)), local_step);
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.call.word_b)), 0);
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.call.allocator)), R<u64>(x + offsetof(CharacterAnimation, allocator)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.call.node)), entity);
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.call.word_c)), 0);
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.call.node_index)), 0);
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.call.graph_state)), R<u64>(x + offsetof(CharacterAnimation, graph_state)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.call.handlers)), x + offsetof(CharacterAnimation, post_physics_handlers));
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.call.result)), 0);
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.unset_pair[0])), 0xbf800000u);
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.unset_pair[1])), 0xbf800000u);
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.unset_word)), 0xffffffffu);
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.second_state)), R<u64>(x + offsetof(CharacterAnimation, second_state)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.stages)), f.At(offsetof(PostPhysicsFrame, stage_place.state)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.area_c)), x + offsetof(CharacterAnimation, area_c[0]));
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.old_poses)), x + offsetof(CharacterAnimation, old_poses));
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.area_d)), x + offsetof(CharacterAnimation, area_d[0]));
            W<u64>(f.At(offsetof(PostPhysicsFrame, tick_call.cleared_e)), 0);
            if (entity != 0) {
                Copy16(f.At(offsetof(PostPhysicsFrame, tick_call.position)), entity + offsetof(SceneNode, position));
                Copy16(f.At(offsetof(PostPhysicsFrame, tick_call.rotation)), entity + offsetof(SceneNode, rotation));
            } else {
                Copy16(f.At(offsetof(PostPhysicsFrame, tick_call.position)), Global(At::IdentityQuat));
                Copy16(f.At(offsetof(PostPhysicsFrame, tick_call.rotation)), Global(At::IdentityQuat));
            }
            W<u32>(f.At(offsetof(PostPhysicsFrame, tick_call.flags)), 1);
            CallA(At::EvaluateGraph, f.At(offsetof(PostPhysicsFrame, tick_call)), R<u64>(x + offsetof(CharacterAnimation, graph)));
            W<u32>(x + offsetof(CharacterAnimation, post_physics_evaluations), R<u32>(x + offsetof(CharacterAnimation, post_physics_evaluations)) + 1);
            body_evaluated.fetch_add(1, std::memory_order_relaxed);
            // record 'XAAS' (rbp - 0x890): the pose stages
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call)), 0x53414158);
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.call.phase)), 3);
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.call.word_a)), 0xffffffffu);
            W<float>(f.At(offsetof(PostPhysicsFrame, pose_call.call.step)), local_step);
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.call.word_b)), 0);
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.call.allocator)), R<u64>(x + offsetof(CharacterAnimation, allocator)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.call.word_c)), 0);
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.call.node_index)), 0);
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.call.result)), 0);
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.stages)), R<u64>(x + offsetof(CharacterAnimation, pose_stages)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.pose_buffer)), R<u64>(x + offsetof(CharacterAnimation, pose_buffer)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.poses[0])), R<u64>(x + offsetof(CharacterAnimation, pose)));
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.spares[0])), 0);
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.top_move)), ~0ull); // two stacks of 16-byte entries, top index -1 = empty
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.unset_word)), ~0ull);
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.top_pose)), 0);
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.top_spare)), 0);
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.cleared_a)), 0);
            std::memcpy(reinterpret_cast<void*>(f.At(offsetof(PostPhysicsFrame, pose_call.position))), reinterpret_cast<const void*>(Global(At::RecordConstant)), sizeof(Float4) * 2);
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.area_d)), x + offsetof(CharacterAnimation, area_d[0]));
            W<u32>(f.At(offsetof(PostPhysicsFrame, pose_call.unset_word_b)), 0xffffffffu);
            // the entity's rotation inverse applied to the root motion (+ 0x160)
            W<float>(f.At(offsetof(PostPhysicsFrame, turn_back[0])), -R<float>(entity + offsetof(SceneNode, local_rotation)));
            W<float>(f.At(offsetof(PostPhysicsFrame, turn_back[1])), -R<float>(entity + offsetof(SceneNode, local_rotation[1])));
            W<float>(f.At(offsetof(PostPhysicsFrame, turn_back[2])), -R<float>(entity + offsetof(SceneNode, local_rotation[2])));
            W<u32>(f.At(offsetof(PostPhysicsFrame, turn_back[3])), R<u32>(entity + offsetof(SceneNode, local_rotation[3])));
            CallA(At::RotateVector, f.At(offsetof(PostPhysicsFrame, turned_move)), x + offsetof(CharacterAnimation, root_move), f.At(offsetof(PostPhysicsFrame, turn_back[0])));
            if (const s32 top = R<s32>(f.At(offsetof(PostPhysicsFrame, pose_call.top_move))); top < 15) {
                Copy16(f.At(offsetof(PostPhysicsFrame, pose_call)) + offsetof(PoseStageCall, moves[1][0]) + 16ll * top, f.At(offsetof(PostPhysicsFrame, turned_move)));
                W<s32>(f.At(offsetof(PostPhysicsFrame, pose_call.top_move)), top + 1);
            }
            if (const s32 top = R<s32>(f.At(offsetof(PostPhysicsFrame, pose_call.top_turn))); top <= 14) {
                Copy16(f.At(offsetof(PostPhysicsFrame, pose_call)) + offsetof(PoseStageCall, turns[1][0]) + 16ll * top, x + offsetof(CharacterAnimation, root_turn));
                W<s32>(f.At(offsetof(PostPhysicsFrame, pose_call.top_turn)), top + 1);
            }
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.area_c)), x + offsetof(CharacterAnimation, area_c[0]));
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.call.node)), entity);
            Copy16(f.At(offsetof(PostPhysicsFrame, pose_call.position)), entity + offsetof(SceneNode, position));
            Copy16(f.At(offsetof(PostPhysicsFrame, pose_call.rotation)), entity + offsetof(SceneNode, rotation));
            W<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.cleared_b)), x + offsetof(CharacterAnimation, bone_output));
            const u64 list = R<u64>(f.At(offsetof(PostPhysicsFrame, pose_call.stages)));
            for (u32 i = 0, n = R<u32>(list + offsetof(PoseStageList, count)); i < n; ++i) {
                const u64 entry = list + offsetof(PoseStageList, stages[0].values) + sizeof(PoseStage) * i;
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(entry - (offsetof(PoseStage, values) - offsetof(PoseStage, function))))(f.At(offsetof(PostPhysicsFrame, pose_call)), entry);
            }
        }
        // the pending poses freed
        for (u32 i = 0, n = R<u32>(x + offsetof(CharacterAnimation, old_poses.count)); i < n; ++i) {
            const u64 slot = R<u64>(x + offsetof(CharacterAnimation, old_poses.data)) + 8ull * i;
            CallA(At::DestroyPose, R<u64>(slot));
            if (const u64 pose = R<u64>(slot); pose != 0) {
                FreeBlock(pose);
            }
        }
        W<u32>(x + offsetof(CharacterAnimation, old_poses.count), 0);
        // root motion onto the entity
        if (anim != 0 && R<u64>(x + offsetof(CharacterAnimation, pose)) != 0) {
            CallA(At::ApplyRoot, R<u64>(x + offsetof(CharacterAnimation, pose)), anim + offsetof(Skeleton, bones));
            CallA(At::FinishAnim, anim);
            const float scale = R<float>(anim + offsetof(Skeleton, scale));
            const float ox = R<float>(entity + offsetof(SceneNode, local_position)), oy = R<float>(entity + offsetof(SceneNode, local_position[1])), oz = R<float>(entity + offsetof(SceneNode, local_position[2]));
            float nx = scale * R<float>(x + offsetof(CharacterAnimation, root_move));
            float ny = scale * R<float>(x + offsetof(CharacterAnimation, root_move[1]));
            float nz = scale * R<float>(x + offsetof(CharacterAnimation, root_move[2]));
            nx = nx + ox;
            ny = ny + oy;
            nz = nz + oz;
            if (!(SameOrNan(nx, ox) && SameOrNan(oy, ny) && SameOrNan(oz, nz))) {
                W<float>(entity + offsetof(SceneNode, local_position), nx);
                W<float>(entity + offsetof(SceneNode, local_position[1]), ny);
                W<float>(entity + offsetof(SceneNode, local_position[2]), nz);
                W<u8>(entity + offsetof(SceneNode, dirty_bits), R<u8>(entity + offsetof(SceneNode, dirty_bits)) | 1);
                body_moved.fetch_add(1, std::memory_order_relaxed);
            }
            CallA(At::MulQuat, f.At(offsetof(PostPhysicsFrame, new_rotation)), entity + offsetof(SceneNode, local_rotation), x + offsetof(CharacterAnimation, root_turn));
            float q[4];
            std::memcpy(q, reinterpret_cast<const void*>(f.At(offsetof(PostPhysicsFrame, new_rotation))), 16);
            float len = q[0] * q[0];
            const float yy = q[1] * q[1];
            len = yy + len;
            float zw = q[2] * q[2];
            const float ww = q[3] * q[3];
            zw = zw + ww;
            len = len + zw;
            if (len > R<float>(Global(At::LengthMin))) {
                const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len)));
                const float half = r * R<float>(ItemAt<float>(Global(At::LengthMin), 1));
                float t = r * r;
                t = t * len;
                t = t + R<float>(ItemAt<float>(Global(At::LengthMin), 2));
                const float inv = t * half;
                for (float& v : q) {
                    v = inv * v;
                }
            } else {
                std::memcpy(q, reinterpret_cast<const void*>(Global(At::IdentityQuat)), 16);
            }
            if (!(SameOrNan(q[0], R<float>(entity + offsetof(SceneNode, local_rotation))) && SameOrNan(q[1], R<float>(entity + offsetof(SceneNode, local_rotation[1]))) && SameOrNan(q[2], R<float>(entity + offsetof(SceneNode, local_rotation[2]))) &&
                  SameOrNan(q[3], R<float>(entity + offsetof(SceneNode, local_rotation[3]))))) {
                std::memcpy(reinterpret_cast<void*>(entity + offsetof(SceneNode, local_rotation)), q, 16);
                W<u8>(entity + offsetof(SceneNode, dirty_bits), R<u8>(entity + offsetof(SceneNode, dirty_bits)) | 1);
                body_turned.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // attachments: a matching attachment (+ 0x58 / + 0x60 under the reader count + 0x30, class AttachmentClass) runs the attach transforms (results
        // unused by the engine past the math call)
        if (R<u32>(x + offsetof(CharacterAnimation, moves_attachment)) != 0) {
            CallA(At::ReaderLock, entity + offsetof(SceneNode, component_lock));
            u64 found = 0;
            for (u32 i = 0, n = R<u32>(entity + offsetof(SceneNode, components.count)); i < n && found == 0; ++i) {
                const u64 item = R<u64>(R<u64>(entity + offsetof(SceneNode, components.data)) + 8ull * static_cast<s32>(i));
                if (item != 0 && IsA(item, At::AttachmentClass)) {
                    found = item;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(entity + offsetof(SceneNode, component_lock))).fetch_sub(1);
            if (anim != 0 && found != 0 && R<u32>(R<u64>(x + offsetof(CharacterAnimation, rig)) + offsetof(AnimationRig, bones.count)) != 0) {
                for (u32 i = 0; i < R<u32>(R<u64>(x + offsetof(CharacterAnimation, rig)) + offsetof(AnimationRig, bones.count)); ++i) {
                    if (i >= 4 && R<u32>(x + offsetof(CharacterAnimation, four_bones_only)) == 1) {
                        break;
                    }
                    const u64 bone = R<u64>(R<u64>(x + offsetof(CharacterAnimation, rig)) + offsetof(AnimationRig, bones.data)) + sizeof(RigBone) * static_cast<s32>(i);
                    if (R<u32>(bone + offsetof(RigBone, name)) != 0) {
                        CallA(At::MulQuat, f.At(offsetof(PostPhysicsFrame, bone_turn)), entity + offsetof(SceneNode, local_rotation), bone + offsetof(RigBone, rotation));
                    }
                }
            }
        }
        // the next pose: + 0x4dd8 <- + 0x4a20 (counted references)
        const u64 next = R<u64>(x + offsetof(CharacterAnimation, pose_clip));
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(x + offsetof(CharacterAnimation, watched_clip))).exchange(next);
        if (next != old) {
            if (next != 0 && R<u32>(next + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(next + offsetof(CountedObject, references))).fetch_add(1);
            }
            if (old != 0 && R<u32>(old + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                ReleaseRef32(old);
            }
        }
        SpinUnlock(x + offsetof(CharacterAnimation, lock));
        u32 flags = R<u32>(x + offsetof(CharacterAnimation, flags));
        if (static_cast<s8>(flags) < 0 && R<u32>(x + offsetof(CharacterAnimation, graph_result)) == 2 && R<u64>(x + offsetof(CharacterAnimation, node)) != 0) {
            CallA(At::DetachEntity, R<u64>(x + offsetof(CharacterAnimation, node)));
            flags = R<u32>(x + offsetof(CharacterAnimation, flags));
        }
        if ((flags & 0x10) != 0) {
            W<u32>(x + offsetof(CharacterAnimation, flags), (flags & ~0x10u) | 1); // and 0xffffffee, or 1 (015a3ce8); bit 1 (on the query lock list) stays
        }
        W<u64>(ThreadAllocatorPlace(tcb), saved_allocator);
    }
    if (const u64 skins = R<u64>(x + offsetof(CharacterAnimation, after_post_physics.data)); !NewEngine::AfterPhysics::Skins(skins, R<u32>(x + offsetof(CharacterAnimation, after_post_physics.count)))) {
        CallEach(skins, R<u32>(x + offsetof(CharacterAnimation, after_post_physics.count)), offsetof(AnimationListenerFunctions, step));
    }
    body_runs.fetch_add(1, std::memory_order_relaxed);
    return Global(At::ReturnOnly); // a bare `ret`: back to the caller
}

// ===== A12e: the active character tick. The labels L_xxxx keep the order of the engine's own code.
namespace {
std::atomic<u64> active_runs{0}, active_rebuilds{0}, active_evals{0}, active_culled{0}, active_events{0}, active_ns{0}, active_lock_ns{0};

/// The engine's 0x6180-byte frame below its 32-aligned rsp: S(off) = rsp + off.
struct BigFrame {
    alignas(32) u8 bytes[sizeof(AnimationTickFrame)] = {};
    u64 S(u32 off) {
        return reinterpret_cast<u64>(bytes) + off;
    }
};
/// One more reference to a name-table entry (NameTable + 0x20 x id: count + 0x10).
void NameRef(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_add(1);
}
/// One reference dropped; the last frees the name (NameFree).
void NameUnref(u32 id) {
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_sub(1) == 1) {
        CallA(At::NameFree, u64{id});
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
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (CallA(At::ThreadSelf) != R<u64>(world + offsetof(World, writer_thread))) {
        CallA(At::ReaderLock, world + offsetof(World, readers));
    }
}
void WorldReadEnd() {
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (CallA(At::ThreadSelf) != R<u64>(world + offsetof(World, writer_thread))) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(World, readers))).fetch_sub(1);
    }
}
/// A counted pointer slot set to `value` (exchange), the new one referenced, the old one released.
void SetCounted(u64 slot, u64 value) {
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(value);
    if (value == old) {
        return;
    }
    if (value != 0 && R<u32>(value + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(value + offsetof(CountedObject, references))).fetch_add(1);
    }
    if (old != 0 && R<u32>(old + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        ReleaseRef32(old);
    }
}
} // namespace

u64 PS4_SYSV_ABI UpdateBonesTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // the list, what is left of it, and the helpers that began and ended (from -1, this thread counts as one): the job (UpdateBonesJob) reads all four
    const u64 app = R<u64>(Global(At::App));
    const u64 list = R<u64>(app + offsetof(GameApp, animation_manager)) + offsetof(AnimationManager, sorted_characters);
    WorldReadBegin();
    alignas(4) s32 left = R<s32>(list + offsetof(GameArray, count)), ended = -1, began = -1;
    std::atomic_ref<s32> left_ref(left), ended_ref(ended), began_ref(began);
    constexpr s32 Helpers = 3;
    for (s32 i = 0; i < Helpers; ++i) {
        NativeGuest::Job(Global(At::UpdateBonesJob), 0, At::UpdateBonesJobFunctions, [&](u64 job) {
            W<u64>(job + offsetof(JobRecord, payload), list);
            W<u64>(job + offsetof(JobRecord, payload[1]), reinterpret_cast<u64>(&left));
            W<u64>(job + offsetof(JobRecord, payload[2]), reinterpret_cast<u64>(&ended));
            W<u64>(job + offsetof(JobRecord, payload[3]), reinterpret_cast<u64>(&began));
        });
    }
    began_ref.fetch_add(1);
    const float step = R<float>(app + offsetof(GameApp, scaled_step));
    for (s32 i; (i = left_ref.fetch_sub(1)) > 0;) {
        const u64 ext = R<u64>(R<u64>(list + offsetof(GameArray, data)) + 8ull * static_cast<u32>(i - 1));
        if (ext != 0 && R<u32>(ext + offsetof(CharacterAnimation, enabled)) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(ext, offsetof(CharacterAnimationFunctions, update_bones)))(ext, step);
        }
    }
    ended_ref.fetch_add(1);
    const auto wait = [](auto done) {
        for (u32 tries = 0; !done();) {
            NativeGuest::Backoff(tries);
        }
    };
    // Nothing is left: a helper that begins from here on touches no character. The game keeps the lock for those as well, and that can stop it for good: every other worker waits for the
    // class lock, its holder waits for the readers of the world, and the helpers still lie in the queue. Task:WorldVolumes lets go of the lock here, and so does this
    wait([&] { return ended_ref.load() == began_ref.load(); });
    WorldReadEnd();
    wait([&] { return ended_ref.load() == Helpers; }); // (they read what lies on this stack)
    bone_ticks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// A12e (the character animation extension's active tick, mid hook at its entry; xmm0 = the step). It shares its address with the K2
/// hook K2_TaskObject (the lock-list fix): hooks on one address chain, the later installed runs first, and this one returns past the function, so
/// its hooks.json entry must stay BEFORE K2_TaskObject (K2 runs first, returns 0, then this).
u64 PS4_SYSV_ABI ActiveTick(GuestHooks::MidContext* c) {
    const u64 x = c->rdi;
    const NewEngine::Piece piece{"animation", x, R<u32>(x + offsetof(CharacterAnimation, stage)), R<u32>(x + offsetof(CharacterAnimation, flags))};
    const auto t0 = std::chrono::steady_clock::now();
    struct Timer {
        std::chrono::steady_clock::time_point t;
        ~Timer() { active_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count(), std::memory_order_relaxed); }
    } timer{t0};
    float step;
    std::memcpy(&step, c->ymm[0], 4);
    if ((R<u8>(x + offsetof(CharacterAnimation, flags)) & 8) != 0) {
        step = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, real_step));
    }
    CallEach(R<u64>(x + offsetof(CharacterAnimation, before_tick.data)), R<u32>(x + offsetof(CharacterAnimation, before_tick.count)), offsetof(AnimationListenerFunctions, step));
    BigFrame f;
    const u64 tcb = GuestTcb();
    u64 entity = 0, saved_allocator = 0, rebuilt_block = 0, rebuilt_made = 0;
    u32 guided_result = 0; // the engine's eax into the next part
    if (!(std::fabs(step) >= R<float>(Global(At::Number1EMinus05_10))) || R<u64>(x + offsetof(CharacterAnimation, new_graph)) == 0 || R<u32>(x + offsetof(CharacterAnimation, enabled)) == 0 || (R<u32>(x + offsetof(CharacterAnimation, flags)) & 1) != 0) {
        goto call_after_tick;
    }
    entity = R<u64>(x + offsetof(CharacterAnimation, node));
    {
        // the tick holds a reference on the entity
        if (entity != 0 && R<u32>(entity + offsetof(SceneNode, references)) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(entity + offsetof(SceneNode, references))).fetch_add(1);
        }
        // distance cull flag (+ 0x4c bit 12): set when the camera is farther than + 0x4e10 + K170, cleared when closer than + 0x4e10
        const float limit = R<float>(x + offsetof(CharacterAnimation, cull_distance));
        u32 flags = R<u32>(x + offsetof(CharacterAnimation, flags));
        const bool check = (entity != 0 && 0.0f < limit) || (flags & 0x1000) != 0;
        if (check) {
            const u64 camera = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) + offsetof(World, active_camera));
            float dx = R<float>(camera + offsetof(SceneNode, position)) - R<float>(entity + offsetof(SceneNode, position));
            float dy = R<float>(camera + offsetof(SceneNode, position[1])) - R<float>(entity + offsetof(SceneNode, position[1]));
            float dz = R<float>(camera + offsetof(SceneNode, position[2])) - R<float>(entity + offsetof(SceneNode, position[2]));
            dx = dx * dx;
            dy = dy * dy;
            float s = dy + dx;
            dz = dz * dz;
            s = s + dz;
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
            float a = r * r;
            float r2 = r * R<float>(Global(At::NumberMinus0_5_9));
            a = a * s;
            a = a + R<float>(Global(At::NumberMinus3_9));
            r2 = r2 * s;
            a = a * r2;
            const float distance = s == 0.0f ? 0.0f : a;
            if ((flags & 0x1000) == 0) {
                const float far_limit = limit + R<float>(Global(At::Number1_9));
                if (distance > far_limit) {
                    W<u32>(x + offsetof(CharacterAnimation, flags), flags | 0x1000);
                }
            } else {
                if (!(limit < 0.0f || limit != limit) && distance >= limit) {
                    active_culled.fetch_add(1, std::memory_order_relaxed);
                    TLG_C_PATH_EXPECTED("a12e_distance_cull", "character {:#x} culled at distance {}", x, distance);
                    goto release_entity;
                }
                W<u32>(x + offsetof(CharacterAnimation, flags), flags & ~0x1000u);
            }
        }
        const u32 carried = R<u32>(x + offsetof(CharacterAnimation, carried_step));
        W<u32>(x + offsetof(CharacterAnimation, last_carried_step), carried);
        W<u32>(x + offsetof(CharacterAnimation, carried_step), 0);
        W<u32>(f.S(offsetof(AnimationTickFrame, carried_step)), carried);
        WorldReadBegin();
        CallA(At::SyncNodeTransform, entity);
        WorldReadEnd();
        saved_allocator = R<u64>(ThreadAllocatorPlace(tcb));
        if (saved_allocator == 0) {
            saved_allocator = R<u64>(Global(At::Allocators));
            W<u64>(ThreadAllocatorPlace(tcb), saved_allocator);
        }
        W<u64>(f.S(offsetof(AnimationTickFrame, saved_allocator)), saved_allocator);
        W<u64>(ThreadAllocatorPlace(tcb), R<u64>(x + offsetof(CharacterAnimation, allocator)));
        // the rig's named channels re-bound when their count changed (+ 0x4ab8 vs rig + 0x30): names + 0x4ab0 / + 0x4ac8 / + 0x4ae0
        const u64 rig = R<u64>(x + offsetof(CharacterAnimation, rig));
        W<u64>(f.S(offsetof(AnimationTickFrame, rig)), rig);
        if (rig != 0) {
            const u32 n = R<u32>(x + offsetof(CharacterAnimation, rig_names[0].count));
            W<u32>(f.S(offsetof(AnimationTickFrame, name_count)), n);
            if (R<u32>(rig + offsetof(AnimationRig, channel_count)) != n && n == R<u32>(x + offsetof(CharacterAnimation, rig_names[1].count)) && n != 0 && R<u32>(x + offsetof(CharacterAnimation, rig_names[1].count)) != 0) {
                CallA(At::RigBegin, rig);
                for (u32 i = 0; i < n; ++i) {
                    const u32 a = R<u32>(R<u64>(x + offsetof(CharacterAnimation, rig_names[0].data)) + 4ull * static_cast<s32>(i));
                    NameRef(a);
                    const u32 b = R<u32>(R<u64>(x + offsetof(CharacterAnimation, rig_names[1].data)) + 4ull * static_cast<s32>(i));
                    NameRef(b);
                    W<u32>(f.S(offsetof(AnimationTickFrame, high_room.name)), b);
                    const u32 cc = R<u32>(R<u64>(x + offsetof(CharacterAnimation, rig_names[2].data)) + 4ull * static_cast<s32>(i));
                    NameRef(cc);
                    W<u32>(f.S(offsetof(AnimationTickFrame, middle_room.name)), cc);
                    CallA(At::RigStep, rig, u64{a}, f.S(offsetof(AnimationTickFrame, high_room.name)), f.S(offsetof(AnimationTickFrame, middle_room.name)));
                    if (cc != 0) {
                        NameUnref(cc);
                        W<u32>(f.S(offsetof(AnimationTickFrame, middle_room.name)), 0);
                    }
                    if (b != 0) {
                        NameUnref(b);
                        W<u32>(f.S(offsetof(AnimationTickFrame, high_room.name)), 0);
                    }
                    if (a != 0) {
                        NameUnref(a);
                    }
                }
                if (const u64 e2 = R<u64>(x + offsetof(CharacterAnimation, node)); e2 != 0 && IsA(e2, At::AnimEntityClass)) {
                    if (const u64 anim = CallA(At::AnimOf, e2); anim != 0) {
                        CallA(At::RigFinish, rig, anim);
                    }
                }
            }
        }
    }
    {
        const auto l0 = std::chrono::steady_clock::now();
        SpinLock(x + offsetof(CharacterAnimation, lock));
        active_lock_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - l0).count(), std::memory_order_relaxed);
    }
    CallA(At::ResetAnimationArea, x + offsetof(CharacterAnimation, area_d[0]));
    W<u64>(f.S(offsetof(AnimationTickFrame, area_d)), x + offsetof(CharacterAnimation, area_d[0]));
    {
        // a graph change (+ 0x60 new, + 0x68 current): the old graph's exit record 'XAER' to its node's exit handler (+ 0xda0 table), state freed
        const u64 graph = R<u64>(x + offsetof(CharacterAnimation, new_graph)), current = R<u64>(x + offsetof(CharacterAnimation, graph));
        if (current == graph) {
            goto graph_in_place;
        }
        if (current != 0) {
            const u64 rec = f.S(offsetof(AnimationTickFrame, high_room.change_call));
            W<u32>(rec, 0x52454158);
            W<u32>(rec + offsetof(GraphChangeCall, call.phase), 0);
            W<u32>(rec + offsetof(GraphChangeCall, call.word_a), 0xffffffffu);
            W<u32>(rec + offsetof(GraphChangeCall, call.step), 0);
            W<u64>(rec + offsetof(GraphChangeCall, call.word_b), 0);
            W<u64>(rec + offsetof(GraphChangeCall, call.allocator), R<u64>(x + offsetof(CharacterAnimation, allocator)));
            std::memset(reinterpret_cast<void*>(rec + offsetof(GraphChangeCall, call.node)), 0, 16);
            W<u32>(rec + offsetof(GraphChangeCall, call.node_index), 0);
            const u64 table = R<u64>(x + offsetof(CharacterAnimation, graph_state));
            W<u64>(rec + offsetof(GraphChangeCall, call.graph_state), table);
            W<u64>(rec + offsetof(GraphChangeCall, call.handlers), x + offsetof(CharacterAnimation, change_handlers));
            W<u32>(rec + offsetof(GraphChangeCall, call.result), 0);
            W<u64>(rec + offsetof(GraphChangeCall, helpers), x + offsetof(CharacterAnimation, change_helpers));
            for (u32 i = 0, n = R<u32>(table + offsetof(GraphState, node_count)); i < n; ++i) {
                if (R<u64>(R<u64>(table + offsetof(GraphState, nodes)) + 8ull * i) == current) {
                    W<u32>(rec + offsetof(GraphChangeCall, call.node_index), i);
                    break;
                }
            }
            if (const u64 node = R<u64>(current + offsetof(AnimationGraph, node)); node != 0) {
                if (const s32 kind = R<s32>(node + offsetof(GraphNode, kind)); kind != 0) {
                    if (const u64 handler = R<u64>(x + offsetof(CharacterAnimation, change_handlers) + 8ll * kind); handler != 0) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(handler)(rec, node);
                    }
                }
            }
            FreeIfAny(R<u64>(x + offsetof(CharacterAnimation, graph_state)));
            if (const u64 state = R<u64>(x + offsetof(CharacterAnimation, second_state)); state != 0) {
                CallA(At::ResetGraphState, state);
                FreeIfAny(state);
            }
            W<u64>(x + offsetof(CharacterAnimation, graph_state), 0);
            W<u64>(x + offsetof(CharacterAnimation, second_state), 0);
        }
        // no graph: the pose copied from the entity's animation (same bone count) or a rig entity's bones
        if (R<u64>(x + offsetof(CharacterAnimation, new_graph)) == 0) {
            const u64 pose = R<u64>(x + offsetof(CharacterAnimation, pose)), e = R<u64>(x + offsetof(CharacterAnimation, node));
            if (pose != 0 && e != 0) {
                if (IsA(e, At::AnimEntityClass)) {
                    if (const u64 anim = CallA(At::AnimOf, e); anim != 0) {
                        const u64 src = R<u64>(anim + offsetof(Skeleton, pose)), dst = R<u64>(x + offsetof(CharacterAnimation, pose));
                        const s32 n = R<s32>(src);
                        if (static_cast<u32>(n) == R<u32>(dst)) {
                            const s32 last = n - 1 < 0 ? 0 : n - 1;
                            std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), static_cast<u32>(last) * u32{sizeof(Matrix4)} + u32{sizeof(Pose)});
                        }
                    }
                } else if (IsA(e, At::RigEntityClass)) {
                    const u32 n = R<u32>(pose);
                    if (n - 1 < R<u32>(e + offsetof(SceneNode, children.count))) {
                        u64 out = pose + offsetof(Pose, bones[0].scale);
                        for (u32 i = 0; i != n; ++i) {
                            const u64 bone = R<u64>(R<u64>(e + offsetof(SceneNode, children.data)) + 8ull * static_cast<s32>(i));
                            Copy16(out - (offsetof(PoseBone, scale) - offsetof(PoseBone, position)), bone + offsetof(SceneNode, local_position));
                            Copy16(out - (offsetof(PoseBone, scale) - offsetof(PoseBone, rotation)), bone + offsetof(SceneNode, local_rotation));
                            Copy16(out, bone + offsetof(SceneNode, local_scale));
                            W<u32>(out + (offsetof(PoseBone, state) - offsetof(PoseBone, scale)), 0);
                            W<u32>(out + (offsetof(PoseBone, name) - offsetof(PoseBone, scale)), R<u32>(bone + offsetof(SceneNode, part_name)));
                            out += sizeof(PoseBone);
                        }
                    }
                }
            }
        }
        FreeIfAny(R<u64>(x + offsetof(CharacterAnimation, pose_stages)));
        W<u64>(x + offsetof(CharacterAnimation, pose_stages), 0);
        SetCounted(x + offsetof(CharacterAnimation, graph), R<u64>(x + offsetof(CharacterAnimation, new_graph)));
    }
graph_in_place:
    if (R<u64>(x + offsetof(CharacterAnimation, graph)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(x, offsetof(CharacterAnimationFunctions, graph_set)))(x);
    }
    if (R<u64>(x + offsetof(CharacterAnimation, allocator)) == 0) {
        SetCounted(x + offsetof(CharacterAnimation, graph), 0);
        goto unlock;
    }
    if (const u64 e = R<u64>(x + offsetof(CharacterAnimation, node)); e != 0 && IsA(e, At::AnimEntityClass)) {
        if (const u64 anim = CallA(At::AnimOf, e); anim != 0 && R<u32>(anim + offsetof(Skeleton, bones.count)) != R<u32>(x + offsetof(CharacterAnimation, bone_count))) {
            CallA(At::ResetBoneOutput, x + offsetof(CharacterAnimation, bone_output));
            CallA(At::FillBoneOutput, x + offsetof(CharacterAnimation, bone_output), R<u64>(x + offsetof(CharacterAnimation, allocator)), anim, u64{0}, u64{0}, u64{1});
        }
    }
    if (R<u64>(x + offsetof(CharacterAnimation, graph)) == 0) {
        goto report_conditions;
    }
    // ---- continues (next section)
    {
        // the graph's state needs a rebuild when it has none (+ 0x188), its version changed (+ 0x90), or a watcher (+ 0x70 list,
        // GraphItemAsks per item with the entity) asks for it
        const u64 current = R<u64>(x + offsetof(CharacterAnimation, graph));
        const u64 table = R<u64>(x + offsetof(CharacterAnimation, graph_state));
        bool rebuild = table == 0;
        u32 changed = table != 0 && R<u32>(table) != R<u32>(current + offsetof(AnimationGraph, version)) ? 1u : 0u;
        W<u64>(f.S(offsetof(AnimationTickFrame, current_graph)), current);
        const float carried = R<float>(f.S(offsetof(AnimationTickFrame, carried_step)));
        u32 asked = 0;
        if (const u32 n = R<u32>(x + offsetof(CharacterAnimation, watchers.count)); n != 0) {
            for (u64 p = R<u64>(x + offsetof(CharacterAnimation, watchers.data)), end = p + 8ull * n; p != end;) {
                const u64 item = R<u64>(p);
                if (item != 0 && R<u32>(item + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(item + offsetof(CountedObject, references))).fetch_add(1);
                }
                const u32 r = static_cast<u32>(CallA(At::GraphItemAsks, item, entity));
                if (r != 0) {
                    asked = 1;
                }
                if (item != 0 && R<u32>(item + offsetof(CountedObject, references)) != 0xdeadc0deu) {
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
            goto state_ready;
        }
        active_rebuilds.fetch_add(1, std::memory_order_relaxed);
        // the watcher list emptied
        for (u32 i = 0; i < R<u32>(x + offsetof(CharacterAnimation, watchers.count)); ++i) {
            const u64 slot = R<u64>(x + offsetof(CharacterAnimation, watchers.data)) + 8ull * i;
            if (const u64 item = R<u64>(slot); item != 0) {
                W<u64>(slot, 0);
                if (R<u32>(item + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                    ReleaseRef32(item);
                }
            }
        }
        W<u32>(x + offsetof(CharacterAnimation, watchers.count), 0);
        WorldReadBegin();
        const u64 allocator = R<u64>(x + offsetof(CharacterAnimation, allocator));
        const auto make_record = [&](u64 visitor_a_vtable, u64 visitor_b_vtable, bool first) {
            const u64 rec = f.S(offsetof(AnimationTickFrame, high_room.build_call));
            W<u32>(rec, 0x434f4158); // 'XAOC'
            W<u32>(rec + offsetof(GraphBuildCall, call.phase), 0);
            W<u32>(rec + offsetof(GraphBuildCall, call.word_a), 0xffffffffu);
            W<u32>(rec + offsetof(GraphBuildCall, call.step), 0);
            W<u64>(rec + offsetof(GraphBuildCall, call.word_b), 0);
            W<u64>(rec + offsetof(GraphBuildCall, call.allocator), allocator);
            W<u64>(rec + offsetof(GraphBuildCall, call.node), entity);
            W<u64>(rec + offsetof(GraphBuildCall, call.word_c), 0);
            W<u32>(rec + offsetof(GraphBuildCall, call.node_index), 0);
            W<u64>(rec + offsetof(GraphBuildCall, call.graph_state), 0);
            W<u64>(rec + offsetof(GraphBuildCall, call.handlers), x + offsetof(CharacterAnimation, build_handlers));
            W<u32>(rec + offsetof(GraphBuildCall, call.result), 0);
            W<u64>(rec + offsetof(GraphBuildCall, state_visitor), f.S(offsetof(AnimationTickFrame, middle_room.visitor)));
            W<u64>(rec + offsetof(GraphBuildCall, second_visitor), f.S(offsetof(AnimationTickFrame, low_room.visitor)));
            W<u64>(rec + offsetof(GraphBuildCall, helpers), x + offsetof(CharacterAnimation, build_helpers));
            W<u64>(rec + offsetof(GraphBuildCall, watchers), first ? x + offsetof(CharacterAnimation, watchers) : 0);
            W<u64>(f.S(offsetof(AnimationTickFrame, middle_room.visitor)), Global(visitor_a_vtable));
            W<u64>(f.S(offsetof(AnimationTickFrame, low_room.visitor)), Global(visitor_b_vtable));
        };
        const auto visit = [&] {
            if (const s32 kind = R<s32>(current + offsetof(AnimationGraph, kind)); kind != 0) {
                if (const u64 handler = R<u64>(x + offsetof(CharacterAnimation, build_handlers) + 8ll * kind); handler != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(handler)(f.S(offsetof(AnimationTickFrame, high_room.build_call)), current);
                }
            }
        };
        // pass 1: the visitors count what the graph needs
        make_record(At::GraphCountRecordFunctions, At::GraphCountVisitorFunctions, true);
        W<u64>(f.S(offsetof(AnimationTickFrame, middle_room.visitor.both_counts)), 0);
        W<u64>(f.S(offsetof(AnimationTickFrame, low_room.visitor.both_counts)), 0);
        visit();
        // the state block: header 0x30, then lo x 8, lo x 4, lo bytes (16-aligned), then hi bytes
        const u64 counts = R<u64>(f.S(offsetof(AnimationTickFrame, middle_room.visitor.both_counts)));
        const u32 lo = static_cast<u32>(counts), hi = static_cast<u32>(counts >> 32);
        constexpr u32 head = sizeof(GraphState);
        const u32 at_b = 8 * lo + head, at_c = 4 * lo + 8 * lo + head, at_d = (lo + at_c + 0xf) & ~0xfu, total = hi + at_d;
        u64 block = 0;
        if (total != 0) {
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, total, 0x20, 1);
        }
        std::memset(reinterpret_cast<void*>(block), 0, total);
        W<u32>(block + offsetof(GraphState, bytes), total);
        W<u32>(block + offsetof(GraphState, node_count), R<u32>(f.S(offsetof(AnimationTickFrame, middle_room.visitor.counts[0]))));
        W<u64>(block + offsetof(GraphState, nodes), block + sizeof(GraphState));
        W<u64>(block + offsetof(GraphState, node_words), block + at_b);
        W<u64>(block + offsetof(GraphState, node_bytes), block + at_c);
        W<u64>(block + offsetof(GraphState, node_data), block + at_d);
        const u64 made = CallA(At::MakeGraphState, f.S(offsetof(AnimationTickFrame, low_room.visitor)), allocator);
        W<u64>(f.S(offsetof(AnimationTickFrame, made_state)), made);
        rebuilt_block = block;
        rebuilt_made = made;
        // pass 2: the visitors fill the block
        make_record(At::GraphFillRecordFunctions, At::GraphFillVisitorFunctions, false);
        W<u32>(f.S(offsetof(AnimationTickFrame, middle_room.visitor.counts[0])), 0);
        W<u32>(f.S(offsetof(AnimationTickFrame, low_room.visitor.counts[0])), 0);
        W<u64>(f.S(offsetof(AnimationTickFrame, middle_room.visitor.target)), block);
        W<u64>(f.S(offsetof(AnimationTickFrame, low_room.visitor.target)), made);
        visit();
        WorldReadEnd();
        if (R<u64>(x + offsetof(CharacterAnimation, graph_state)) == 0) {
            goto take_new_state;
        }
        // ---- next section
        // the graph (re)started: an 'XAIT' record with the node dispatch table (high_room of the frame) to GraphHandlerE
        {
            const u64 state = R<u64>(x + offsetof(CharacterAnimation, second_state)), table = R<u64>(x + offsetof(CharacterAnimation, graph_state));
            const u64 hook = (R<u32>(x + offsetof(CharacterAnimation, watched_count)) != 0 || R<u32>(x + offsetof(CharacterAnimation, conditions.count)) != 0) ? Global(At::ConditionCallback) : 0;
            const u64 dispatch = f.S(offsetof(AnimationTickFrame, high_room.node_handlers));
            std::memset(reinterpret_cast<void*>(dispatch), 0, sizeof(AnimationTickFrame::high_room.node_handlers));
            // node kind -> handler, as the engine lays it out
            constexpr std::pair<u32, u64> handlers[] = {
                {0x01, At::GraphHandlerA}, {0x02, At::GraphHandlerB}, {0x05, At::GraphHandlerC}, {0x06, At::GraphHandlerD}, {0x20, At::GraphHandlerE}, {0x22, At::GraphHandlerF},
                {0x23, At::GraphHandlerG}, {0x24, At::GraphHandlerH}, {0x25, At::GraphHandlerI}, {0x26, At::GraphHandlerJ}, {0x27, At::GraphHandlerK}, {0x28, At::GraphHandlerL},
                {0x41, At::GraphHandlerM}, {0x42, At::GraphHandlerJ}, {0x43, At::GraphHandlerK}, {0x44, At::GraphHandlerL}, {0x45, At::GraphHandlerJ}, {0x46, At::GraphHandlerN},
                {0x47, At::GraphHandlerO}, {0x48, At::GraphHandlerP}, {0x49, At::GraphHandlerQ}, {0x4b, At::GraphHandlerR}, {0x4c, At::GraphHandlerS}, {0x4d, At::GraphHandlerT},
                {0x4e, At::GraphHandlerU}, {0x4f, At::GraphHandlerV}, {0x50, At::GraphHandlerW}, {0x51, At::GraphHandlerX}, {0x52, At::GraphHandlerY}, {0x53, At::GraphHandlerZ},
                {0x54, At::GraphHandlerAa}, {0x55, At::GraphHandlerAb}, {0x56, At::GraphHandlerAc}, {0x57, At::GraphHandlerAd}, {0x58, At::GraphHandlerAe},
            };
            for (const auto& [kind, fn] : handlers) {
                W<u64>(ItemAt<u64>(dispatch, kind), Global(fn));
            }
            const u64 rec = f.S(offsetof(AnimationTickFrame, middle_room.start_call));
            W<u32>(rec, 0x54494158); // 'XAIT'
            W<u32>(rec + offsetof(GraphStartCall, call.phase), 2);
            W<u32>(rec + offsetof(GraphStartCall, call.word_a), 0xffffffffu);
            W<float>(rec + offsetof(GraphStartCall, call.step), step);
            W<u64>(rec + offsetof(GraphStartCall, call.word_b), 0);
            W<u64>(rec + offsetof(GraphStartCall, call.allocator), allocator);
            W<u64>(rec + offsetof(GraphStartCall, call.node), entity);
            W<u64>(rec + offsetof(GraphStartCall, call.word_c), 0);
            W<u32>(rec + offsetof(GraphStartCall, call.node_index), 0);
            W<u64>(rec + offsetof(GraphStartCall, call.graph_state), table);
            W<u64>(rec + offsetof(GraphStartCall, call.handlers), dispatch);
            W<u32>(rec + offsetof(GraphStartCall, call.result), 0);
            W<u32>(rec + offsetof(GraphStartCall, unset_pair[0]), 0xbf800000u);
            W<u32>(rec + offsetof(GraphStartCall, unset_pair[1]), 0xbf800000u);
            W<u32>(rec + offsetof(GraphStartCall, unset_word), 0xffffffffu);
            W<u64>(rec + offsetof(GraphStartCall, second_state), state);
            W<u64>(rec + offsetof(GraphStartCall, cleared_a), 0);
            std::memset(reinterpret_cast<void*>(rec + offsetof(GraphStartCall, cleared_pair_a[0])), 0, 16);
            W<u64>(rec + offsetof(GraphStartCall, cleared_b), 0);
            W<u64>(rec + offsetof(GraphStartCall, build_handlers), x + offsetof(CharacterAnimation, build_handlers));
            W<u64>(rec + offsetof(GraphStartCall, change_handlers), x + offsetof(CharacterAnimation, change_handlers));
            W<u64>(rec + offsetof(GraphStartCall, handlers_b), x + offsetof(CharacterAnimation, handlers_b[0]));
            W<u64>(rec + offsetof(GraphStartCall, build_helpers), x + offsetof(CharacterAnimation, build_helpers));
            W<u64>(rec + offsetof(GraphStartCall, change_helpers), x + offsetof(CharacterAnimation, change_helpers));
            W<u64>(rec + offsetof(GraphStartCall, handlers_d), x + offsetof(CharacterAnimation, handlers_d[0]));
            std::memset(reinterpret_cast<void*>(rec + offsetof(GraphStartCall, cleared_pair_b[0])), 0, 16);
            W<u32>(rec + offsetof(GraphStartCall, flags), 0);
            W<u64>(rec + offsetof(GraphStartCall, cleared_c), 0);
            W<u64>(rec + offsetof(GraphStartCall, condition_function), hook);
            W<u64>(rec + offsetof(GraphStartCall, new_state), block);
            W<u32>(rec + offsetof(GraphStartCall, cleared_d), 0);
            W<u64>(rec + offsetof(GraphStartCall, new_state_again), block);
            CallA(At::GraphHandlerE, rec, current);
            // then the node's enter record 'XAER' (handlers + 0xda0)
            const u64 er = f.S(offsetof(AnimationTickFrame, high_room.change_call));
            const u64 table2 = R<u64>(x + offsetof(CharacterAnimation, graph_state));
            W<u32>(er, 0x52454158);
            W<u32>(er + offsetof(GraphChangeCall, call.phase), 0);
            W<u32>(er + offsetof(GraphChangeCall, call.word_a), 0xffffffffu);
            W<u32>(er + offsetof(GraphChangeCall, call.step), 0);
            W<u64>(er + offsetof(GraphChangeCall, call.word_b), 0);
            W<u64>(er + offsetof(GraphChangeCall, call.allocator), R<u64>(x + offsetof(CharacterAnimation, allocator)));
            std::memset(reinterpret_cast<void*>(er + offsetof(GraphChangeCall, call.node)), 0, 16);
            W<u32>(er + offsetof(GraphChangeCall, call.node_index), 0);
            W<u64>(er + offsetof(GraphChangeCall, call.graph_state), table2);
            W<u64>(er + offsetof(GraphChangeCall, call.handlers), x + offsetof(CharacterAnimation, change_handlers));
            W<u32>(er + offsetof(GraphChangeCall, call.result), 0);
            W<u64>(er + offsetof(GraphChangeCall, helpers), x + offsetof(CharacterAnimation, change_helpers));
            for (u32 i = 0, n = R<u32>(table2 + offsetof(GraphState, node_count)); i < n; ++i) {
                if (R<u64>(R<u64>(table2 + offsetof(GraphState, nodes)) + 8ull * i) == current) {
                    W<u32>(er + offsetof(GraphChangeCall, call.node_index), i);
                    break;
                }
            }
            if (const u64 node = R<u64>(current + offsetof(AnimationGraph, node)); node != 0) {
                if (const s32 kind = R<s32>(node + offsetof(GraphNode, kind)); kind != 0) {
                    if (const u64 handler = R<u64>(x + offsetof(CharacterAnimation, change_handlers) + 8ll * kind); handler != 0) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(handler)(er, node);
                    }
                }
            }
        }
        goto free_old_state;
    }
free_old_state:
    // ---- continues (rax = R(x + 0x188), r13 = entity, r15 = x + 0x190)
    FreeIfAny(R<u64>(x + offsetof(CharacterAnimation, graph_state)));
take_new_state:
    {
        // the rebuilt state block and visitor result take the place of the old ones (+ 0x188 version stamp, + 0x190)
        if (const u64 old = R<u64>(x + offsetof(CharacterAnimation, second_state)); old != 0) {
            CallA(At::ResetGraphState, old);
            FreeIfAny(old);
        }
        W<u32>(rebuilt_block, R<u32>(R<u64>(f.S(offsetof(AnimationTickFrame, current_graph))) + offsetof(AnimationGraph, version)));
        W<u64>(x + offsetof(CharacterAnimation, graph_state), rebuilt_block);
        W<u64>(x + offsetof(CharacterAnimation, second_state), rebuilt_made);
    }
state_ready:
    if (R<u64>(x + offsetof(CharacterAnimation, graph)) == 0 || R<u64>(x + offsetof(CharacterAnimation, graph_state)) == 0) {
        goto report_conditions;
    }
    {
        // the evaluation proper
        if (R<u64>(x + offsetof(CharacterAnimation, pose_buffer)) == 0) {
            W<u32>(x + offsetof(CharacterAnimation, owns_pose_buffer), R<u64>(entity + offsetof(SceneNode, class_record)) != R<u64>(Global(At::AnimEntityClass)) ? 1u : 0u);
            W<u64>(x + offsetof(CharacterAnimation, pose_buffer), CallA(At::PoseBufferSize, x));
        }
        W<u32>(x + offsetof(CharacterAnimation, area_b_word), 0);
        std::memset(reinterpret_cast<void*>(x + offsetof(CharacterAnimation, area_a_cleared[0])), 0, 16);
        CallA(At::ResetAnimationAreaB, x + offsetof(CharacterAnimation, area_b[0]), u64{0});
        u64 stages = R<u64>(x + offsetof(CharacterAnimation, pose_stages));
        if (stages == 0) {
            // the pose stage list: + 0x50 nodes x 256 bytes (0x200 .. 0x10000), header 8 bytes then 0x60-byte entries
            const u32 want = R<u32>(R<u64>(x + offsetof(CharacterAnimation, graph)) + offsetof(AnimationGraph, nodes.count)) << 8;
            const u32 size = want < 0x200 ? 0x200u : (want < 0x10000 ? want : 0x10000u);
            const u64 allocator = R<u64>(x + offsetof(CharacterAnimation, allocator));
            stages = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, size, 0x20, 1);
            const u32 count = (size - 8) / 0x60;
            W<u32>(stages, count);
            W<u32>(stages + offsetof(PoseStageList, count), 0);
            std::memset(reinterpret_cast<void*>(stages + offsetof(PoseStageList, stages)), 0, u64{count} * sizeof(PoseStage));
            W<u64>(x + offsetof(CharacterAnimation, pose_stages), stages);
        }
        W<u32>(stages + offsetof(PoseStageList, count), 0);
        W<u32>(f.S(offsetof(AnimationTickFrame, low_room.stage_place)), 0);
        W<u64>(f.S(offsetof(AnimationTickFrame, low_room.stage_place.stages)), R<u64>(x + offsetof(CharacterAnimation, pose_stages)));
        const u64 rec = f.S(offsetof(AnimationTickFrame, middle_room.tick_call));
        W<u32>(rec, 0x54494158); // 'XAIT'
        W<u32>(rec + offsetof(GraphTickCall, call.phase), 2);
        W<u32>(rec + offsetof(GraphTickCall, call.word_a), 0xffffffffu);
        const u32 flags = R<u32>(x + offsetof(CharacterAnimation, flags));
        W<float>(rec + offsetof(GraphTickCall, call.step), (flags & 0x10) != 0 ? 0.0f : step);
        W<u64>(rec + offsetof(GraphTickCall, call.word_b), 0);
        W<u64>(rec + offsetof(GraphTickCall, call.allocator), R<u64>(x + offsetof(CharacterAnimation, allocator)));
        W<u64>(rec + offsetof(GraphTickCall, call.node), entity);
        W<u64>(rec + offsetof(GraphTickCall, call.word_c), 0);
        W<u32>(rec + offsetof(GraphTickCall, call.node_index), 0);
        W<u64>(rec + offsetof(GraphTickCall, call.graph_state), R<u64>(x + offsetof(CharacterAnimation, graph_state)));
        W<u64>(rec + offsetof(GraphTickCall, call.handlers), x + offsetof(CharacterAnimation, tick_handlers));
        W<u32>(rec + offsetof(GraphTickCall, call.result), 0);
        W<u32>(rec + offsetof(GraphTickCall, unset_pair[0]), 0xbf800000u);
        W<u32>(rec + offsetof(GraphTickCall, unset_pair[1]), 0xbf800000u);
        W<u32>(rec + offsetof(GraphTickCall, unset_word), 0xffffffffu);
        W<u64>(rec + offsetof(GraphTickCall, second_state), R<u64>(x + offsetof(CharacterAnimation, second_state)));
        W<u64>(rec + offsetof(GraphTickCall, cleared_a), 0);
        W<u64>(rec + offsetof(GraphTickCall, cleared_b), 0);
        W<u32>(rec + offsetof(GraphTickCall, cleared_c), 0);
        std::memset(reinterpret_cast<void*>(rec + offsetof(GraphTickCall, cleared_pair[0])), 0, 16);
        W<u64>(rec + offsetof(GraphTickCall, stages), f.S(offsetof(AnimationTickFrame, low_room.stage_place)));
        W<u64>(rec + offsetof(GraphTickCall, area_a), x + offsetof(CharacterAnimation, area_a[0]));
        W<u64>(rec + offsetof(GraphTickCall, area_b), x + offsetof(CharacterAnimation, area_b[0]));
        W<u64>(rec + offsetof(GraphTickCall, handlers_c), x + offsetof(CharacterAnimation, handlers_c[0]));
        W<u64>(rec + offsetof(GraphTickCall, build_handlers), x + offsetof(CharacterAnimation, build_handlers));
        W<u64>(rec + offsetof(GraphTickCall, change_handlers), x + offsetof(CharacterAnimation, change_handlers));
        W<u64>(rec + offsetof(GraphTickCall, handlers_b), x + offsetof(CharacterAnimation, handlers_b[0]));
        W<u64>(rec + offsetof(GraphTickCall, build_helpers), x + offsetof(CharacterAnimation, build_helpers));
        W<u64>(rec + offsetof(GraphTickCall, change_helpers), x + offsetof(CharacterAnimation, change_helpers));
        W<u64>(rec + offsetof(GraphTickCall, handlers_d), x + offsetof(CharacterAnimation, handlers_d[0]));
        W<u64>(rec + offsetof(GraphTickCall, area_c), x + offsetof(CharacterAnimation, area_c[0]));
        W<u32>(rec + offsetof(GraphTickCall, flags), ((flags >> 4) & 0x20) | 1);
        W<u64>(rec + offsetof(GraphTickCall, old_poses), x + offsetof(CharacterAnimation, old_poses));
        W<u64>(rec + offsetof(GraphTickCall, condition_function), (R<u32>(x + offsetof(CharacterAnimation, watched_count)) != 0 || R<u32>(x + offsetof(CharacterAnimation, conditions.count)) != 0) ? Global(At::ConditionCallback) : 0);
        if (entity != 0) {
            Copy16(rec + offsetof(GraphTickCall, position), entity + offsetof(SceneNode, position));
            Copy16(rec + offsetof(GraphTickCall, rotation), entity + offsetof(SceneNode, rotation));
        } else {
            Copy16(rec + offsetof(GraphTickCall, position), Global(At::IdentityQuat));
            Copy16(rec + offsetof(GraphTickCall, rotation), Global(At::IdentityQuat));
        }
        W<u64>(rec + offsetof(GraphTickCall, area_d), x + offsetof(CharacterAnimation, area_d[0]));
        W<u32>(rec + offsetof(GraphTickCall, cleared_d), 0);
        W<u64>(rec + offsetof(GraphTickCall, cleared_e), 0);
        if (R<u64>(x + offsetof(CharacterAnimation, pose_buffer)) == 0) {
            goto choose_next_pose;
        }
        CallA(At::EvaluateGraph, rec, R<u64>(x + offsetof(CharacterAnimation, graph)));
        active_evals.fetch_add(1, std::memory_order_relaxed);
        W<u32>(x + offsetof(CharacterAnimation, graph_result), R<u32>(rec + offsetof(GraphTickCall, call.result)));
        // ---- next section
        {
            const u64 stages_now = R<u64>(x + offsetof(CharacterAnimation, pose_stages));
            const float used = static_cast<float>(static_cast<s64>(R<u32>(stages_now + offsetof(PoseStageList, count))));
            const float count = static_cast<float>(static_cast<s64>(R<u32>(stages_now)));
            W<float>(x + offsetof(CharacterAnimation, stage_fill), used / count); // stage list fill
            W<u32>(x + offsetof(CharacterAnimation, tick_evaluations), R<u32>(x + offsetof(CharacterAnimation, tick_evaluations)) + 1);
        }
    }
choose_next_pose:
    {
        // the next pose: the last entry of + 0x4a30 (count + 0x4a38, 16-byte {pose, counted}) or none
        if (const u32 n = R<u32>(x + offsetof(CharacterAnimation, posed_clips.count)); n != 0) {
            const u64 entry = R<u64>(x + offsetof(CharacterAnimation, posed_clips.data)) + static_cast<s64>(sizeof(PosedClip)) * static_cast<s32>(n - 1);
            SetCounted(x + offsetof(CharacterAnimation, pose_clip), R<u64>(entry + offsetof(PosedClip, clip)));
            W<u64>(x + offsetof(CharacterAnimation, clip_pose), R<u64>(entry));
        } else {
            SetCounted(x + offsetof(CharacterAnimation, pose_clip), 0);
            W<u64>(x + offsetof(CharacterAnimation, clip_pose), 0);
        }
        // a character flagged for the guide (+ 0x4c bit 10) asks the AI world (IsGuidedCharacter); a yes marks its attachment (class GuideAttachmentClass, + 0x12c)
        u32 guided = 0;
        if ((R<u32>(x + offsetof(CharacterAnimation, flags)) & 0x400) != 0) {
            guided = static_cast<u32>(CallA(At::IsGuidedCharacter, R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, guide_world)), x));
            if (guided != 0) {
                const u64 e = R<u64>(x + offsetof(CharacterAnimation, node));
                CallA(At::ReaderLock, e + offsetof(SceneNode, component_lock));
                u64 found = 0;
                for (u32 i = 0, n = R<u32>(e + offsetof(SceneNode, components.count)); i < n && found == 0; ++i) {
                    const u64 item = R<u64>(R<u64>(e + offsetof(SceneNode, components.data)) + 8ull * static_cast<s32>(i));
                    if (item != 0 && IsA(item, At::GuideAttachmentClass)) {
                        found = item;
                    }
                }
                std::atomic_ref<s32>(*reinterpret_cast<s32*>(e + offsetof(SceneNode, component_lock))).fetch_sub(1);
                if (found != 0) {
                    W<u32>(found + offsetof(GuideAttachment, guided), 1);
                }
            }
        }
        W<u32>(f.S(offsetof(AnimationTickFrame, guided)), guided);
        // record 'XAAS': the pose stages run (+ 0x198 list)
        const u64 rec = f.S(offsetof(AnimationTickFrame, high_room.pose_call));
        const u64 stages = R<u64>(x + offsetof(CharacterAnimation, pose_stages));
        W<u32>(rec, 0x53414158);
        W<u32>(rec + offsetof(PoseStageCall, call.phase), 2);
        W<u32>(rec + offsetof(PoseStageCall, call.word_a), 0xffffffffu);
        W<float>(rec + offsetof(PoseStageCall, call.step), step);
        W<u64>(rec + offsetof(PoseStageCall, call.word_b), 0);
        W<u64>(rec + offsetof(PoseStageCall, call.allocator), R<u64>(x + offsetof(CharacterAnimation, allocator)));
        W<u64>(rec + offsetof(PoseStageCall, call.node), entity);
        W<u64>(rec + offsetof(PoseStageCall, call.word_c), 0);
        W<u32>(rec + offsetof(PoseStageCall, call.node_index), 0);
        std::memset(reinterpret_cast<void*>(rec + offsetof(PoseStageCall, call.graph_state)), 0, 16);
        W<u32>(rec + offsetof(PoseStageCall, call.result), 0);
        W<u64>(rec + offsetof(PoseStageCall, pose_buffer), R<u64>(x + offsetof(CharacterAnimation, pose_buffer)));
        W<u64>(rec + offsetof(PoseStageCall, stages), stages);
        W<u64>(rec + offsetof(PoseStageCall, area_c), x + offsetof(CharacterAnimation, area_c[0]));
        W<u64>(rec + offsetof(PoseStageCall, top_pose), ~0ull); // the two 16-entry stacks (top index -1 = empty) and a third index
        W<u64>(rec + offsetof(PoseStageCall, top_move), ~0ull);
        W<u64>(rec + offsetof(PoseStageCall, unset_word), ~0ull);
        W<u32>(rec + offsetof(PoseStageCall, cleared_a), 0);
        W<u64>(rec + offsetof(PoseStageCall, cleared_b), 0);
        if (entity != 0) {
            Copy16(rec + offsetof(PoseStageCall, position), entity + offsetof(SceneNode, position));
            Copy16(rec + offsetof(PoseStageCall, rotation), entity + offsetof(SceneNode, rotation));
        } else {
            Copy16(rec + offsetof(PoseStageCall, position), Global(At::IdentityQuat));
            Copy16(rec + offsetof(PoseStageCall, rotation), Global(At::IdentityQuat));
        }
        W<u64>(rec + offsetof(PoseStageCall, area_d), x + offsetof(CharacterAnimation, area_d[0]));
        std::memset(reinterpret_cast<void*>(rec + offsetof(PoseStageCall, cleared_pair[0])), 0, 16);
        W<u32>(rec + offsetof(PoseStageCall, unset_word_b), 0xffffffffu);
        if (R<u64>(x + offsetof(CharacterAnimation, pose_buffer)) == 0) {
            goto keep_guided_answer;
        }
        for (u32 i = 0, n = R<u32>(stages + offsetof(PoseStageList, count)); i < n; ++i) {
            const u64 entry = stages + offsetof(PoseStageList, stages[0].values) + sizeof(PoseStage) * i;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(entry - (offsetof(PoseStage, values) - offsetof(PoseStage, function))))(rec, entry);
        }
        if (R<s32>(rec + offsetof(PoseStageCall, top_pose)) < 0) {
            goto keep_guided_answer;
        }
        // ---- next section
        // the stage results (XAAS stacks): the finished pose (+ 0x610 stack of pointers at + 0x108)
        const s32 top_pose = R<s32>(rec + offsetof(PoseStageCall, top_pose));
        const u64 pose_out = R<u64>(rec + offsetof(PoseStageCall, poses) + 8ll * top_pose);
        W<s32>(rec + offsetof(PoseStageCall, top_pose), top_pose - 1);
        if (pose_out == 0) {
            goto keep_guided_answer;
        }
        const u32 bones = R<u32>(pose_out);
        const u32 pose_bytes = (static_cast<u32>(static_cast<s32>(bones) - 1 < 0 ? 0 : static_cast<s32>(bones) - 1) * static_cast<u32>(sizeof(Matrix4))) + static_cast<u32>(sizeof(Pose));
        bool copied = false;
        if (const u64 pose = R<u64>(x + offsetof(CharacterAnimation, pose)); pose != 0) {
            if (R<u32>(pose) == bones) {
                std::memcpy(reinterpret_cast<void*>(pose), reinterpret_cast<const void*>(pose_out), pose_bytes);
                copied = true;
            } else {
                FreeBlock(pose);
            }
        }
        if (!copied) {
            u64 allocator = R<u64>(x + offsetof(CharacterAnimation, allocator));
            if (allocator == 0) {
                allocator = R<u64>(ThreadAllocatorPlace(tcb));
                if (allocator == 0) {
                    allocator = R<u64>(Global(At::Allocators));
                    W<u64>(ThreadAllocatorPlace(tcb), allocator);
                }
            }
            const u64 pose = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, pose_bytes, 0x10, 1);
            std::memcpy(reinterpret_cast<void*>(pose), reinterpret_cast<const void*>(pose_out), pose_bytes);
            W<u64>(x + offsetof(CharacterAnimation, pose), pose);
        }
        // the bone matrices for the renderer (+ 0xd8, + 0xd0 bones, dirty bytes + 0xe8)
        if (const u32 n = R<u32>(x + offsetof(CharacterAnimation, bone_count)); n != 0 && bones == n) {
            std::memcpy(reinterpret_cast<void*>(R<u64>(x + offsetof(CharacterAnimation, bone_matrices))), reinterpret_cast<const void*>(pose_out + offsetof(Pose, bones)), u64{n} * sizeof(Matrix4));
            W<u32>(x + offsetof(CharacterAnimation, bones_changed), 1);
            for (u32 i = 0; i < R<u32>(x + offsetof(CharacterAnimation, bone_count)); ++i) {
                W<u8>(R<u64>(x + offsetof(CharacterAnimation, bone_marks)) + i, 2);
            }
            W<u32>(x + offsetof(CharacterAnimation, output_word), 0);
        }
        FreeBlock(pose_out);
        // root motion (+ 0x618 stack: translation, + 0x61c stack: rotation, identity TickTurnDefault when empty), in the entity's frame
        const u64 tops = R<u64>(rec + offsetof(PoseStageCall, top_move));
        const s32 top_move = static_cast<s32>(tops), top_turn = static_cast<s32>(tops >> 32);
        std::memset(reinterpret_cast<void*>(f.S(offsetof(AnimationTickFrame, move))), 0, 16);
        if (top_move >= 0) {
            Copy16(f.S(offsetof(AnimationTickFrame, move)), rec + offsetof(PoseStageCall, moves) + sizeof(Float4) * static_cast<u32>(top_move));
            W<s32>(rec + offsetof(PoseStageCall, top_move), top_move - 1);
        }
        Copy16(x + offsetof(CharacterAnimation, tick_move), f.S(offsetof(AnimationTickFrame, move)));
        if (top_turn >= 0) {
            Copy16(x + offsetof(CharacterAnimation, tick_turn), rec + offsetof(PoseStageCall, turns) + sizeof(Float4) * static_cast<u32>(top_turn));
            W<s32>(rec + offsetof(PoseStageCall, top_turn), top_turn - 1);
        } else {
            Copy16(x + offsetof(CharacterAnimation, tick_turn), Global(At::TickTurnDefault));
        }
        CallA(At::RotateVector, f.S(offsetof(AnimationTickFrame, turned_move)), x + offsetof(CharacterAnimation, tick_move), entity + offsetof(SceneNode, local_rotation));
        Copy16(x + offsetof(CharacterAnimation, root_move), f.S(offsetof(AnimationTickFrame, turned_move)));
        Copy16(x + offsetof(CharacterAnimation, root_turn), x + offsetof(CharacterAnimation, tick_turn));
        // a spare buffer pair (+ 0x614 stack) freed
        const s32 top_spare = R<s32>(rec + offsetof(PoseStageCall, top_spare));
        if (top_spare < 0) {
            goto keep_guided_answer;
        }
        const u64 spare = R<u64>(rec + offsetof(PoseStageCall, spares) + 8ll * top_spare);
        W<s32>(rec + offsetof(PoseStageCall, top_spare), top_spare - 1);
        if (spare != 0) {
            FreeIfAny(R<u64>(spare));
            FreeBlock(spare);
        }
    }
keep_guided_answer:
    guided_result = R<u32>(f.S(offsetof(AnimationTickFrame, guided)));
report_conditions:
    W<u32>(f.S(offsetof(AnimationTickFrame, guided)), guided_result);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(x, offsetof(CharacterAnimationFunctions, pose_built)))(x);
    {
        // condition results (+ 0x4de8, + 0x4df0 entries of 16 bytes {name a, name b, last true, last exists}):
        // a change posts the event "ConditionResult.a[.b].True/False/NotExist" (SendEvent on app + 0xd0)
        const u32 n = R<u32>(x + offsetof(CharacterAnimation, conditions.count));
        for (u32 i = 0; i < n; ++i) {
            const u64 entry = R<u64>(x + offsetof(CharacterAnimation, conditions.data)) + static_cast<s64>(sizeof(ConditionResult)) * static_cast<s32>(i);
            CallA(At::PublishCondition, x, entry, u64{R<u32>(entry + offsetof(ConditionResult, second_name))}, f.S(offsetof(AnimationTickFrame, condition_known)), f.S(offsetof(AnimationTickFrame, condition_true)));
            const u32 exists = R<u32>(f.S(offsetof(AnimationTickFrame, condition_known))), truth = R<u32>(f.S(offsetof(AnimationTickFrame, condition_true)));
            const u64 e = R<u64>(x + offsetof(CharacterAnimation, conditions.data)) + static_cast<s64>(sizeof(ConditionResult)) * static_cast<s32>(i);
            const u32 last_exists = R<u32>(e + offsetof(ConditionResult, was_known));
            const char* format = nullptr;
            u64 buffer = 0;
            const u32 a = R<u32>(e), b = R<u32>(e + offsetof(ConditionResult, second_name));
            if (exists != 0) {
                if (last_exists == 0 || R<u32>(e + offsetof(ConditionResult, was_true)) != truth) {
                    if (truth != 0) {
                        format = b != 0 ? "ConditionResult.%s.%s.True" : "ConditionResult.%s.True";
                        buffer = f.S(b != 0 ? offsetof(AnimationTickFrame, middle_room.pair_true_text) : offsetof(AnimationTickFrame, high_room.true_text));
                    } else {
                        format = b != 0 ? "ConditionResult.%s.%s.False" : "ConditionResult.%s.False";
                        buffer = f.S(b != 0 ? offsetof(AnimationTickFrame, pair_false_text) : offsetof(AnimationTickFrame, low_room.false_text));
                    }
                }
            } else if (last_exists != 0) {
                format = b != 0 ? "ConditionResult.%s.%s.NotExist" : "ConditionResult.%s.NotExist";
                buffer = f.S(b != 0 ? offsetof(AnimationTickFrame, pair_unknown_text) : offsetof(AnimationTickFrame, unknown_text));
            }
            u32 id = 0;
            if (format != nullptr) {
                const char* text_a = reinterpret_cast<const char*>(R<u64>(Global(At::NameTable) + sizeof(NameEntry) * a));
                char* out = reinterpret_cast<char*>(buffer);
                if (b != 0) {
                    std::snprintf(out, 0x1000, format, text_a, reinterpret_cast<const char*>(R<u64>(Global(At::NameTable) + sizeof(NameEntry) * b)));
                } else {
                    std::snprintf(out, 0x1000, format, text_a);
                }
                if (out[0] != 0) {
                    const u32 hash = static_cast<u32>(CallA(At::NameHash, buffer));
                    id = static_cast<u32>(CallA(At::NameId, buffer, u64{hash}, u64{std::strlen(out)}, u64{0}));
                }
            }
            if (id != 0) {
                NameRef(id);
                NameUnref(id);
                const u64 app = R<u64>(Global(At::App));
                const u32 owner = R<u32>(R<u64>(x + offsetof(CharacterAnimation, node)) + offsetof(SceneNode, name));
                NameRef(id);
                NameRef(owner);
                NameRef(a);
                u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
                const u64 base = R<u64>(Global(At::Allocators));
                if (saved == 0) {
                    saved = base;
                }
                W<u64>(ThreadAllocatorPlace(tcb), base);
                const u64 event = CallA(At::OperatorNew, u64{sizeof(ConditionEvent)});
                W<u32>(event + offsetof(ConditionEvent, references), 0);
                W<u64>(event, Global(At::ConditionEventFunctions));
                NameRef(id);
                W<u32>(event + offsetof(ConditionEvent, name), id);
                NameRef(owner);
                W<u32>(event + offsetof(ConditionEvent, sender_name), owner);
                NameRef(a);
                W<u32>(event + offsetof(ConditionEvent, condition_name), a);
                CallA(At::SendEvent, R<u64>(app + offsetof(GameApp, event_manager)), event);
                active_events.fetch_add(1, std::memory_order_relaxed);
                if (const u32 refs = R<u32>(event + offsetof(ConditionEvent, references)); refs == 0 || refs == 0xdeadc0deu) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(event, offsetof(ObjectFunctions, destroy_and_free)))(event);
                }
                W<u64>(ThreadAllocatorPlace(tcb), saved);
                if (a != 0) {
                    NameUnref(a);
                }
                if (owner != 0) {
                    NameUnref(owner);
                }
                NameUnref(id);
            }
            const u64 e2 = R<u64>(x + offsetof(CharacterAnimation, conditions.data)) + static_cast<s64>(sizeof(ConditionResult)) * static_cast<s32>(i);
            W<u32>(e2 + offsetof(ConditionResult, was_known), exists);
            W<u32>(e2 + offsetof(ConditionResult, was_true), truth);
            if (id != 0) {
                NameUnref(id);
            }
        }
        // the guide flag: the guided answer above, or the current guide state (+ 0x4a08 list, key GuideStateKey, + 0x38 vs GuideStateActive)
        u32 guide = 0;
        if (const u32 m = R<u32>(x + offsetof(CharacterAnimation, state_variables.count)); m != 0) {
            const u32 key = R<u32>(Global(At::GuideStateKey));
            for (u32 i = 0; i < m; ++i) {
                const u64 item = R<u64>(R<u64>(x + offsetof(CharacterAnimation, state_variables.data)) + 8ll * static_cast<s32>(i));
                if (R<u32>(item + offsetof(StateVariable, name)) == key) {
                    const u32 state = R<u32>(item + offsetof(StateVariable, value));
                    if (state != 0) {
                        NameRef(state);
                        guide = state == R<u32>(Global(At::GuideStateActive)) ? 1u : 0u;
                        NameUnref(state);
                    } else {
                        guide = R<u32>(Global(At::GuideStateActive)) == 0 ? 1u : 0u;
                    }
                    break;
                }
            }
        }
        if ((guide | R<u32>(f.S(offsetof(AnimationTickFrame, guided)))) != 0) {
            const u64 e = R<u64>(x + offsetof(CharacterAnimation, node));
            CallA(At::ReaderLock, e + offsetof(SceneNode, component_lock));
            u64 found = 0;
            for (u32 i = 0, k = R<u32>(e + offsetof(SceneNode, components.count)); i < k && found == 0; ++i) {
                const u64 item = R<u64>(R<u64>(e + offsetof(SceneNode, components.data)) + 8ll * static_cast<s32>(i));
                if (item != 0 && IsA(item, At::AnimatedComponentClass)) {
                    found = item;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(e + offsetof(SceneNode, component_lock))).fetch_sub(1);
            if (found != 0) {
                W<u8>(found + offsetof(GuideMark, marks), R<u8>(found + offsetof(GuideMark, marks)) | 1);
            }
            W<u64>(f.S(offsetof(AnimationTickFrame, high_room.watched_list)), 0);
            WorldReadBegin();
            CallA(At::StepAnimationEntry, e, f.S(offsetof(AnimationTickFrame, high_room.watched_list)));
            WorldReadEnd();
            if (const u64 list = R<u64>(f.S(offsetof(AnimationTickFrame, high_room.watched_list))); list != 0) {
                for (u32 i = 0; i < R<u32>(list + offsetof(WatchedList, count)); ++i) {
                    const u64 target = R<u64>(R<u64>(R<u64>(list + offsetof(WatchedList, items)) + 8ll * static_cast<s32>(i)) + offsetof(WatchedItem, target));
                    const s32 slot = R<s32>(target + offsetof(WatchTarget, slot)) ^ 1;
                    W<u32>(target + offsetof(WatchTarget, values[0]) + 4ll * slot, 0x3c);
                }
            }
        }
        // the next pose's look target named on the entity's look attachment (class LookAttachmentClass, + 0x4c)
        if (R<u64>(x + offsetof(CharacterAnimation, pose_clip)) != 0) {
            CallA(At::ReaderLock, entity + offsetof(SceneNode, component_lock));
            u64 look = 0;
            for (u32 i = 0, k = R<u32>(entity + offsetof(SceneNode, components.count)); i < k && look == 0; ++i) {
                const u64 item = R<u64>(R<u64>(entity + offsetof(SceneNode, components.data)) + 8ll * static_cast<s32>(i));
                if (item != 0 && IsA(item, At::LookAttachmentClass)) {
                    look = item;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(entity + offsetof(SceneNode, component_lock))).fetch_sub(1);
            const u64 next = R<u64>(x + offsetof(CharacterAnimation, pose_clip));
            if (R<u32>(next + offsetof(AnimationClip, look_targets.count)) != 0 && look != 0) {
                if (const u64 target = R<u64>(R<u64>(next + offsetof(AnimationClip, look_targets.data))); target != 0) {
                    const u32 name = R<u32>(target + offsetof(LookTarget, name));
                    if (R<u32>(look + offsetof(LookAttachment, target_name)) != name) {
                        NameRef(name);
                        if (const u32 old = R<u32>(look + offsetof(LookAttachment, target_name)); old != 0) {
                            NameUnref(old);
                            W<u32>(look + offsetof(LookAttachment, target_name), 0);
                        }
                        W<u32>(look + offsetof(LookAttachment, target_name), name);
                    }
                }
            }
        }
    }
unlock:
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(x + offsetof(CharacterAnimation, lock))).store(0);
    W<u64>(ThreadAllocatorPlace(tcb), R<u64>(f.S(offsetof(AnimationTickFrame, saved_allocator))));
release_entity:
    if (entity != 0 && R<u32>(entity + offsetof(SceneNode, references)) != 0xdeadc0deu) {
        ReleaseRef32(entity);
    }
call_after_tick:
    CallEach(R<u64>(x + offsetof(CharacterAnimation, after_tick.data)), R<u32>(x + offsetof(CharacterAnimation, after_tick.count)), offsetof(AnimationListenerFunctions, step));
    active_runs.fetch_add(1, std::memory_order_relaxed);
    return Global(At::ReturnOnly);
}

// ===== A12f: UpdateModule, the property animation player (one update module of the animation manager; asm in scratchpad pa.asm).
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
    u16 Value() const { return R<u16>(at + offsetof(PropertyKey, value)); }
    u16 InTangent() const { return R<u16>(at + offsetof(PropertyKey, in_tangent)); }
    u16 OutTangent() const { return R<u16>(at + offsetof(PropertyKey, out_tangent)); }
    float Time() const { return R<float>(at + offsetof(PropertyKey, time)); }
};
/// Where a time falls in a clip's key list (+ 0x28, + 0x30 keys), starting from the clip's hint (+ 0x48), which it moves on as the engine does.
/// Returns the key before and the one after (the one after can be the end when the search did not move).
std::pair<Key, Key> FindKeys(u64 clip, float t) {
    const u64 keys = R<u64>(clip + offsetof(PropertyClip, keys.data));
    const u32 n = R<u32>(clip + offsetof(PropertyClip, keys.count));
    u32 counter = R<u32>(clip + offsetof(PropertyClip, last_key));
    u64 start = keys + sizeof(PropertyKey) * (counter % n);
    if (!(t >= R<float>(start + offsetof(PropertyKey, time)))) {
        counter = 0;
        W<u32>(clip + offsetof(PropertyClip, last_key), 0);
        start = keys;
    }
    const u64 end = keys + sizeof(PropertyKey) * n;
    u64 next = start + sizeof(PropertyKey);
    if (next < end) {
        ++counter;
        while (t > R<float>(next + offsetof(PropertyKey, time))) {
            W<u32>(clip + offsetof(PropertyClip, last_key), counter);
            next += sizeof(PropertyKey);
            ++counter;
            if (next >= end) {
                break;
            }
        }
        start = next - sizeof(PropertyKey);
    }
    return {Key{start}, Key{next}};
}
/// A sampled clip (no keys): the sample index for a time (rate + 0x40, sample count + 0x58; the length + 0x44 rewritten as the engine does).
u64 SampleIndex(u64 clip, u32 count, float t) {
    const float rate = R<float>(clip + offsetof(PropertyClip, rate));
    W<float>(clip + offsetof(PropertyClip, length), static_cast<float>(u64{count}) / rate);
    const float at = rate * t;
    const float last = static_cast<float>(u64{count - 1});
    if (!(at >= 0.0f)) {
        return 0;
    }
    const float clamped = _mm_cvtss_f32(_mm_min_ss(_mm_set_ss(at), _mm_set_ss(last)));
    const float rounded = clamped + R<float>(Global(At::Number0_5_12));
    return static_cast<u64>(static_cast<s64>(static_cast<s32>(_mm_cvttss_si64(_mm_set_ss(rounded)))));
}
/// Which value of a clip a time picks before any blending between keys: the sampled index, the first key's value (t <= 0 or one key) or the last key's
/// (t at or past the length); nullopt when the keys have to be searched.
std::optional<u64> DirectIndex(u64 clip, u32 count, float t) {
    const u32 n = R<u32>(clip + offsetof(PropertyClip, keys.count));
    if (n == 0) {
        return SampleIndex(clip, count, t);
    }
    const u64 keys = R<u64>(clip + offsetof(PropertyClip, keys.data));
    if (!(t > 0.0f) || n == 1) {
        return u64{R<u16>(keys + offsetof(PropertyKey, value))};
    }
    if (t >= R<float>(clip + offsetof(PropertyClip, length))) {
        return u64{R<u16>(keys + sizeof(PropertyKey) * (n - 1) + offsetof(PropertyKey, value))};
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
    const float b = r * R<float>(Global(At::NumberMinus0_5_21));
    a = a * x;
    a = a + R<float>(Global(At::NumberMinus3_20));
    return a * b;
}

/// An object-pointer property (type 0xc): the engine "assigns" the slot its own value when the object is of the property's class (+ 0x18 class id,
/// looked up in the class table ObjectManager); counted slots take a reference, release the old. A no-op unless the slot changes under it.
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
        if (old != 0 && R<u32>(old + offsetof(CountedObject, references)) != 0xdeadc0deu) {
            ReleaseRef32(old);
        }
        return;
    }
    u64 cls = 0;
    for (u64 e = R<u64>(R<u64>(Global(At::ObjectManager)) + 8ull * (class_id & 0x1ff)); e != 0; e = R<u64>(e + offsetof(ClassTableEntry, next))) {
        if (R<u32>(e) == class_id) {
            cls = R<u64>(e + offsetof(ClassTableEntry, class_record));
            break;
        }
    }
    u64 t = R<u64>(current + offsetof(CountedObject, class_record));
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
    if (R<u32>(current + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(current + offsetof(CountedObject, references))).fetch_add(1);
    }
    if (old != 0 && R<u32>(old + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        ReleaseRef32(old);
    }
}

/// The values of one clip at a time, under the clip's reader count (+ 0x4c): 2, 3 or 4 floats, or an 8-byte colour.
void ReadVec2(u64 clip, float t, float out[2]) {
    out[0] = out[1] = 0.0f;
    const u32 count = R<u32>(clip + offsetof(PropertyClip, values.count));
    if (count == 0) {
        return;
    }
    const u64 values = R<u64>(clip + offsetof(PropertyClip, values.data));
    if (const auto i = DirectIndex(clip, count, t)) {
        out[0] = R<float>(values + 8 * *i);
        out[1] = R<float>(Binding::ItemAt<float>(values + 8 * *i, 1));
        return;
    }
    const auto [a, b] = FindKeys(clip, t);
    const u64 va = values + 8ull * a.Value();
    if (a.Kind() == 2) {
        const Hermite h = HermiteWeights(t, a, b);
        const u64 tangents = R<u64>(clip + offsetof(PropertyClip, tangents)), vb = values + 8ull * b.Value();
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
        out[1] = R<float>(ItemAt<float>(va, 1));
    }
}
void ReadVec3(u64 clip, float t, float out[3]) {
    out[0] = out[1] = out[2] = 0.0f;
    const u32 count = R<u32>(clip + offsetof(PropertyClip, values.count));
    if (count == 0) {
        return;
    }
    const u64 values = R<u64>(clip + offsetof(PropertyClip, values.data));
    if (const auto i = DirectIndex(clip, count, t)) {
        for (int c = 0; c < 3; ++c) {
            out[c] = R<float>(values + sizeof(float) * 3 * *i + 4 * c);
        }
        return;
    }
    const auto [a, b] = FindKeys(clip, t);
    const u64 va = values + sizeof(float) * 3 * a.Value();
    if (a.Kind() == 2) {
        const Hermite h = HermiteWeights(t, a, b);
        const u64 tangents = R<u64>(clip + offsetof(PropertyClip, tangents)), vb = values + sizeof(float) * 3 * b.Value();
        const u64 ta = tangents + sizeof(float) * 3 * a.OutTangent(), tb = tangents + sizeof(float) * 3 * b.InTangent();
        for (int c = 0; c < 3; ++c) {
            out[c] = HermiteAt(h, R<float>(va + 4 * c), R<float>(vb + 4 * c), R<float>(ta + 4 * c), R<float>(tb + 4 * c));
        }
    } else if (a.Kind() == 1) {
        const float u = (t - a.Time()) / (b.Time() - a.Time());
        const float v = 1.0f - u;
        const u64 vb = values + sizeof(float) * 3 * b.Value();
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
    const u32 count = R<u32>(clip + offsetof(PropertyClip, values.count));
    if (count == 0) {
        Copy16(out, Global(At::AnimationIdentityRotation)); // (0, 0, 0, 1)
        return;
    }
    if (const auto i = DirectIndex(clip, count, t)) {
        Copy16(out, R<u64>(clip + offsetof(PropertyClip, values.data)) + sizeof(Float4) * *i);
        return;
    }
    const auto [a, b] = FindKeys(clip, t);
    // The blend reads both keys (the second for a linear or cubic key), as the engine's own call site passes them.
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, float)>(Global(At::BlendQuatKeys))(out, clip, a.at, b.at, t);
}
u64 ReadColor(u64 clip, float t) {
    const u32 count = R<u32>(clip + offsetof(PropertyClip, values.count));
    if (count == 0) {
        return 0x3f800000ff000000ull; // opaque black, intensity 1
    }
    if (const auto i = DirectIndex(clip, count, t)) {
        return R<u64>(R<u64>(clip + offsetof(PropertyClip, values.data)) + 8 * *i);
    }
    const auto [a, b] = FindKeys(clip, t);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, float)>(Global(At::BlendColorKeys))(clip, a.at, b.at, t);
}
void ClipReadBegin(u64 clip) {
    CallA(At::ReaderLock, clip + offsetof(PropertyClip, readers));
}
void ClipReadEnd(u64 clip) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(clip + offsetof(PropertyClip, readers))).fetch_sub(1);
}
float EvalFloat(u64 clip, float t) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64)>(Global(At::ClipFloatAt))(t, clip);
}
void EvalVec4(u64 clip, float t, u64 out) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(At::ClipVectorAt))(out, clip, t);
}
/// The colour property (type 9: BGRA8 at + 0, intensity at + 4) blended towards 4 floats (r, g, b, a in 0..1 times intensity): the colour part
/// renormalised so its largest length is 1 and the rest goes to the intensity.
void BlendColorFloats(u64 slot, const float o[4], float w) {
    const float k = R<float>(Global(At::Number0_00392157_3)); // 1/255
    const u32 cur = R<u32>(slot);
    const float scale = k * R<float>(slot + offsetof(ColorValue, intensity));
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
    float q = rs * R<float>(Global(At::NumberMinus0_5_21));
    p = p * len2;
    p = p + R<float>(Global(At::NumberMinus3_20));
    q = q * len2;
    const float len = len2 == 0.0f ? 0.0f : p * q;
    const float big = _mm_cvtss_f32(_mm_max_ss(_mm_set_ss(len), _mm_set_ss(1.0f)));
    const float f255 = R<float>(Global(At::Number255_5)), half = R<float>(Global(At::Number0_5_12));
    const float inv = 1.0f / big;
    const u32 out_a = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(a * f255 + half))) << 24;
    const u32 out_g = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(g * f255 * inv + half))) & 0xff;
    const u32 out_r = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(r * f255 * inv + half))) & 0xff;
    const u32 out_b = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(b * f255 * inv + half))) & 0xff;
    W<u32>(slot, out_a | (out_g << 8) | (out_r << 16) | out_b);
    W<float>(slot + offsetof(ColorValue, intensity), big);
}
/// The colour property blended byte by byte towards a packed colour + intensity (mode 5).
void BlendColorBytes(u64 slot, u32 cur, float cur_intensity, u64 value, float w) {
    const float half = R<float>(Global(At::Number0_5_12)), f255 = R<float>(Global(At::Number255_5));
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
    if (!(adot >= R<float>(Global(At::Number0_95_4)))) {
        const float x = adot < -1.0f ? -1.0f : _mm_cvtss_f32(_mm_min_ss(_mm_set_ss(adot), _mm_set_ss(1.0f)));
        const float angle = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(At::LibArcCosine))(x);
        float s = adot * adot;
        s = 1.0f - s;
        const float inv_sin = InvSqrtStep(s);
        const auto sine = reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(At::LibQuarterSine)); // _FSin(x, 0, 0)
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
        if (len2 > R<float>(Global(At::Number1EMinus10_4))) {
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
            const float b = r * R<float>(Global(At::NumberMinus0_5_21));
            float a = r * r;
            a = a * len2;
            a = a + R<float>(Global(At::NumberMinus3_20));
            a = a * b;
            for (float& v : out) {
                v = a * v;
            }
        } else {
            std::memcpy(out, reinterpret_cast<const void*>(Global(At::AnimationIdentityRotation)), 16);
        }
    }
    std::memcpy(reinterpret_cast<void*>(slot), out, 16);
}
} // namespace

void PlayPropertyOurs(float step, u64 m);
/// TLG_VKB_ANIM_VERIFY=prop: ours first, its results kept and its writes undone, then the engine's UpdateModule on the same input; module, clip hint
/// and length, property slot and dirty word compared bit for bit.
void PlayProperty(float step, u64 m) {
    if (!VerifyOn("prop")) {
        PlayPropertyOurs(step, m);
        return;
    }
    const u64 clip = R<u64>(m + offsetof(PropertyAnimation, clip));
    u8 m_before[sizeof(PropertyAnimation)], c_before[8] = {};
    std::memcpy(m_before, reinterpret_cast<const void*>(m), sizeof(m_before));
    if (clip != 0) {
        std::memcpy(c_before, reinterpret_cast<const void*>(clip + offsetof(PropertyClip, length)), 8);
    }
    pv_target = pv_slot = 0;
    PlayPropertyOurs(step, m);
    const u64 target = pv_target, slot = pv_slot;
    u8 m_ours[sizeof(PropertyAnimation)], c_ours[8] = {}, s_ours[16] = {};
    u32 d_ours = 0;
    std::memcpy(m_ours, reinterpret_cast<const void*>(m), sizeof(m_ours));
    if (clip != 0) {
        std::memcpy(c_ours, reinterpret_cast<const void*>(clip + offsetof(PropertyClip, length)), 8);
        std::memcpy(reinterpret_cast<void*>(clip + offsetof(PropertyClip, length)), c_before, 8);
    }
    if (slot != 0) {
        std::memcpy(s_ours, reinterpret_cast<const void*>(slot), 16);
        d_ours = R<u32>(target + offsetof(SceneNode, dirty_bits));
        std::memcpy(reinterpret_cast<void*>(slot), pv_slot_before, 16);
        W<u32>(target + offsetof(SceneNode, dirty_bits), pv_dirty_before);
    }
    std::memcpy(reinterpret_cast<void*>(m), m_before, sizeof(m_before));
    reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Global(At::UpdateModule))(step, m);
    bool same = std::memcmp(m_ours, reinterpret_cast<const void*>(m), sizeof(m_ours)) == 0;
    if (clip != 0) {
        same = same && std::memcmp(c_ours, reinterpret_cast<const void*>(clip + offsetof(PropertyClip, length)), 8) == 0;
    }
    if (slot != 0) {
        same = same && std::memcmp(s_ours, reinterpret_cast<const void*>(slot), 16) == 0 && d_ours == R<u32>(target + offsetof(SceneNode, dirty_bits));
    }
    propv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? propv_same : propv_differ).fetch_add(1, std::memory_order_relaxed);
    if (!same && !propv_first_taken.exchange(true)) {
        std::string d = fmt::format("mode {} slot {:x}: ours", clip != 0 ? R<u32>(clip + offsetof(PropertyClip, value_kind)) : 99u, slot);
        for (u8 b : s_ours) {
            d += fmt::format(" {:02x}", b);
        }
        d += " engine";
        for (u32 i = 0; slot != 0 && i < sizeof(s_ours); ++i) {
            d += fmt::format(" {:02x}", R<u8>(slot + i));
        }
        d += fmt::format(" dirty {:x}/{:x}; module same {}", d_ours, slot != 0 ? R<u32>(target + offsetof(SceneNode, dirty_bits)) : 0u, std::memcmp(m_ours, reinterpret_cast<const void*>(m), sizeof(m_ours)) == 0);
        propv_first = d;
    }
}

void PlayPropertyOurs(float step, u64 m) {
    // A12f (UpdateModule): one property animation (module m: clip + 0x48, command + 0x64, flags + 0x60, time + 0x68, weight + 0x5c, member name + 0x58,
    // target + 0x50 or the owner + 0x28). The command (1 play, 2 pause, 3 resume, 4 no loop, 5 stop) sets the flags; a playing clip advances its time,
    // loops or finishes; the clip's value at that time is blended by the weight into the target's property, found by name through the target type's
    // reflection (FindClassProperty: type, flags, dirty bits, offset, class); the dirty bits go to the target (+ 0x20).
    const u64 clip = R<u64>(m + offsetof(PropertyAnimation, clip));
    if (clip == 0) {
        return;
    }
    prop_runs.fetch_add(1, std::memory_order_relaxed);
    NativeFrameRates::LookAtPropertyWeight(R<float>(m + offsetof(PropertyAnimation, weight)));
    const u32 command = R<u32>(m + offsetof(PropertyAnimation, command));
    u32 flags = R<u32>(m + offsetof(PropertyAnimation, flags));
    switch (command) {
    case 1:
        W<u32>(m + offsetof(PropertyAnimation, time), 0);
        flags = (flags & ~0x28u) + 8;
        if ((R<u32>(m + offsetof(PropertyAnimation, flags)) & 2) != 0) {
            flags = (flags - 8) | 0x18;
        } else {
            flags &= ~0x30u;
        }
        W<u32>(m + offsetof(PropertyAnimation, flags), flags);
        break;
    case 2:
        flags &= ~8u;
        W<u32>(m + offsetof(PropertyAnimation, flags), flags);
        break;
    case 3:
        flags |= 8;
        W<u32>(m + offsetof(PropertyAnimation, flags), flags);
        break;
    case 4:
        flags &= ~0x10u;
        W<u32>(m + offsetof(PropertyAnimation, flags), flags);
        break;
    case 5:
        W<u32>(m + offsetof(PropertyAnimation, time), 0);
        step = 0.0f;
        flags = (flags & ~0x28u) | 8;
        W<u32>(m + offsetof(PropertyAnimation, flags), flags);
        break;
    default:
        break;
    }
    if ((flags & 0x28) == 8) {
        float time = R<float>(m + offsetof(PropertyAnimation, time));
        if ((flags & 4) != 0) {
            time = time + step;
            W<float>(m + offsetof(PropertyAnimation, time), time);
        }
        const float length = R<float>(clip + offsetof(PropertyClip, length));
        float t = 0.0f;
        if (!(R<float>(Global(At::Number1EMinus05_20)) >= length)) {
            t = time;
            if ((flags & 0x10) != 0) {
                t = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibFloatRemainder))(time, length);
            }
        }
        if (t >= length) {
            W<u32>(m + offsetof(PropertyAnimation, flags), flags | 0x20);
            W<float>(m + offsetof(PropertyAnimation, time), length);
        }
        u32 name = R<u32>(m + offsetof(PropertyAnimation, member_name));
        NameRef(name);
        u64 target = R<u64>(m + offsetof(PropertyAnimation, target));
        if (target == 0) {
            const char* text = reinterpret_cast<const char*>(R<u64>(Global(At::NameTable) + sizeof(NameEntry) * name));
            if (std::strchr(text, '.') == nullptr) {
                target = R<u64>(m + offsetof(PropertyAnimation, owner));
            } else {
                // "object.member": the object by name (SplitPropertyName -> {found, object name, member name}), the member name used from here on
                u32 parts[8] = {};
                CallA(At::SplitPropertyName, reinterpret_cast<u64>(parts), m, m + offsetof(PropertyAnimation, member_name));
                const u32 found = parts[0], object_name = parts[1], member = parts[2];
                if (found != 0) {
                    if (name != member) {
                        NameRef(member);
                        if (name != 0) {
                            NameUnref(name);
                        }
                        name = member;
                    }
                    const u64 object = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * object_name + offsetof(NameEntry, object));
                    if (object != 0 && ((R<u8>(object + offsetof(CountedObject, state_bits)) & 4) != 0 || ThreadLoads())) {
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
            const u32 ok = static_cast<u32>(CallA(At::FindClassProperty, R<u64>(target + offsetof(SceneNode, class_record)), reinterpret_cast<u64>(&name_slot), ri));
            name = name_slot;
            const u32 mode = R<u32>(clip + offsetof(PropertyClip, value_kind));
            bool dirty = false;
            pv_target = target;
            pv_slot = target + R<u32>(ri + offsetof(MemberInfo, offset));
            std::memcpy(pv_slot_before, reinterpret_cast<const void*>(pv_slot), 16);
            pv_dirty_before = R<u32>(target + offsetof(SceneNode, dirty_bits));
            if (ok != 0 && mode <= 5) {
                prop_modes[mode].fetch_add(1, std::memory_order_relaxed);
                const u32 type = R<u32>(ri), pflags = R<u32>(ri + offsetof(MemberInfo, flags));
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
                const u64 slot = target + R<u32>(ri + offsetof(MemberInfo, offset));
                const float w = R<float>(m + offsetof(PropertyAnimation, weight));
                const auto other = [&] {
                    // any other member type: marked dirty unless it is type 0 with a record of kind 3
                    if (type != 0) {
                        return true;
                    }
                    const u64 p = R<u64>(ri + offsetof(MemberInfo, extra));
                    return p == 0 || R<u32>(p + offsetof(MemberExtra, kind)) != 3;
                };
                if (mode == 0 && type == 9) {
                    // the colour's intensity follows the float curve (not marked dirty)
                    const float v = EvalFloat(clip, t);
                    const float cur = R<float>(slot + offsetof(ColorValue, intensity));
                    W<float>(slot + offsetof(ColorValue, intensity), Blend(v, cur, w));
                } else if (mode == 3 && type == 9) {
                    alignas(16) float o[4];
                    EvalVec4(clip, t, reinterpret_cast<u64>(o));
                    BlendColorFloats(slot, o, w);
                } else if ((pflags & 1) != 0) {
                } else if ((pflags & 0x10000) != 0) {
                    dirty = true;
                } else if (type == 0xc) {
                    SelfAssignObject(slot, pflags, R<u32>(ri + offsetof(MemberInfo, class_name)));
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
                        const float c0 = R<float>(slot), c1 = R<float>(slot + offsetof(ColorValue, intensity));
                        float v[2];
                        ClipReadBegin(clip);
                        ReadVec2(clip, t, v);
                        ClipReadEnd(clip);
                        W<float>(slot, Blend(v[0], c0, w));
                        W<float>(slot + offsetof(ColorValue, intensity), Blend(v[1], c1, w));
                        dirty = true;
                    } else {
                        dirty = other();
                    }
                } else if (mode == 2) {
                    if (type == 6) {
                        const float c0 = R<float>(slot), c1 = R<float>(Binding::ItemAt<float>(slot, 1)), c2 = R<float>(Binding::ItemAt<float>(slot, 2));
                        float v[3];
                        ClipReadBegin(clip);
                        ReadVec3(clip, t, v);
                        ClipReadEnd(clip);
                        W<float>(slot, Blend(v[0], c0, w));
                        W<float>(Binding::ItemAt<float>(slot, 1), Blend(v[1], c1, w));
                        W<float>(Binding::ItemAt<float>(slot, 2), Blend(v[2], c2, w));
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
                        const float cur_intensity = R<float>(slot + offsetof(ColorValue, intensity));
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
                W<u32>(target + offsetof(SceneNode, dirty_bits), R<u32>(target + offsetof(SceneNode, dirty_bits)) | R<u32>(ri + offsetof(MemberInfo, dirty_bits)));
                prop_written.fetch_add(1, std::memory_order_relaxed);
            } else {
                prop_skipped.fetch_add(1, std::memory_order_relaxed);
            }
            if (const u32 b = R<u32>(ri + offsetof(MemberInfo, class_name)); b != 0) {
                NameUnref(b);
            }
            if (const u32 a = R<u32>(ri + offsetof(MemberInfo, name)); a != 0) {
                NameUnref(a);
            }
            if (name != 0) {
                NameUnref(name);
            }
        }
    }
    if (R<u32>(m + offsetof(PropertyAnimation, command)) == 5) {
        W<u32>(m + offsetof(PropertyAnimation, flags), (R<u32>(m + offsetof(PropertyAnimation, flags)) & ~0x28u) | 0x20);
    }
    W<u32>(m + offsetof(PropertyAnimation, command), 0);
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
    if (n == "anim_update_bones") {
        return reinterpret_cast<u64>(&UpdateBonesTick);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", true},
            {"tick", {{"ticks", ticks.load()}, {"engine_ticks", engine_ticks.load()}, {"released", released.load()}, {"added", added.load()},
                      {"removed", removed.load()}, {"updated", updated.load()}, {"jobs", jobs.load()}, {"stages", stages.load()}}},
            {"post_physics", {{"ticks", post_ticks.load()}, {"jobs", post_jobs.load()}}},
            {"bones", {{"ticks", bone_ticks.load()}}},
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
