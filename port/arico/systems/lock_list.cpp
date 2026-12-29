// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The list of locked animation extensions: what a job registered is released once its list was cleared.

#include "arico/binding/game_addresses.h"
#include "arico/systems/lock_list.h"

#include <atomic>
#include <mutex>
#include <vector>

#include "arico/binding/animation.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/delayed_tasks.h"
#include "arico/binding/game_image.h"
#include "arico/diag/native_log.h"

namespace Core::NativeDraw {

namespace At = Binding::At;

/// The fix for the lock list (2026-11-27). The engine already orders readback-group producers against the query recording with its
/// own query lock list (slot 19 + 0x58 / + 0x60): DelayPrepareTick clears it after its reset and refills it with the extensions of one object
/// group (+ 0x30); Gather sets ext + 0x4c |= 2 and locks ext + 0x8c for each; AnimationTick then gives that extension's job the sync word + 0x8c,
/// and the worker loop defers a job whose sync word is set until DelayPrepareTick unlocks it after the next reset. So a listed character always registers
/// its readback groups between the reset and the recording, and nothing waits. The engine lists only the boy (on the PS4 at 30 fps the soldiers' jobs mostly ran
/// before the recording anyway). We also list every character animation extension whose job registered a group, right after the game cleared the list (mid hook,
/// r12 = slot 19), through the engine's own append (PushExtension).
/// Each tracked extension holds one reference of ours (so it cannot be freed between its registration and our append); once it has not registered for
/// ReleaseAfter cycles (despawned, or no longer querying) it is dropped and our reference released the engine's way (DeferredDelete, its deferred release).
namespace LockList {

using Binding::CharacterAnimation;
using Binding::CountedObject;
using Binding::DelayedTasks;

thread_local u64 t_ext = 0; ///< the character animation extension whose AnimationTick job runs on this thread
namespace {
constexpr u32 NoRefCount = 0xdeadc0de;
constexpr u64 ReleaseAfter = 240;
struct Tracked {
    u64 ext;
    u64 last_cycle; ///< the last lock list cycle in which its job registered a group
};
std::mutex mutex;
std::vector<Tracked> producers; ///< (mutex) each holding one reference of ours
u64 cycle = 0;                  ///< (mutex) DelayPrepareTick refills seen
std::atomic<u64> c_appended{0}, c_released{0}, c_skipped_flag{0};
} // namespace

void Registered() {
    const u64 ext = t_ext;
    if (ext == 0) {
        return;
    }
    std::scoped_lock lock{mutex};
    for (auto& t : producers) {
        if (t.ext == ext) {
            t.last_cycle = cycle;
            return;
        }
    }
    if (Rd<u32>(ext, offsetof(CountedObject, references)) != NoRefCount) {
        reinterpret_cast<std::atomic<u32>*>(ext + offsetof(CountedObject, references))->fetch_add(1); // our reference
    }
    producers.push_back({ext, cycle});
}

void Release(u64 ext) { // (mutex held) the engine's release of one reference from a worker thread (as the clearing of the list does without the main-thread flag)
    if (Rd<u32>(ext, offsetof(CountedObject, references)) == NoRefCount) {
        return;
    }
    if (reinterpret_cast<std::atomic<u32>*>(ext + offsetof(CountedObject, references))->fetch_sub(1) == 1) {
        using DeferredRelease = void(PS4_SYSV_ABI*)(u64 object);
        static const auto deferred = reinterpret_cast<DeferredRelease>(Binding::InGame(At::DeferredDelete));
        deferred(ext);
    }
    c_released.fetch_add(1, std::memory_order_relaxed);
}

void AfterListCleared(u64 slot19) {
    std::scoped_lock lock{mutex};
    ++cycle;
    for (size_t i = 0; i < producers.size();) {
        if (cycle - producers[i].last_cycle > ReleaseAfter) {
            Release(producers[i].ext);
            producers[i] = producers.back();
            producers.pop_back();
        } else {
            ++i;
        }
    }
    if ((Rd<u32>(slot19, offsetof(DelayedTasks, gather_flags)) & 1) != 0) {
        c_skipped_flag.fetch_add(1, std::memory_order_relaxed); // the engine builds no list in this state either
        return;
    }
    using Append = void(PS4_SYSV_ABI*)(u64 list, u64 element_ptr);
    static const auto append = reinterpret_cast<Append>(Binding::InGame(At::PushExtension));
    for (const auto& t : producers) {
        bool listed = false;
        for (u32 i = 0; i < Rd<u32>(slot19, offsetof(DelayedTasks, extensions.count)) && !listed; ++i) {
            listed = Rd<u64>(Rd<u64>(slot19, offsetof(DelayedTasks, extensions.data)), 8ull * i) == t.ext;
        }
        if (listed) {
            continue;
        }
        // Issue 37: only bit 0x40 (the query order). DelayPrepareTick also sets 0x4 on what it lists, and with it AnimPostPhysics
        // (PostPhysicsJob) skips the post-physics step so DelayAnimPostPhysicsTick runs it late. For a soldier that late step corrects
        // a ragdoll that already simulated this frame: dead soldiers spin or freeze, armour flies off. Its step stays in
        // PostPhysicsTick now (AnimPost in native_physics_delay.cpp skips entries without 0x4).
        *reinterpret_cast<u32*>(t.ext + offsetof(CharacterAnimation, flags)) |= 0x40u; // clearing the list clears these bits
        u64 element = t.ext;
        append(slot19 + offsetof(DelayedTasks, extensions), reinterpret_cast<u64>(&element)); // the engine's own append: grows the array, takes the list's reference
        c_appended.fetch_add(1, std::memory_order_relaxed);
    }
    if (cycle % 6000 == 0) {
        TLG_LOG(CP, Info, "K2 lock list: {} cycles, {} extensions listed by us, {} appends, {} released, {} cycles with the no-list flag", cycle, producers.size(),
                c_appended.load(), c_released.load(), c_skipped_flag.load());
    }
}

} // namespace LockList

} // namespace Core::NativeDraw
