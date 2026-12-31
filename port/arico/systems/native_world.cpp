// SPDX-License-Identifier: GPL-2.0-or-later
// The game world's per-frame tasks done by our code. Written from the engine's code as it stands in the game program (asm and
// decompile read side by side; no decompiler output copied).

#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <utility>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <string>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/guides.h"
#include "arico/binding/allocator.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/events.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/install_dialog.h"
#include "arico/binding/job.h"
#include "arico/binding/modifiers.h"
#include "arico/binding/object_manager.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/play_state.h"
#include "arico/binding/region.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/script.h"
#include "arico/binding/script_stack.h"
#include "arico/binding/spears.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/trico_physics.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/systems/native_effects.h"
#include "arico/frame/native_particles.h"
#include "arico/frame/native_scene_cull.h"
#include "arico/frame/native_scene_draw.h"
#include "arico/systems/native_systems.h"
#include "arico/systems/native_spatial.h"
#include "arico/systems/native_world.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/positions.h"

namespace Core::NativeWorld {
using namespace Core::Binding;
using namespace Core::NativeGuest;
namespace {

std::atomic<u64> gom_runs{0}, gom_queued{0}, gom_objects{0}, gom_moved{0}, gom_expired{0}, region_runs{0}, region_loads{0},
    region_unloads{0}, step_runs{0}, step_jobs{0}, step_gathered[5]{}, event_runs[2]{}, event_handlers[2]{};

/// |now - was| (the engine's blend of the two differences) at or above 1e-5 (Number1EMinus05_12); unordered counts as not moved.
bool Moved(float now, float was) {
    const float d = now - was, back = was - now;
    return (0.f < d ? d : back) >= R<float>(Global(At::Number1EMinus05_12));
}

} // namespace

u64 PS4_SYSV_ABI GameObjectManagerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    gom_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, object_manager));
    // the objects queued since last frame (+ 0x10) filed into their buckets (FileObjectInBucket) and taken off the queue (RemoveQueuedObject), last first
    ArrayLock(m + offsetof(ObjectManager, queued));
    for (s32 i = R<s32>(m + offsetof(ObjectManager, queued.count)) - 1; i >= 0; --i) {
        CallA(At::FileObjectInBucket, m, R<u64>(R<u64>(m + offsetof(ObjectManager, queued)) + 8ull * static_cast<u32>(i)));
        CallA(At::RemoveQueuedObject, m + offsetof(ObjectManager, queued), u64{static_cast<u32>(i)});
        gom_queued.fetch_add(1, std::memory_order_relaxed);
    }
    ArrayUnlock(m + offsetof(ObjectManager, queued));
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    // the 256 name buckets (+ 0x28; node: + 8 its object array, + 0x10 next)
    u32 slot = 0;
    auto next_bucket = [&]() -> u64 {
        while (slot <= 0xff) {
            const u64 n = R<u64>(m + offsetof(ObjectManager, buckets) + 8ull * slot);
            ++slot;
            if (n != 0) {
                return n;
            }
        }
        return 0;
    };
    for (u64 node = next_bucket(); node != 0;) {
        u64 next = R<u64>(node + offsetof(ObjectBucket, next));
        if (next == 0) {
            next = next_bucket();
        }
        const u64 objects = R<u64>(node + offsetof(ObjectBucket, objects));
        for (s32 i = R<s32>(objects + offsetof(GameArray, count)) - 1; i >= 0; --i) {
            const u64 o = R<u64>(R<u64>(objects) + 8ull * static_cast<u32>(i));
            gom_objects.fetch_add(1, std::memory_order_relaxed);
            if (R<u32>(o + offsetof(ManagedObject, references)) == 1 && (R<u8>(o + offsetof(ManagedObject, state_bits)) & 2) != 0) {
                CallA(At::DropManagedObject, m, o); // only the manager holds it: dropped
            } else if (R<u32>(o + offsetof(ManagedObject, filed_name)) != R<u32>(o + offsetof(ManagedObject, group_name))) {
                CallA(At::DropManagedObject, m, o); // renamed: filed again
                CallA(At::FileObjectInBucket, m, o);
            }
            const u64 body = R<u64>(o + offsetof(ManagedObject, owner_node));
            if ((R<u8>(o + offsetof(ManagedObject, motion_bits)) & 1) == 0 && body != 0 && R<u32>(o + offsetof(ManagedObject, active)) != 0) {
                const float x = R<float>(body + offsetof(SceneNode, position)) + R<float>(body + offsetof(SceneNode, rotation[0]));
                const float y = R<float>(body + offsetof(SceneNode, position[1])) + R<float>(body + offsetof(SceneNode, rotation[1]));
                const float z = R<float>(body + offsetof(SceneNode, position[2])) + R<float>(body + offsetof(SceneNode, rotation[2]));
                const u32 w = R<u32>(body + offsetof(SceneNode, position[3]));
                float wf;
                std::memcpy(&wf, &w, 4);
                const bool moved = Moved(x, R<float>(o + offsetof(ManagedObject, last_position))) || Moved(y, R<float>(o + offsetof(ManagedObject, last_position[1]))) || Moved(z, R<float>(o + offsetof(ManagedObject, last_position[2]))) ||
                                   Moved(wf, R<float>(o + offsetof(ManagedObject, last_position[3])));
                W<u32>(o + offsetof(ManagedObject, moved), moved ? 1 : 0);
                W<float>(o + offsetof(ManagedObject, last_position), x);
                W<float>(o + offsetof(ManagedObject, last_position[1]), y);
                W<float>(o + offsetof(ManagedObject, last_position[2]), z);
                W<u32>(o + offsetof(ManagedObject, last_position[3]), w);
                if (moved) {
                    gom_moved.fetch_add(1, std::memory_order_relaxed);
                }
                const float life = R<float>(o + offsetof(ManagedObject, lifetime));
                if (!(0.f >= life)) {
                    const float age = dt + R<float>(o + offsetof(ManagedObject, age));
                    W<float>(o + offsetof(ManagedObject, age), age);
                    if (age > life) {
                        Expire(o);
                        gom_expired.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            } else {
                W<u32>(o + offsetof(ManagedObject, moved), 0);
                W<u32>(o + offsetof(ManagedObject, last_position[3]), 0);
            }
        }
        node = next;
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI RegionTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    region_runs.fetch_add(1, std::memory_order_relaxed);
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(Global(At::RegionRequestLock)));
    u32 tries = 0;
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            break;
        }
        Backoff(tries);
    }
    const u32 read = R<u32>(Global(At::RegionRequestRead));
    const bool any = read != R<u32>(Global(At::RegionRequestWrite));
    u64 region = 0;
    u32 load = 0;
    if (any) {
        const u64 entry = Global(At::RegionRequests) + sizeof(RegionRequest) * (read & 0x7f);
        region = R<u64>(entry);
        load = R<u32>(entry + offsetof(RegionRequest, load));
        W<u32>(Global(At::RegionRequestRead), read + 1);
    }
    u32 held = 1;
    lock.compare_exchange_strong(held, 0);
    if (any) {
        if (load != 0) {
            CallA(At::LoadRegion, region);
            region_loads.fetch_add(1, std::memory_order_relaxed);
        } else {
            CallA(At::UnloadRegion, region);
            region_unloads.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI WorldStep(u64, u64, u64, u64, u64, u64, u64, u64) {
    step_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    // 1: objects with a frame update (class AnimEntityClass, filter HasFrameUpdate) -> one job each (FrameUpdateJob, job vtable FrameUpdateJobFunctions), unless
    // the object is held (+ 0x2b1)
    GatherClass(world + offsetof(World, updated_objects), At::AnimEntityClass, At::HasFrameUpdate);
    step_gathered[0].fetch_add(R<u32>(world + offsetof(World, updated_objects.count)), std::memory_order_relaxed);
    {
        struct alignas(8) Description {
            u64 function;
            u64 zero0;
            u64 zero1;
            u64 zero2;
        } description{Global(At::FrameUpdateJob), 0, 0, 0};
        const u32 n = R<u32>(world + offsetof(World, updated_objects.count));
        const u64 list = R<u64>(world + offsetof(World, updated_objects));
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(list + 8ull * i);
            if (R<u8>(o + offsetof(UpdatedObject, held)) != 0) {
                continue;
            }
            const u64 job = CallA(At::NewJob, reinterpret_cast<u64>(&description));
            W<u64>(job + offsetof(JobRecord, group_id), 0);
            W<u64>(job + offsetof(JobRecord, payload_functions), Global(At::FrameUpdateJobFunctions));
            W<u64>(job + offsetof(JobRecord, payload), o);
            const u64 owner = R<u64>(job + offsetof(JobRecord, group));
            W<u64>(job + offsetof(JobRecord, group_id), owner != 0 ? (u64{R<u32>(owner + offsetof(JobOwner, handle_high))} << 32) | R<u32>(owner + offsetof(JobOwner, handle_low)) : 0);
            SubmitJob(job);
            step_jobs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 2: class CameraResourceClass (filter IsSteppedCamera), each stepped (StepCamera)
    GatherClass(world + offsetof(World, stepped_objects), At::CameraResourceClass, At::IsSteppedCamera);
    step_gathered[1].fetch_add(R<u32>(world + offsetof(World, stepped_objects.count)), std::memory_order_relaxed);
    {
        const u32 n = R<u32>(world + offsetof(World, stepped_objects.count)); // count and list read once, as the engine does
        const u64 list = R<u64>(world + offsetof(World, stepped_objects));
        for (u32 i = 0; i < n; ++i) {
            CallA(At::StepCamera, R<u64>(list + 8ull * i));
        }
    }
    // 3: class LightClass (filter IsCarriedLight): + 0x240 carried to + 0x238
    GatherClass(world + offsetof(World, carried_objects), At::LightClass, At::IsCarriedLight);
    step_gathered[2].fetch_add(R<u32>(world + offsetof(World, carried_objects.count)), std::memory_order_relaxed);
    {
        const u32 n = R<u32>(world + offsetof(World, carried_objects.count));
        const u64 list = R<u64>(world + offsetof(World, carried_objects));
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(list + 8ull * i);
            W<u32>(o + offsetof(CarriedObject, carried_value), R<u32>(o + offsetof(CarriedObject, value)));
        }
    }
    // 4, 5: classes WorldGatheredClass (filter IsGatheredObject) and ForceFieldClass (filter IsForceField) gathered for later readers
    GatherClass(world + offsetof(World, gathered_objects_a), At::WorldGatheredClass, At::IsGatheredObject);
    step_gathered[3].fetch_add(R<u32>(world + offsetof(World, gathered_objects_a.count)), std::memory_order_relaxed);
    GatherClass(world + offsetof(World, force_fields), At::ForceFieldClass, At::IsForceField);
    step_gathered[4].fetch_add(R<u32>(world + offsetof(World, force_fields.count)), std::memory_order_relaxed);
    // then every object of class SkinnedClass visited (VisitSkinnedObject)
    CallA(At::VisitAll, R<u64>(Global(At::SkinnedClass)), Global(At::VisitSkinnedObject), u64{0});
    return 1ull << 63;
}

namespace {

std::atomic<u64> transform_runs{0}, transform_attach{0}, transform_nodes{0}, transform_jobs{0};
} // namespace

u64 PS4_SYSV_ABI WorldTransform(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:WorldTransform (WorldTransformRelease on the world)
    transform_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    // the queued attachments (+ 0x8338, 0x18 bytes each: target + 0, object + 8, bone + 0x10): attached by class, then the queue emptied
    if (R<u32>(world + offsetof(World, attachments.count)) != 0) {
        const u64 queue = world + offsetof(World, attachments);
        ArrayLock(queue);
        const u32 n = R<u32>(world + offsetof(World, attachments.count));
        const u64 data = R<u64>(queue);
        for (u32 i = 0; i < n; ++i) {
            const u64 e = data + sizeof(Attachment) * i;
            const u64 o = R<u64>(e + offsetof(Attachment, object));
            if (IsClass(o, At::NamedClass)) {
                CallA(At::CameraSetUp, o, R<u64>(e), u64{R<u32>(e + offsetof(Attachment, bone))});
            } else if (IsClass(o, At::AttachmentTargetClass)) {
                const u64 target = R<u64>(e);
                CallA(At::WorldWriteLock, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(target, offsetof(SceneNodeFunctions, attach)))(target, o);
                WorldWriteUnlock();
            }
            transform_attach.fetch_add(1, std::memory_order_relaxed);
        }
        u64 counts = R<u64>(world + offsetof(World, attachments.count));
        for (u32 i = 0; i < static_cast<u32>(counts);) {
            CallA(At::StepAttachment, R<u64>(queue) + sizeof(Attachment) * i);
            counts = R<u64>(world + offsetof(World, attachments.count));
            ++i;
        }
        W<u32>(world + offsetof(World, attachments.count), 0);
        if ((counts >> 32) != 0) {
            W<u32>(world + offsetof(World, attachments.capacity), 0);
            const u64 old = R<u64>(queue);
            u64 fresh;
            if (old != 0) {
                const u64 a = AllocatorAt(AllocatorIndexOf(old));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, old, 0, 8, 1);
            } else {
                const u64 a = AllocatorAt(R<u32>(world + offsetof(World, attachments.allocator)));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, 0, 8, 1);
            }
            W<u64>(queue, fresh);
        }
        ArrayUnlock(queue);
    }
    WorldReadLock(world);
    W<u32>(world + offsetof(World, transforms_done), static_cast<u32>(CallA(At::RefreshDirtyTransforms, world)));
    if (NewEngine::Has(NewEngine::Part::Places)) { // new engine: the flat list, only what changed
        const s32 changed = static_cast<s32>(NewEngine::Positions::Places(world));
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(World, transforms_done))).fetch_add(changed);
        WorldReadUnlock(world);
        return 1ull << 63;
    }
    // the transform roots (+ 0x40): small trees whole; a big root (+ 0x28 above 1000 nodes) split into its children, its own node done here
    std::vector<u64> nodes;
    nodes.reserve(0x200);
    {
        const u32 n = R<u32>(world + offsetof(World, roots.count));
        const u64 roots = R<u64>(world + offsetof(World, roots));
        for (u32 i = 0; i < n; ++i) {
            const u64 root = R<u64>(roots + 8ull * i);
            if (R<u32>(root + offsetof(SceneNode, node_count)) < 0x3e9) {
                nodes.push_back(root);
                continue;
            }
            const u32 kids = R<u32>(root + offsetof(SceneNode, children.count));
            const u64 kid_list = R<u64>(root + offsetof(SceneNode, children));
            for (u32 k = 0; k < kids; ++k) {
                nodes.push_back(R<u64>(kid_list + 8ull * k));
            }
            const u64 w = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
            WorldReadLock(w);
            CallA(At::SyncNodeTransform, root);
            WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        }
    }
    // smallest first (the engine's qsort with its comparer: node count + 0x28), so the order matches the engine's
    CallA(At::Sort, reinterpret_cast<u64>(nodes.data()), u64{static_cast<u32>(nodes.size())}, u64{8}, Global(At::CompareNodeCounts));
    transform_nodes.fetch_add(nodes.size(), std::memory_order_relaxed);
    struct alignas(8) Description {
        u64 function, zero0, zero1, zero2;
    } description{Global(At::RefreshRootJob), 0, 0, 0};
    const u64 total = world + offsetof(World, transforms_done);
    for (const u64 node : nodes) {
        if (R<u32>(node + offsetof(SceneNode, node_count)) < 6) {
            // a tree of under 6 nodes: done here, its count added
            const u64 w = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
            WorldReadLock(w);
            const s32 done = static_cast<s32>(CallA(At::Refresh, node));
            WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(total)).fetch_add(done);
            continue;
        }
        const u64 job = CallA(At::NewJob, reinterpret_cast<u64>(&description));
        W<u64>(job + offsetof(JobRecord, group_id), 0);
        W<u64>(job + offsetof(JobRecord, payload_functions), Global(At::NodeRefreshJobFunctions));
        W<u64>(job + offsetof(JobRecord, payload), total);
        W<u64>(job + offsetof(JobRecord, payload[1]), node);
        const u64 owner = R<u64>(job + offsetof(JobRecord, group));
        W<u64>(job + offsetof(JobRecord, group_id), owner != 0 ? (u64{R<u32>(owner + offsetof(JobOwner, handle_high))} << 32) | R<u32>(owner + offsetof(JobOwner, handle_low)) : 0);
        SubmitJob(job);
        transform_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    WorldReadUnlock(world);
    return 1ull << 63;
}

namespace {
std::atomic<u64> volume_runs{0}, volume_nodes{0}, volume_big{0}, volume_pending{0};
void WaitUntil(auto done) {
    u32 tries = 0;
    while (!done()) {
        Backoff(tries);
    }
}
} // namespace

u64 PS4_SYSV_ABI WorldVolumes(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:WorldVolumes (on the world)
    volume_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    WorldReadLock(world);
    W<u32>(world + offsetof(World, shown), ~(R<u32>(world + offsetof(World, state_bits)) >> 9) & 1);
    const bool listed = NewEngine::Has(NewEngine::Part::Places); // new engine: the flat list, only what changed
    if (listed) {
        W<u32>(world + offsetof(World, node_count), NewEngine::Positions::Boxes(world));
        WorldReadUnlock(world);
    }
    // the trees to update: small roots whole, big roots (over 1000 nodes) by their children; each held while listed
    std::vector<u64> nodes, big;
    nodes.reserve(0x200);
    if (!listed) {
        const u32 n = R<u32>(world + offsetof(World, roots.count));
        const u64 roots = R<u64>(world + offsetof(World, roots));
        for (u32 i = 0; i < n; ++i) {
            const u64 root = R<u64>(roots + 8ull * i);
            if (R<u32>(root + offsetof(SceneNode, node_count)) < 0x3e9) {
                AddRef(root);
                nodes.push_back(root);
                continue;
            }
            const u32 kids = R<u32>(root + offsetof(SceneNode, children.count));
            const u64 kid_list = R<u64>(root + offsetof(SceneNode, children));
            for (u32 k = 0; k < kids; ++k) {
                const u64 kid = R<u64>(kid_list + 8ull * k);
                AddRef(kid);
                nodes.push_back(kid);
            }
            AddRef(root);
            big.push_back(root);
            // the big root's "visible" flag (+ 0x21c): from its own bits (+ 0x24 & 0x600), else from its parent (+ 0x38: its flag, or the
            // match of this root's region + 0x218 with the parent's + 0x220)
            if ((R<u32>(root + offsetof(SceneNode, state_flags)) & 0x600) != 0) {
                W<u32>(root + offsetof(SceneNode, shown), ~(R<u32>(root + offsetof(SceneNode, state_flags)) >> 9) & 1);
            } else if (const u64 parent = R<u64>(root + offsetof(SceneNode, parent)); parent != 0) {
                const s32 region = R<s32>(parent + offsetof(SceneNode, shown_region));
                W<u32>(root + offsetof(SceneNode, shown), region == -1 ? R<u32>(parent + offsetof(SceneNode, shown)) : (R<s32>(root + offsetof(SceneNode, region)) == region ? 1u : 0u));
            }
        }
    }
    volume_nodes.fetch_add(nodes.size(), std::memory_order_relaxed);
    volume_big.fetch_add(big.size(), std::memory_order_relaxed);
    struct alignas(8) Description {
        u64 function, zero0, group, zero2;
    } description{Global(At::RefreshTreesJob), 0, 0, 0};
    if (!listed) {
        // three helper jobs (RefreshTreesJob) and this thread take trees from the back of the list (RefreshNodeTree(node, 0)), counts summed
        struct alignas(8) Shared {
            u64 data;
        } shared{reinterpret_cast<u64>(nodes.data())};
        alignas(4) s32 remaining = static_cast<s32>(nodes.size()), done = -1, started = -1, sum = 0;
        for (int j = 0; j < 3; ++j) {
            const u64 job = CallA(At::NewJob, reinterpret_cast<u64>(&description));
            W<u64>(job + offsetof(JobRecord, group_id), 0);
            W<u64>(job + offsetof(JobRecord, payload_functions), Global(At::WorldSharedJobFunctions));
            W<u64>(job + offsetof(JobRecord, payload), reinterpret_cast<u64>(&shared));
            W<u64>(job + offsetof(JobRecord, payload[1]), reinterpret_cast<u64>(&remaining));
            W<u64>(job + offsetof(JobRecord, payload[2]), reinterpret_cast<u64>(&done));
            W<u64>(job + offsetof(JobRecord, payload[3]), reinterpret_cast<u64>(&started));
            W<u64>(job + offsetof(JobRecord, payload[4]), reinterpret_cast<u64>(&sum));
            const u64 owner = R<u64>(job + offsetof(JobRecord, group));
            W<u64>(job + offsetof(JobRecord, group_id), owner != 0 ? (u64{R<u32>(owner + offsetof(JobOwner, handle_high))} << 32) | R<u32>(owner + offsetof(JobOwner, handle_low)) : 0);
            SubmitJob(job);
        }
        std::atomic_ref<s32> remaining_ref(remaining), done_ref(done), started_ref(started), sum_ref(sum);
        started_ref.fetch_add(1);
        for (s32 i; (i = remaining_ref.fetch_sub(1)) > 0;) {
            sum_ref.fetch_add(static_cast<s32>(CallA(At::RefreshNodeTree, nodes[static_cast<u32>(i) - 1], u64{0})));
        }
        done_ref.fetch_add(1);
        if (started_ref.load() != 0) {
            WaitUntil([&] { return done_ref.load() == started_ref.load(); });
        }
        WorldReadUnlock(world);
        WaitUntil([&] { return done_ref.load() == 3; });
        W<u32>(world + offsetof(World, node_count), static_cast<u32>(sum_ref.load()) + static_cast<u32>(big.size()));
        // the big roots' own nodes (RefreshNodeTree(root, 1))
        for (const u64 root : big) {
            AddRef(root);
            CallA(At::RefreshNodeTree, root, u64{1});
            Release(root);
        }
    }
    // the pending ring (+ 0x328, 4096 counted entries; read + 0x8328, write + 0x832c, lock + 0x8330): under the world write lock each taken
    // and finished by class (NamedClass: EndHeldObject; AttachmentTargetClass: the end of life EmitterDetach)
    const u64 ring_lock = world + offsetof(World, pending_lock);
    SpinLock(ring_lock);
    const bool pending = R<u32>(world + offsetof(World, pending_read)) != R<u32>(world + offsetof(World, pending_written));
    SpinUnlock(ring_lock);
    if (pending) {
        CallA(At::WorldWriteLock, world);
        u64 held = 0;
        for (;;) {
            SpinLock(ring_lock);
            if (R<u32>(world + offsetof(World, pending_read)) == R<u32>(world + offsetof(World, pending_written))) {
                SpinUnlock(ring_lock);
                break;
            }
            const u32 slot = R<u32>(world + offsetof(World, pending_read)) & 0xfff;
            const u64 entry = R<u64>(world + offsetof(World, pending) + 8ull * slot);
            if (entry != held) {
                AddRef(entry);
                Release(held);
            }
            held = entry;
            W<u32>(world + offsetof(World, pending_read), R<u32>(world + offsetof(World, pending_read)) + 1);
            if (const u64 o = R<u64>(world + offsetof(World, pending) + 8ull * slot); o != 0) {
                W<u64>(world + offsetof(World, pending) + 8ull * slot, 0);
                Release(o);
            }
            SpinUnlock(ring_lock);
            volume_pending.fetch_add(1, std::memory_order_relaxed);
            if (IsClass(held, At::NamedClass)) {
                CallA(At::EndHeldObject, held);
            } else if (IsClass(held, At::AttachmentTargetClass)) {
                CallA(At::EmitterDetach, held);
            }
        }
        if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(World, write_depth))).fetch_sub(1) == 1) {
            W<u64>(world + offsetof(World, writer_thread), 0);
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + offsetof(World, readers))).store(0);
        }
        ClassUnlock();
        const u64 last = held;
        held = 0;
        Release(last);
    }
    if (description.group != 0) {
        CallA(At::ReleaseGroup, R<u64>(Global(At::JobSystem)), description.group);
        description.group = 0;
    }
    for (u64& o : nodes) {
        const u64 x = o;
        o = 0;
        Release(x);
    }
    for (u64& o : big) {
        const u64 x = o;
        o = 0;
        Release(x);
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> sweep_runs{0}, sweep_dropped{0};
} // namespace

u64 PS4_SYSV_ABI AllocatorSweep(u64 classes_held, u64, u64, u64, u64, u64, u64, u64) {
    // FrameEvents (edi: the caller holds the class lock): allocators only the table holds (refs 1) are dropped from the table
    // (Allocators, top index HighestAllocatorIndex); their index is freed for reuse unless the frame keeps it
    sweep_runs.fetch_add(1, std::memory_order_relaxed);
    const bool lock_classes = static_cast<u32>(classes_held) == 0;
    if (lock_classes) {
        ClassLock();
    }
    SpinLock(Global(At::AllocatorTableLock));
    for (s64 i = R<s32>(Global(At::HighestAllocatorIndex)); i >= 0; --i) {
        const u64 slot = Global(At::Allocators) + 8ull * static_cast<u64>(i);
        const u64 a = R<u64>(slot);
        if (a == 0 || R<u32>(a + offsetof(HeapAllocator, references)) != 1) {
            continue;
        }
        if (static_cast<s32>(i) == R<s32>(Global(At::HighestAllocatorIndex))) {
            W<s32>(Global(At::HighestAllocatorIndex), static_cast<s32>(i) - 1);
        }
        const s32 index = R<s32>(a + offsetof(HeapAllocator, table_index));
        const u64 app = R<u64>(Global(At::App));
        const bool keep = app != 0 && R<u32>(app + offsetof(GameApp, option_mode)) == 1 && (R<u8>(Global(At::HeapsMade)) & 1) != 0 &&
                          index < R<s32>(Global(At::AllocatorsMade)) && R<u32>(app + offsetof(GameApp, keep_allocators)) != 0;
        if (!keep) {
            W<s32>(a + offsetof(HeapAllocator, table_index), -1);
            if (R<u64>(ThreadAllocatorPlace()) == a) {
                W<u64>(ThreadAllocatorPlace(), 0);
            }
            const s32 low = R<s32>(Global(At::AllocatorSearchStart));
            W<s32>(Global(At::AllocatorSearchStart), low <= index ? low : index);
            W<s32>(Global(At::AllocatorsRegistered), R<s32>(Global(At::AllocatorsRegistered)) - 1);
        }
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(0));
        sweep_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::AllocatorTableLock))).store(0);
    if (lock_classes) {
        ClassUnlock();
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> event_task_runs{0}, event_added{0}, event_dropped{0};
/// The event lists' link (+ 0x38 next, + 0x40 the address that points at this node).
void EventUnlink(u64 node) {
    const u64 next = R<u64>(node + offsetof(EventHandler, next));
    if (next != 0) {
        W<u64>(next + offsetof(EventHandler, back_link), R<u64>(node + offsetof(EventHandler, back_link)));
    }
    if (const u64 back = R<u64>(node + offsetof(EventHandler, back_link)); back != 0) {
        W<u64>(back, R<u64>(node + offsetof(EventHandler, next)));
    }
    W<u64>(node + offsetof(EventHandler, next), 0);
    W<u64>(node + offsetof(EventHandler, back_link), 0);
}
void EventPushFront(u64 head_at, u64 node) {
    if (const u64 first = R<u64>(head_at); first != 0) {
        W<u64>(first + offsetof(EventHandler, back_link), node + offsetof(EventHandler, next));
    }
    W<u64>(node + offsetof(EventHandler, next), R<u64>(head_at));
    W<u64>(node + offsetof(EventHandler, back_link), head_at);
    W<u64>(head_at, node);
}
} // namespace

// A13 rest (2026-11-30): TLG_VKB_EVENT_VERIFY=1 checks the three event tasks against the engine's on the same state: our model of the bookkeeping (phase 0:
// dropped / new / live lists and the handler array) and of which handlers run in which order is worked out first, then the engine's task runs (its
// handler runs still reach our RunEventHandler, which records them), then the array, both lists and the run order are compared.
namespace {
thread_local std::vector<u64>* event_record = nullptr;
std::atomic<u64> ev_same{0}, ev_differ{0}, ev_runs_checked{0};
std::mutex ev_lock;
std::string ev_first;
bool EventVerifyOn() {
    static const bool on = Core::Diag::On("TLG_VKB_EVENT_VERIFY", false, Core::Diag::Off::NotOne);
    return on;
}
std::vector<u64> Chain(u64 head_at) {
    std::vector<u64> out;
    for (u64 n = R<u64>(head_at); n != 0 && out.size() < 100000; n = R<u64>(n + offsetof(EventHandler, next))) {
        out.push_back(n);
    }
    return out;
}
u64 VerifyEventPhase(u32 phase, const char* hook, u64 a0, u64 a1) {
    const u64 mgr = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, event_manager));
    std::vector<u64> array, live, dropped;
    for (u32 i = 0; i < R<u32>(mgr + offsetof(EventManager, handlers.objects.count)); ++i) {
        array.push_back(R<u64>(R<u64>(mgr + offsetof(EventManager, handlers.objects)) + 8ull * i));
    }
    const bool books = phase == 0;
    if (books) { // the model of the bookkeeping (references + 8 read now)
        live = Chain(mgr + offsetof(EventManager, handlers.live));
        const auto front = [](std::vector<u64>& list, u64 node) { list.insert(list.begin(), node); };
        const auto unlink = [](std::vector<u64>& list, u64 node) { std::erase(list, node); };
        for (const u64 node : Chain(mgr + offsetof(EventManager, handlers.dropped))) {
            if (R<u32>(node + offsetof(EventHandler, references)) != 1) {
                front(live, node);
                array.push_back(node);
            }
        }
        for (const u64 node : Chain(mgr + offsetof(EventManager, handlers))) {
            if (R<u32>(node + offsetof(EventHandler, references)) == 1) {
                front(dropped, node);
            } else {
                front(live, node);
                array.push_back(node);
            }
        }
        for (size_t i = 0; i < array.size(); ++i) {
            if (R<u32>(array[i] + offsetof(EventHandler, references)) != 1) {
                continue;
            }
            unlink(live, array[i]);
            front(dropped, array[i]);
            array[i] = array.back();
            array.pop_back();
            --i;
        }
    }
    std::vector<u64> expected_runs;
    for (const u64 h : array) {
        if (R<u32>(h + offsetof(EventHandler, phase)) == phase) {
            expected_runs.push_back(h);
        }
    }
    std::vector<u64> runs;
    event_record = &runs;
    const u64 original = GuestHooks::OriginalEntry(hook);
    reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(original)(a0, a1);
    event_record = nullptr;
    std::vector<u64> after;
    for (u32 i = 0; i < R<u32>(mgr + offsetof(EventManager, handlers.objects.count)); ++i) {
        after.push_back(R<u64>(R<u64>(mgr + offsetof(EventManager, handlers.objects)) + 8ull * i));
    }
    std::string why;
    if (after != array) {
        why = fmt::format("phase {} array engine {} ours {}", phase, after.size(), array.size());
    } else if (books && Chain(mgr + offsetof(EventManager, handlers.live)) != live) {
        why = fmt::format("phase 0 live list engine {} ours {}", Chain(mgr + offsetof(EventManager, handlers.live)).size(), live.size());
    } else if (books && Chain(mgr + offsetof(EventManager, handlers.dropped)) != dropped) {
        why = fmt::format("phase 0 dropped list engine {} ours {}", Chain(mgr + offsetof(EventManager, handlers.dropped)).size(), dropped.size());
    } else if (runs != expected_runs) {
        why = fmt::format("phase {} runs engine {} ours {}", phase, runs.size(), expected_runs.size());
    }
    (why.empty() ? ev_same : ev_differ).fetch_add(1, std::memory_order_relaxed);
    ev_runs_checked.fetch_add(runs.size(), std::memory_order_relaxed);
    if (!why.empty()) {
        std::scoped_lock lock(ev_lock);
        if (ev_first.empty()) {
            ev_first = why;
        }
    }
    return 1ull << 63;
}
} // namespace

u64 PS4_SYSV_ABI EventTask(u64 a0, u64 a1, u64, u64, u64, u64, u64, u64) {
    // Task:Event (with event manager, phase 0)
    if (EventVerifyOn()) {
        return VerifyEventPhase(0, "WorldEvent", a0, a1);
    }
    event_task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 mgr = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, event_manager));
    // the manager's recursive lock (mutex + 0, owner + 8, depth + 0x10)
    if (const u64 self = CallA(At::ThreadSelf); R<u64>(mgr + offsetof(EventManager, lock_owner)) != self) {
        CallA(At::MutexLock, mgr);
        W<u64>(mgr + offsetof(EventManager, lock_owner), self);
    }
    W<s32>(mgr + offsetof(EventManager, lock_depth), R<s32>(mgr + offsetof(EventManager, lock_depth)) + 1);
    const u64 active = mgr + offsetof(EventManager, handlers.objects); // the handler array; lists: + 0x18 new, + 0x20 dropped, + 0x28 live
    ArrayLock(active);
    // the dropped list: handlers only the manager holds end (their sounds released, ReleaseEventSounds, once per count); the rest live again
    const u64 sounds = R<u64>(Global(At::EventRegistry));
    for (u64 node = R<u64>(mgr + offsetof(EventManager, handlers.dropped)); node != 0;) {
        const u64 next = R<u64>(node + offsetof(EventHandler, next));
        EventUnlink(node);
        if (R<u32>(node + offsetof(EventHandler, references)) == 1) {
            const u64 held_at = node + offsetof(EventHandler, source);
            if (const u64 held = R<u64>(held_at); held != 0 && R<u32>(held + offsetof(EventSource, subscription_count)) != 0) {
                for (s32 i = R<s32>(held + offsetof(EventSource, subscription_count)) - 1; i >= 0; --i) {
                    const u64 e = R<u64>(R<u64>(held_at) + offsetof(EventSource, subscriptions)) + sizeof(EventSubscription) * static_cast<u32>(i);
                    for (u32 k = R<u32>(e + offsetof(EventSubscription, count)); k != 0; --k) {
                        CallA(At::ReleaseEventSounds, sounds, e, e + offsetof(EventSubscription, target_name), held_at);
                    }
                }
            }
            Release(node);
            event_dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            EventPushFront(mgr + offsetof(EventManager, handlers.live), node);
            ArrayPush8(active, node);
        }
        node = next;
    }
    // the new list (under its own lock + 0x4c): live unless only the manager holds it
    SpinLock(mgr + offsetof(EventManager, handlers.fresh_lock));
    for (u64 node = R<u64>(mgr + offsetof(EventManager, handlers)); node != 0;) {
        const u64 next = R<u64>(node + offsetof(EventHandler, next));
        EventUnlink(node);
        if (R<u32>(node + offsetof(EventHandler, references)) == 1) {
            EventPushFront(mgr + offsetof(EventManager, handlers.dropped), node);
        } else {
            EventPushFront(mgr + offsetof(EventManager, handlers.live), node);
            ArrayPush8(active, node);
            event_added.fetch_add(1, std::memory_order_relaxed);
        }
        node = next;
    }
    SpinUnlock(mgr + offsetof(EventManager, handlers.fresh_lock));
    // live handlers only the manager holds move to the dropped list (swap with the last)
    u32 n = R<u32>(mgr + offsetof(EventManager, handlers.objects.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 node = R<u64>(R<u64>(active) + 8ull * i);
        if (R<u32>(node + offsetof(EventHandler, references)) != 1) {
            continue;
        }
        EventUnlink(node);
        EventPushFront(mgr + offsetof(EventManager, handlers.dropped), node);
        if (const u32 count = R<u32>(mgr + offsetof(EventManager, handlers.objects.count)); count - 1 > i) {
            W<u64>(R<u64>(active) + 8ull * i, R<u64>(R<u64>(active) + 8ull * (count - 1)));
        }
        W<u32>(mgr + offsetof(EventManager, handlers.objects.count), R<u32>(mgr + offsetof(EventManager, handlers.objects.count)) - 1);
        --n;
        --i;
    }
    W<u32>(mgr + offsetof(EventManager, handlers.live_count), R<u32>(mgr + offsetof(EventManager, handlers.objects.count)));
    ArrayUnlock(active);
    W<s32>(mgr + offsetof(EventManager, lock_depth), R<s32>(mgr + offsetof(EventManager, lock_depth)) - 1);
    if (R<s32>(mgr + offsetof(EventManager, lock_depth)) == 0) {
        W<u64>(mgr + offsetof(EventManager, lock_owner), 0);
        CallA(At::MutexUnlock, mgr);
    }
    // the phase-0 handlers run (RunEventHandler)
    for (u32 i = 0, count = R<u32>(mgr + offsetof(EventManager, handlers.objects.count)); i < count; ++i) {
        const u64 h = R<u64>(R<u64>(mgr + offsetof(EventManager, handlers.objects)) + 8ull * i);
        if (R<u32>(h + offsetof(EventHandler, phase)) == 0) {
            CallA(At::RunEventHandler, h);
        }
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> modifier_runs{0}, modifier_items{0}, modifier_moves{0};
} // namespace

u64 PS4_SYSV_ABI ModifierTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:Modifier (on the modifier manager, app + 0xf8)
    modifier_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, modifier_manager));
    const auto release = [](u64 node) { Release(node); };
    const auto none = [](u64) {};
    // the modifiers (new + 0x120, dropped + 0x128, live + 0x130, array + 0x138; link + 0x28)
    ArrayLock(m + offsetof(ModifierManager, modifiers.objects));
    Settle(m, ListSet{offsetof(ModifierManager, modifiers.fresh), offsetof(ModifierManager, modifiers.dropped), offsetof(ModifierManager, modifiers.live), offsetof(ModifierManager, modifiers.objects), offsetof(ModifierManager, modifiers.fresh_lock), offsetof(Modifier, next)}, release, none);
    W<u32>(m + offsetof(ModifierManager, modifiers.live_count), R<u32>(m + offsetof(ModifierManager, modifiers.objects.count)));
    ArrayUnlock(m + offsetof(ModifierManager, modifiers.objects));
    // the stepped objects (new + 0x158, dropped + 0x160, live + 0x168, array + 0x170): told when they leave (vtable + 0x78)
    ArrayLock(m + offsetof(ModifierManager, stepped_objects.objects));
    Settle(m, ListSet{offsetof(ModifierManager, stepped_objects.fresh), offsetof(ModifierManager, stepped_objects.dropped), offsetof(ModifierManager, stepped_objects.live), offsetof(ModifierManager, stepped_objects.objects), offsetof(ModifierManager, stepped_objects.fresh_lock), offsetof(SteppedObject, next)}, release, [](u64 node) { VcallVoid(node, offsetof(SteppedObjectFunctions, taken_out)); });
    W<u32>(m + offsetof(ModifierManager, stepped_objects.live_count), R<u32>(m + offsetof(ModifierManager, stepped_objects.objects.count)));
    ArrayUnlock(m + offsetof(ModifierManager, stepped_objects.objects));
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    for (u64 a = R<u64>(m + offsetof(ModifierManager, modifiers.live)); a != 0; a = R<u64>(a + offsetof(Modifier, next))) {
        VcallVoid(a, offsetof(ModifierFunctions, begin)); // begin
        SpinLock(a + offsetof(Modifier, lock));
        // the modifier's entries (new + 0x38, dropped + 0x40, live + 0x48, array + 0x50; link + 0x38)
        ArrayLock(a + offsetof(Modifier, entries.objects));
        const bool moved = Settle(a, ListSet{offsetof(Modifier, entries.fresh), offsetof(Modifier, entries.dropped), offsetof(Modifier, entries.live), offsetof(Modifier, entries.objects), offsetof(Modifier, entries.fresh_lock), offsetof(ModifierEntry, next)}, release, none);
        W<u32>(a + offsetof(Modifier, entries.live_count), R<u32>(a + offsetof(Modifier, entries.objects.count)));
        ArrayUnlock(a + offsetof(Modifier, entries.objects));
        if (moved) {
            VcallVoid(a, offsetof(ModifierFunctions, entries_changed)); // its entries changed
            modifier_moves.fetch_add(1, std::memory_order_relaxed);
        }
        // each entry by its request (+ 0x4c: 3 leave, 2 enter, 1 check) while it is on (+ 0x30) with a target (+ 0x50), then stepped
        const u32 n = R<u32>(a + offsetof(Modifier, entries.objects.count));
        const u64 entries = R<u64>(a + offsetof(Modifier, entries.objects));
        for (u32 i = 0; i < n; ++i) {
            const u64 e = R<u64>(entries + 8ull * i);
            const s32 request = R<s32>(e + offsetof(ModifierEntry, request));
            const bool active = R<u32>(e + offsetof(ModifierEntry, target)) != 0 && R<u32>(e + offsetof(ModifierEntry, active)) != 0;
            if (request == 3) {
                if (active) {
                    VcallVoid(e, offsetof(ModifierEntryFunctions, leave));
                }
            } else if (request == 2) {
                if (active) {
                    VcallVoid(e, offsetof(ModifierEntryFunctions, enter));
                }
            } else if (request == 1 && !active &&
                       static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(e, offsetof(ModifierEntryFunctions, applies)))(e)) == 0) {
                continue;
            }
            W<u32>(e + offsetof(ModifierEntry, request), 0);
            if (R<u32>(e + offsetof(ModifierEntry, active)) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(e, offsetof(ModifierEntryFunctions, step)))(e, dt);
            }
            modifier_items.fetch_add(1, std::memory_order_relaxed);
        }
        VcallVoid(a, offsetof(ModifierFunctions, end)); // end
        SpinUnlock(a + offsetof(Modifier, lock));
    }
    for (u64 b = R<u64>(m + offsetof(ModifierManager, stepped_objects.live)); b != 0; b = R<u64>(b + offsetof(SteppedObject, next))) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(b, offsetof(SteppedObjectFunctions, step)))(b, dt);
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> drain_runs{0}, drain_released{0}, drain_full{0};
/// One object taken from the deferred-delete ring (DeferredDeleteRing, 65536 entries; read DeferredDeleteRead, write DeferredDeleteWrite, lock DeferredDeleteLock).
bool TakeDeferred(u64& object) {
    SpinLock(Global(At::DeferredDeleteLock));
    const u32 read = R<u32>(Global(At::DeferredDeleteRead));
    const bool any = read != R<u32>(Global(At::DeferredDeleteWrite));
    if (any) {
        object = R<u64>(Global(At::DeferredDeleteRing) + 8ull * (read & 0xffff));
        W<u32>(Global(At::DeferredDeleteRead), read + 1);
    }
    SpinUnlock(Global(At::DeferredDeleteLock));
    return any;
}
} // namespace

u64 PS4_SYSV_ABI DeferredDrain(u64 budget_us, u64, u64, u64, u64, u64, u64, u64) {
    // WorldStep (edi: time budget in microseconds), run by the main loop: objects whose last reference went on a thread that may not
    // destroy (DeferredDelete) are released here, on a thread marked as one that may (TCB - 0x48); returns how many are left
    drain_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 tcb = GuestTcb();
    SetThreadDestroys(tcb, true);
    const u64 ticks = u64{static_cast<u32>(budget_us)} * CallA(At::LibCounterFrequency); // budget x counter frequency
    const u64 start = CallA(At::LibCounterValue);
    if (ticks < 1000000 || R<u32>(Global(At::HeldObjectsWaiting)) != 0) {
        // no budget (or held objects waiting): everything, then the held list (HeldObjects, lock HeldObjectsLock) released and freed
        drain_full.fetch_add(1, std::memory_order_relaxed);
        for (u64 o = 0; TakeDeferred(o);) {
            Release(o);
            drain_released.fetch_add(1, std::memory_order_relaxed);
        }
        SpinLock(Global(At::HeldObjectsLock));
        const u32 n = R<u32>(Global(At::HeldObjectsWaiting));
        const u64 held = R<u64>(Global(At::HeldObjects));
        for (u32 i = 0; i < n; ++i) {
            Release(R<u64>(held + 8ull * i));
        }
        W<u32>(Global(At::HeldObjectsWaiting), 0);
        FreeBlock(R<u64>(Global(At::HeldObjects)));
        W<u64>(Global(At::HeldObjects), 0);
        W<u32>(Global(At::HeldObjectCount), 0);
        SpinUnlock(Global(At::HeldObjectsLock));
    } else {
        const u64 limit = ticks / 1000000;
        while (CallA(At::LibCounterValue) - start < limit) {
            u64 o = 0;
            if (!TakeDeferred(o)) {
                break;
            }
            Release(o);
            drain_released.fetch_add(1, std::memory_order_relaxed);
        }
    }
    SetThreadDestroys(tcb, false);
    SpinLock(Global(At::DeferredDeleteLock));
    const u32 left = R<u32>(Global(At::DeferredDeleteWrite)) - R<u32>(Global(At::DeferredDeleteRead));
    SpinUnlock(Global(At::DeferredDeleteLock));
    return (1ull << 63) | left;
}

// ---- the event handler run (RunEventHandler), called by the three event phases ----
namespace {
std::atomic<u64> handler_runs{0}, handler_events{0}, handler_actions[6]{};

/// The event registry's callback for an action id (16 chains at registry + 0x870; node: id + 0, function + 8, next + 0x10). The first node
/// with the id answers, with or without a function.
u64 EventCallback(u32 id) {
    for (u64 n = R<u64>(R<u64>(Global(At::EventRegistry)) + offsetof(EventHub, handler_chains) + 8ull * (id & 0xf)); n != 0; n = R<u64>(n + offsetof(EventHandlerNode, next))) {
        if (R<u32>(n) == id) {
            return R<u64>(n + offsetof(EventHandlerNode, function));
        }
    }
    return 0;
}

// Havok Script (Lua) entry points the engine calls; its stack top is state + 0x48, base + 0x50, 16-byte values (tag + 0, value + 8)
struct LuaValue {
    u64 tag;
    u64 value;
};
void LuaLock() {
    const u64 o = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager));
    if (const u64 self = CallA(At::ThreadSelf); R<u64>(o + offsetof(ScriptManager, lock_owner)) != self) {
        CallA(At::MutexLock, o + offsetof(ScriptManager, mutex));
        W<u64>(o + offsetof(ScriptManager, lock_owner), self);
    }
    W<s32>(o + offsetof(ScriptManager, lock_depth), R<s32>(o + offsetof(ScriptManager, lock_depth)) + 1);
}
void LuaUnlock() {
    const u64 o = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager));
    W<s32>(o + offsetof(ScriptManager, lock_depth), R<s32>(o + offsetof(ScriptManager, lock_depth)) - 1);
    if (R<s32>(o + offsetof(ScriptManager, lock_depth)) == 0) {
        W<u64>(o + offsetof(ScriptManager, lock_owner), 0);
        CallA(At::MutexUnlock, o + offsetof(ScriptManager, mutex));
    }
}
u64 LuaState() {
    const u64 holder = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager)) + offsetof(ScriptManager, vm_holder));
    return holder != 0 ? R<u64>(holder + offsetof(VmHolder, state)) : 0;
}
/// The Lua global named like "a.b.c" looked up segment by segment (each table lookup left on the stack); true when it ends on a function.
bool LuaFindFunction(u64 L, u32 name) {
    char text[0x400];
    std::strncpy(text, NameTextOf(name), 0x3ff);
    text[0x3ff] = 0;
    char* segment = text;
    for (;;) {
        char* dot = std::strchr(segment, '.');
        if (dot != nullptr) {
            *dot = 0;
        }
        u32 tag;
        u64 value;
        if (segment == text) {
            tag = R<u32>(L + offsetof(ScriptVm, globals_type)); // the globals table
            value = R<u64>(L + offsetof(ScriptVm, globals));
        } else {
            tag = R<u32>(ValueBelow(ScriptTop(L)));
            value = R<u64>(ValueContent(ValueBelow(ScriptTop(L))));
        }
        CallA(At::LuaPushString, L, reinterpret_cast<u64>(segment), u64{std::strlen(segment)});
        const u64 key = ScriptTop(L);
        const LuaValue r = reinterpret_cast<LuaValue(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(At::LuaGetTable))(
            L, tag, value, R<u32>(ValueBelow(key)), R<u64>(ValueContent(ValueBelow(key))));
        const u64 top = ScriptTop(L);
        W<u32>(ValueBelow(top), static_cast<u32>(r.tag));
        W<u64>(ValueContent(ValueBelow(top)), r.value);
        SetScriptTop(L, top);
        if (ValueBelow(top) < ScriptStackBase(L)) {
            break;
        }
        const u32 t = R<u32>(ValueBelow(top)) & 0xf;
        if (t - 9 < 2 || t > 8 || dot == nullptr) {
            break;
        }
        segment = dot + 1;
        if (t != 5) { // only a table goes on
            break;
        }
    }
    const u64 top = ScriptTop(L);
    return ValueBelow(top) >= ScriptStackBase(L) && (R<u32>(ValueBelow(top)) & 0xf) - 9 < 2;
}
/// The handler function called with (handler, binding, the event's three names), one result.
s32 LuaCallHandler(u64 L, u64 h, u64 b, u64 ev) {
    CallA(At::PushObject, L, h);
    CallA(At::PushObject, L, b);
    for (const u32 off : {u32{offsetof(ScriptMessage, name)}, u32{offsetof(ScriptMessage, object_name)}, u32{offsetof(ScriptMessage, argument_name)}}) {
        const u32 id = R<u32>(ev + off);
        CallA(At::LuaPushString, L, reinterpret_cast<u64>(NameTextOf(id)), u64{R<u16>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, length))});
    }
    return static_cast<s32>(CallA(At::LuaPcall, L, u64{5}, u64{1}, u64{0}));
}
/// A failed call: its message (or "Lua unknown error") popped and printed.
void LuaReportError(u64 L) {
    u64 top = ScriptTop(L);
    u64 message = 0;
    if (ValueBelow(top) >= ScriptStackBase(L)) {
        message = CallA(At::LuaToString, L, ValueBelow(top), u64{0});
        top = ScriptTop(L);
    }
    SetScriptTop(L, ValueBelow(top));
    reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(At::PrintLog))(L, Global(At::ErrorFormat), message != 0 ? message : Global(At::UnknownError));
}
/// The stack back to `saved` bytes above its base (new slots cleared), as the engine's inlined settop does.
void LuaRestore(u64 L, u64 saved) {
    const u64 shifted = saved << 0x1c;
    u64 target;
    if (static_cast<s32>(saved >> 4) >= 0) {
        target = static_cast<u64>(static_cast<s64>(shifted) >> 0x1c) + ScriptStackBase(L);
        for (u64 p = ScriptTop(L); p < target; p = ValueAbove(p)) {
            W<u32>(p, 0);
        }
    } else {
        target = static_cast<u64>(static_cast<s64>(shifted + 0x100000000ull) >> 0x1c) + ScriptTop(L);
    }
    SetScriptTop(L, target);
}
/// An engine array of 4-byte entries (data + 0, count + 8, capacity + 0xc, allocator + 0x10, lock + 0x14), on this thread's allocator.
struct NameArray {
    u64 data = 0;
    u32 count = 0, capacity = 0, allocator = 0, lock = 0;
};
void FreeNames(NameArray& a, bool names) {
    if (names) {
        for (u32 k = 0; k < a.count; ++k) {
            NameDrop(a.data + 4ull * k);
        }
    }
    if (a.data != 0) {
        FreeBlock(a.data);
    }
}

/// One action of a binding for event `ev`; `go_on` (the binding's + 0x38) may be changed by a Lua handler's boolean result.
void HandlerAction(u64 h, u64 b, u64 ev, u32& go_on) {
    const u32 kind = R<u32>(b + offsetof(EventBinding, action));
    if (kind > 5) {
        return;
    }
    handler_actions[kind].fetch_add(1, std::memory_order_relaxed);
    switch (kind) {
    case 0: { // a registered callback by id (+ 0x30) with the binding's argument (+ 0x34)
        if (const u64 fn = EventCallback(R<u32>(b + offsetof(EventBinding, action_name))); fn != 0) {
            u32 zero = 0;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(fn)(h, ev, b + offsetof(EventBinding, action_argument), reinterpret_cast<u64>(&zero),
                                                                              Global(At::EventArgumentDefault));
        }
        return;
    }
    case 1:
    case 2: { // a message to a named object (+ 0x30, resolved relative to the handler): the binding's name (1) or the event's (2)
        if (R<u32>(b + offsetof(EventBinding, action_name)) == 0) {
            return;
        }
        alignas(16) u32 out[4] = {};
        CallA(At::SplitPropertyName, reinterpret_cast<u64>(out), h, b + offsetof(EventBinding, action_name));
        const u32 id = out[0];
        if (id != 0) {
            alignas(16) MessageTarget target = {};
            u64 extra = 0;
            if (CallA(At::FindMessageTarget, reinterpret_cast<u64>(NameTextOf(id)), reinterpret_cast<u64>(&target), reinterpret_cast<u64>(&extra)) != 0) {
                const u64 name_at = kind == 2 ? ev + offsetof(ScriptMessage, argument_name) : b + offsetof(EventBinding, action_argument);
                alignas(16) u8 message[0x20] = {};
                CallA(At::MakeMessage, reinterpret_cast<u64>(message), reinterpret_cast<u64>(NameTextOf(R<u32>(name_at))), reinterpret_cast<u64>(&target));
                CallA(At::DeliverMessage, reinterpret_cast<u64>(&target), extra, reinterpret_cast<u64>(message), u64{1});
            }
            NameDrop(reinterpret_cast<u64>(&target.first_name));
            NameDrop(reinterpret_cast<u64>(&target.second_name));
        }
        NameDrop(reinterpret_cast<u64>(&out[2]));
        NameDrop(reinterpret_cast<u64>(&out[1]));
        NameUnref(id);
        return;
    }
    case 3: { // a Lua chunk (+ 0x30 its text) run
        if (R<u32>(b + offsetof(EventBinding, action_name)) == 0) {
            return;
        }
        LuaLock();
        const u64 L = LuaState();
        if (L == 0) {
            LOG_CRITICAL(Core, "[world] Havok Script: no Lua state for an event chunk (the engine asserts here)");
            std::abort();
        }
        if (static_cast<s32>(CallA(At::LuaLoadBuffer, L, R<u64>(L + offsetof(ScriptVm, globals_record)) + offsetof(ScriptGlobals, chunk_settings), reinterpret_cast<u64>(NameTextOf(R<u32>(b + offsetof(EventBinding, action_name)))))) != 0 ||
            static_cast<s32>(CallA(At::LuaPcall, L, u64{0}, u64{0xffffffffu}, u64{0})) != 0) {
            LuaReportError(L);
        }
        LuaUnlock();
        return;
    }
    case 4: { // a Lua function (+ 0x30 "a.b.c"): a boolean result says whether later bindings still run
        if (R<u32>(b + offsetof(EventBinding, action_name)) == 0) {
            return;
        }
        LuaLock();
        const u64 L = LuaState();
        const u64 saved = ScriptTop(L) - ScriptStackBase(L);
        if (LuaFindFunction(L, R<u32>(b + offsetof(EventBinding, action_name)))) {
            if (LuaCallHandler(L, h, b, ev) != 0) {
                LuaReportError(L);
            } else if (const u64 top = ScriptTop(L); ValueBelow(top) >= ScriptStackBase(L)) {
                const u32 t = R<u32>(ValueBelow(top)) & 0xf;
                if (t - 9 >= 2 && t <= 8 && t == 1) {
                    go_on = R<u32>(ValueContent(ValueBelow(top))) != 0 ? 1 : 0;
                }
            }
        }
        LuaRestore(L, saved);
        LuaUnlock();
        return;
    }
    case 5: { // a Lua function returning callback lists: each (id, two names, a value) run as a registered callback
        const u32 index = ThreadAllocatorIndex();
        NameArray ids, names_b, values, names_d;
        names_d.allocator = ids.allocator = names_b.allocator = values.allocator = index;
        if (R<u32>(b + offsetof(EventBinding, action_name)) != 0) {
            LuaLock();
            const u64 L = LuaState();
            const u64 saved = ScriptTop(L) - ScriptStackBase(L);
            if (LuaFindFunction(L, R<u32>(b + offsetof(EventBinding, action_name)))) {
                if (LuaCallHandler(L, h, b, ev) != 0) {
                    LuaReportError(L);
                } else if (const u64 top = ScriptTop(L); ValueBelow(top) >= ScriptStackBase(L)) {
                    const u32 t = R<u32>(ValueBelow(top)) & 0xf;
                    if (t == 0xc || t == 5) {
                        CallA(At::ReadMessageTable, L, reinterpret_cast<u64>(&ids), reinterpret_cast<u64>(&names_b), reinterpret_cast<u64>(&values),
                              reinterpret_cast<u64>(&names_d));
                    }
                }
            }
            LuaRestore(L, saved);
            LuaUnlock();
            for (u32 k = 0; k < ids.count; ++k) {
                const u32 id = R<u32>(ids.data + 4ull * k);
                if (id == R<u32>(Global(At::IgnoredEventName))) {
                    continue;
                }
                if (const u64 fn = EventCallback(id); fn != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(fn)(h, ev, names_b.data + 4ull * k, values.data + 4ull * k,
                                                                                      names_d.data + 4ull * k);
                }
            }
        }
        FreeNames(values, false);
        FreeNames(names_b, true);
        FreeNames(ids, true);
        FreeNames(names_d, true);
        return;
    }
    default:
        return;
    }
}
} // namespace

u64 PS4_SYSV_ABI EventHandlerRun(u64 h, u64, u64, u64, u64, u64, u64, u64) {
    // RunEventHandler (rdi = the handler): its bindings (+ 0x50, 0x48... each) kept matched to their event sources, then every queued event
    // of its source (+ 0x48) offered to the bindings that match it
    handler_runs.fetch_add(1, std::memory_order_relaxed);
    if (event_record != nullptr) {
        event_record->push_back(h);
    }
    if (R<u32>(h + offsetof(EventHandler, active)) == 0) {
        if (R<u32>(h + offsetof(EventHandler, drain_inactive)) != 0 && R<u64>(h + offsetof(EventHandler, source)) != 0) {
            CallA(At::ContactMessagesStep, R<u64>(h + offsetof(EventHandler, source)));
        }
        return 1ull << 63;
    }
    const u64 bindings = h + offsetof(EventHandler, bindings);
    const u64 source_at = h + offsetof(EventHandler, source);
    const u64 registry = R<u64>(Global(At::EventRegistry));
    ArrayLock(bindings);
    // the source changed (+ 0x20 bits 0-1): old subscriptions dropped, a new source (bit 0) taken from + 0x6c, the bindings' links cleared
    if (const u32 flags = R<u32>(h + offsetof(EventHandler, change_bits)); (flags & 3) != 0) {
        if (const u64 rec = R<u64>(source_at); rec != 0 && R<u32>(rec + offsetof(EventSource, subscription_count)) != 0) {
            for (s32 i = R<s32>(rec + offsetof(EventSource, subscription_count)) - 1; i >= 0; --i) {
                const u64 e = R<u64>(R<u64>(source_at) + offsetof(EventSource, subscriptions)) + sizeof(EventSubscription) * static_cast<u32>(i);
                for (u32 k = R<u32>(e + offsetof(EventSubscription, count)); k != 0; --k) {
                    CallA(At::ReleaseEventSounds, registry, e, e + offsetof(EventSubscription, target_name), source_at);
                }
            }
        }
        if ((flags & 1) != 0) {
            const u64 fresh = CallA(At::FindEventSource, u64{R<u32>(h + offsetof(EventHandler, source_name))});
            const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(source_at)).exchange(fresh);
            if (fresh != old) {
                AddRef(fresh);
                Release(old);
            }
        }
        for (u32 i = 0, n = R<u32>(h + offsetof(EventHandler, bindings.count)); i < n; ++i) {
            const u64 b = R<u64>(R<u64>(bindings) + 8ull * i);
            NameDrop(b + offsetof(EventBinding, subscribed_event));
            NameDrop(R<u64>(R<u64>(bindings) + 8ull * i) + offsetof(EventBinding, subscribed_target));
        }
        W<u8>(h + offsetof(EventHandler, change_bits), R<u8>(h + offsetof(EventHandler, change_bits)) & 0xfc);
    }
    const u32 nb = R<u32>(h + offsetof(EventHandler, bindings.count));
    if (R<u64>(source_at) != 0 && nb != 0) {
        // each binding's target name (+ 0x28; ".x" resolved relative to the handler, else "[invalid]") and its subscription (+ 0x24 / + 0x44
        // against the subscribed + 0x3c / + 0x40)
        for (u32 i = 0; i < nb; ++i) {
            const auto binding = [&] { return R<u64>(R<u64>(bindings) + 8ull * i); };
            u64 b = binding();
            if (R<u32>(b + offsetof(EventBinding, resolved_from)) != R<u32>(b + offsetof(EventBinding, target_name))) {
                NameSet(b + offsetof(EventBinding, resolved_from), R<u32>(b + offsetof(EventBinding, target_name)));
                const u32 target = R<u32>(b + offsetof(EventBinding, target_name));
                if (NameTextOf(target)[0] == '.') {
                    alignas(16) u32 out[4] = {};
                    CallA(At::SplitPropertyName, reinterpret_cast<u64>(out), h, b + offsetof(EventBinding, target_name));
                    u32 resolved = out[0];
                    if (resolved == 0) {
                        static const u32 invalid = [] {
                            const char* text = reinterpret_cast<const char*>(Global(At::TextInvalid)); // "[invalid]"
                            const u64 hash = CallA(At::NameHash, reinterpret_cast<u64>(text));
                            return static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{9}, u64{0}));
                        }();
                        // the engine keeps this name in its own static (EventHandlerName, guard EventHandlerNameReady); ours is the same interned id
                        resolved = R<u8>(Global(At::EventHandlerNameReady)) != 0 ? R<u32>(Global(At::EventHandlerName)) : invalid;
                    }
                    NameSet(b + offsetof(EventBinding, resolved_target), resolved);
                    NameDrop(reinterpret_cast<u64>(&out[2]));
                    NameDrop(reinterpret_cast<u64>(&out[1]));
                    NameDrop(reinterpret_cast<u64>(&out[0]));
                } else {
                    NameSet(b + offsetof(EventBinding, resolved_target), target);
                }
            }
            if (R<u32>(b + offsetof(EventBinding, event_name)) != R<u32>(b + offsetof(EventBinding, subscribed_event)) || R<u32>(b + offsetof(EventBinding, resolved_target)) != R<u32>(b + offsetof(EventBinding, subscribed_target))) {
                const u64 wanted = b + offsetof(EventBinding, event_name), wanted_target = b + offsetof(EventBinding, resolved_target);
                if (R<u32>(b + offsetof(EventBinding, subscribed_event)) != 0 || R<u32>(b + offsetof(EventBinding, subscribed_target)) != 0) {
                    CallA(At::ReleaseEventSounds, registry, b + offsetof(EventBinding, subscribed_event), b + offsetof(EventBinding, subscribed_target), source_at);
                    NameDrop(binding() + offsetof(EventBinding, subscribed_event));
                    NameDrop(binding() + offsetof(EventBinding, subscribed_target));
                }
                if ((R<u32>(wanted) != 0 || R<u32>(wanted_target) != 0) &&
                    static_cast<u32>(CallA(At::EventTargetMatches, registry, wanted, wanted_target, source_at)) != 0) {
                    const u32 event_name = R<u32>(wanted);
                    NameSet(binding() + offsetof(EventBinding, subscribed_event), event_name);
                    const u32 target_name = R<u32>(wanted_target);
                    NameSet(binding() + offsetof(EventBinding, subscribed_target), target_name);
                }
            }
        }
        // the queued events (popped by PopEvent into a counted slot), each offered to the matching bindings in order; a binding whose
        // + 0x38 is 0 (or a Lua handler that answered false) ends the offer
        if (const u64 rec = R<u64>(source_at); R<u32>(rec + offsetof(EventSource, subscription_count)) != 0 && R<u32>(rec + offsetof(EventSource, waiting_count)) != 0) {
            const u32 count = R<u32>(h + offsetof(EventHandler, bindings.count));
            u64 ev = 0;
            if (static_cast<u32>(CallA(At::PopEvent, rec, reinterpret_cast<u64>(&ev))) != 0) {
                if (count == 0) {
                    while (static_cast<u32>(CallA(At::PopEvent, R<u64>(source_at), reinterpret_cast<u64>(&ev))) != 0) {
                    }
                } else {
                    do {
                        handler_events.fetch_add(1, std::memory_order_relaxed);
                        for (u32 j = 0; j < count; ++j) {
                            const u64 b = R<u64>(R<u64>(bindings) + 8ull * j);
                            const u32 event_name = R<u32>(b + offsetof(EventBinding, subscribed_event)), target_name = R<u32>(b + offsetof(EventBinding, subscribed_target));
                            if ((event_name != 0 && event_name != R<u32>(ev + offsetof(ScriptMessage, name))) || (target_name != 0 && target_name != R<u32>(ev + offsetof(ScriptMessage, object_name)))) {
                                continue;
                            }
                            u32 go_on = R<u32>(b + offsetof(EventBinding, goes_on));
                            HandlerAction(h, b, ev, go_on);
                            if (go_on == 0) {
                                break;
                            }
                        }
                    } while (static_cast<u32>(CallA(At::PopEvent, R<u64>(source_at), reinterpret_cast<u64>(&ev))) != 0);
                }
            }
            const u64 last = ev;
            ev = 0;
            Release(last);
        }
    }
    ArrayUnlock(bindings);
    return 1ull << 63;
}

// ---- region load (LoadRegion), run by RegionTick ----
namespace {
std::atomic<u64> rload_runs{0}, rload_tags{0}, rload_kept{0}, rload_queued{0};
/// A region tag (class TagClass: the region kind RegionTagKind + 0x54, the region's name + 0x58) made and attached to `o` under the world
/// write lock.
void AttachRegionTag(u64 o, u64 region) {
    u32 zero = 0;
    const u64 tag = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::TagClass)), reinterpret_cast<u64>(&zero), u64{0});
    NameSet(tag + offsetof(RegionTag, kind_name), R<u32>(Global(At::RegionTagKind)));
    NameSet(tag + offsetof(RegionTag, region_name), R<u32>(region + offsetof(Region, name)));
    CallA(At::WorldWriteLock, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, offsetof(SceneNodeFunctions, attach)))(o, tag);
    WorldWriteUnlock();
    rload_tags.fetch_add(1, std::memory_order_relaxed);
}
/// `o` handed to an engine list (PushNearBody adds its own reference).
void QueueObject(u64 list, u64 o) {
    AddRef(o);
    u64 slot = o;
    CallA(At::PushNearBody, list, reinterpret_cast<u64>(&slot));
    Release(o);
    rload_queued.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI RegionLoad(u64 region, u64, u64, u64, u64, u64, u64, u64) {
    rload_runs.fetch_add(1, std::memory_order_relaxed);
    CallA(At::BeginRegionLoad, region);
    // the region's objects (names + 0x50, count + 0x58): placed nodes get the region's tag (parented to the region root + 0x118 when
    // PlaceRegionObject says so, else to the shared-items region unless tagged already); other objects go to the region's list (+ 0x120 + 0x80)
    const u32 n = R<u32>(region + offsetof(Region, object_names.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 o = NamedLive(R<u32>(R<u64>(region + offsetof(Region, object_names)) + 4ull * i));
        if (o == 0) {
            continue;
        }
        if (!IsClass(o, At::NamedClass)) {
            QueueObject(R<u64>(region + offsetof(Region, object_holder)) + offsetof(RegionObjects, objects), o);
            continue;
        }
        if (static_cast<u32>(CallA(At::PlaceRegionObject, o, R<u64>(region + offsetof(Region, object_slots)) + 4ull * i)) != 0) {
            CallA(At::CameraSetUp, o, R<u64>(region + offsetof(Region, root_node)), u64{0});
            AttachRegionTag(o, region);
            continue;
        }
        // an existing region tag on the object (its components + 0x58, count + 0x60, read lock + 0x30)?
        const u64 tag_class = R<u64>(Global(At::TagClass));
        u32 next = 0;
        const auto find = [&]() -> u64 {
            CallA(At::ReaderLock, o + offsetof(SceneNode, component_lock));
            u64 found = 0;
            const u32 count = R<u32>(o + offsetof(SceneNode, components.count));
            const u64 list = R<u64>(o + offsetof(SceneNode, components));
            for (u32 k = next; k < count; ++k) {
                const u64 c = R<u64>(list + 8ull * k);
                if (c == 0) {
                    continue;
                }
                bool match = false;
                for (u64 k2 = R<u64>(c + offsetof(SceneNode, class_record)); k2 != 0; k2 = R<u64>(k2)) {
                    if (k2 == tag_class) {
                        match = true;
                        break;
                    }
                }
                if (R<u64>(c + offsetof(SceneNode, class_record)) == tag_class) {
                    match = true;
                }
                if (match) {
                    found = c;
                    next = k + 1;
                    break;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(o + offsetof(SceneNode, component_lock))).fetch_sub(1);
            return found;
        };
        bool tagged = false;
        for (u64 c = find(); c != 0; c = find()) {
            if (R<u32>(c + offsetof(RegionTag, kind_name)) == R<u32>(Global(At::RegionTagKind)) && R<u32>(c + offsetof(RegionTag, region_name)) == R<u32>(region + offsetof(Region, name))) {
                tagged = true;
                break;
            }
        }
        if (tagged) {
            rload_kept.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const char* shared_name = reinterpret_cast<const char*>(Global(At::TextRegionCommonSharedItems)); // "Region[common_shared_items]"
        const u64 hash = CallA(At::NameHash, reinterpret_cast<u64>(shared_name));
        const u32 id = static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(shared_name), hash & 0xffffffffu, u64{0x1b}, u64{0}));
        const u64 shared = NamedLive(id);
        NameUnref(id);
        if (shared == 0) {
            continue;
        }
        if (IsClass(shared, At::NamedClass)) {
            // re-parented to the shared-items region, keeping its world matrix (+ 0x70)
            const u64 w = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
            WorldReadLock(w);
            CallA(At::SyncNodeTransform, o);
            WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
            alignas(16) u8 matrix[0x40];
            std::memcpy(matrix, reinterpret_cast<const void*>(o + offsetof(SceneNode, local_to_world)), sizeof(matrix));
            CallA(At::CameraSetUp, o, shared, u64{0});
            CallA(At::PlaceNodeByMatrix, o, reinterpret_cast<u64>(matrix), u64{1});
        }
        AttachRegionTag(o, region);
    }
    // the region's connected objects (names + 0x80, count + 0x88) to the connected list ConnectedObjects, each told its slot (+ 0x98)
    const u32 m = R<u32>(region + offsetof(Region, connected_names.count));
    for (u32 i = 0; i < m; ++i) {
        const u64 o = NamedLive(R<u32>(R<u64>(region + offsetof(Region, connected_names)) + 4ull * i));
        if (o == 0) {
            continue;
        }
        QueueObject(Global(At::ConnectedObjects), o);
        CallA(At::PlaceRegionObject, o, R<u64>(region + offsetof(Region, connected_slots)) + 4ull * i);
    }
    // the script's "RegionSetting.<region>.OnConnect" (true, the root's name, the region's name)
    char function[0x110];
    std::snprintf(function, sizeof(function), "RegionSetting.%s.OnConnect", NameTextOf(R<u32>(region + offsetof(Region, name))));
    struct alignas(8) Argument {
        u32 type, pad;
        u64 value;
    } arguments[3] = {{3, 0, 1},
                      {2, 0, reinterpret_cast<u64>(NameTextOf(R<u32>(R<u64>(region + offsetof(Region, root_node)) + offsetof(SceneNode, name))))},
                      {2, 0, reinterpret_cast<u64>(NameTextOf(R<u32>(region + offsetof(Region, name))))}};
    CallA(At::LuaCallNamed, reinterpret_cast<u64>(function), u64{3}, reinterpret_cast<u64>(arguments), u64{0});
    CallA(At::ObjectsUpdate, region + offsetof(Region, emptied_part), u64{0});
    return 1ull << 63;
}

// ---- the game step (rdi = the game object at app + 0x30), run by Task:Game ----
namespace {
std::atomic<u64> game_runs{0}, game_commands{0}, game_saves{0};
/// Start-up: the world base region connected first, then the first area's regions; once the base reports ready (+ 0x24 == 2) and the
/// boot countdown BootCountdown runs out, the script's StartTitleScreen() and the menu mode 7.
void BootRegions(u64 game) {
    const u64 state_at = Global(At::BootRegionState);
    if (R<s32>(state_at) > 1) {
        return;
    }
    const u32 base_name = StaticName(At::WorldBaseRegionName, At::WorldBaseRegionNameReady, At::TextRGCommonWorldBase, 0x14); // "RG_common_world_base"
    if (R<s32>(state_at) == 1) {
        if (R<u32>(R<u64>(game + offsetof(GameState, menu_mode)) + offsetof(MenuMode, busy)) != 0) {
            return;
        }
        const u64 base = NamedOfClass(base_name, At::RegionClass);
        if (base == 0 || R<u32>(base + offsetof(Region, state)) != 2) {
            return;
        }
        const u64 countdown = Global(At::BootCountdown);
        W<s32>(countdown, R<s32>(countdown) - 1);
        if (R<s32>(countdown) != 0) {
            return;
        }
        CallA(At::RunScriptText, u64{0}, Global(At::TextStartTitleScreen), u64{0}, u64{0}, u64{0}); // "StartTitleScreen()"
        const u64 mode = R<u64>(game + offsetof(GameState, menu_mode));
        W<u32>(mode + offsetof(MenuMode, mode), 7);
        W<u32>(mode + offsetof(MenuMode, cleared_word), 0);
        W<u16>(mode + offsetof(MenuMode, change_wanted), 1);
        W<s32>(state_at, R<s32>(state_at) + 1);
        return;
    }
    if (R<s32>(state_at) != 0) {
        return;
    }
    const u64 base = NamedOfClass(base_name, At::RegionClass);
    if (base == 0) {
        return;
    }
    CallA(At::DropRegion, base);
    W<u32>(base + offsetof(Region, load_wanted), 1);
    W<s32>(state_at, R<s32>(state_at) + 1);
    // "RG_s01_a01", "RG_s01_b01", "RG_s01_a01_2D"
    for (const auto& [text, length] : {std::pair<u64, u32>{At::TextRGS01A01, 10}, {At::TextRGS01B01, 10}, {At::TextRGS01A012D, 13}}) {
        const u64 hash = CallA(At::NameHash, Global(text));
        const u32 id = static_cast<u32>(CallA(At::NameId, Global(text), hash & 0xffffffffu, u64{length}, u64{0}));
        const u64 region = NamedOfClass(id, At::RegionClass);
        NameUnref(id);
        if (region != 0) {
            CallA(At::DropRegion, region);
        }
    }
}
/// The PlayGo (download progress) dialog's states at app + 0xf58: 1 wait for the request, 2 open, 3 wait for it to finish, 4 close and
/// signal the waiter.
void PlayGoDialog() {
    const u64 p = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, install_dialog));
    switch (R<u32>(p + offsetof(InstallDialog, step))) {
    case 1:
        if (R<u32>(p + offsetof(InstallDialog, answered)) == 0) {
            W<u32>(p + offsetof(InstallDialog, step), 2);
        }
        return;
    case 2: {
        CallA(At::LibPlayGoDialogInitialize); // scePlayGoDialogInitialize
        // the chunks 0..count (+ 0x10) to show
        const s32 last = R<s32>(p + offsetof(InstallDialog, last_chunk));
        std::vector<u16> chunks(static_cast<u32>(last) + 1u == 0 ? 0 : static_cast<u32>(last) + 1u);
        for (u32 k = 0; k < chunks.size(); ++k) {
            chunks[k] = static_cast<u16>(k);
        }
        alignas(16) InstallChunkList chunk_list{};
        chunk_list.chunks = reinterpret_cast<u64>(chunks.data());
        chunk_list.count = static_cast<u32>(chunks.size());
        alignas(16) InstallDialogChoice choice{};
        choice.chunk_list = reinterpret_cast<u64>(&chunk_list);
        choice.list_count = 1;
        alignas(16) InstallDialogRequest param{};
        param.common_bytes = offsetof(InstallDialogRequest, own_bytes);
        param.check_word = static_cast<u32>(reinterpret_cast<u64>(&param)) + 0xc0d1a109u;
        param.own_bytes = sizeof(param);
        param.user_id = R<u32>(p + offsetof(InstallDialog, user_id));
        param.kind = 1;
        param.choice = reinterpret_cast<u64>(&choice);
        CallA(At::LibPlayGoDialogOpen, reinterpret_cast<u64>(&param)); // scePlayGoDialogOpen
        W<u32>(p + offsetof(InstallDialog, step), R<u32>(p + offsetof(InstallDialog, step)) + 1);
        return;
    }
    case 3:
        if (static_cast<s32>(CallA(At::LibPlayGoDialogStatus)) == 3) { // scePlayGoDialogUpdateStatus: finished
            W<u32>(p + offsetof(InstallDialog, step), R<u32>(p + offsetof(InstallDialog, step)) + 1);
        }
        return;
    case 4: {
        alignas(16) u8 result[0x28] = {};
        CallA(At::LibPlayGoDialogResult, reinterpret_cast<u64>(result)); // scePlayGoDialogGetResult
        CallA(At::LibPlayGoDialogTerminate);                                // scePlayGoDialogTerminate
        W<u32>(p + offsetof(InstallDialog, step), 0);
        if (R<u32>(p + offsetof(InstallDialog, answered)) == 0) {
            W<u32>(p + offsetof(InstallDialog, answered), 1);
            CallA(At::SignalSema, R<u64>(p + offsetof(InstallDialog, semaphore)), u64{1}); // sceKernelSignalSema
        }
        return;
    }
    default:
        return;
    }
}
/// Play time while the player controller is active in normal play: whole seconds (+ 0x30) and the remainder (+ 0x34) of the save's
/// counters (game + 0x108 -> + 0x38), and time weighted by the active companions' count (+ 0x58).
void PlayTime(u64 game) {
    if ((R<u8>(R<u64>(Global(At::Game)) + offsetof(GameState, play_bits)) & 2) == 0) {
        return;
    }
    const u64 counters = R<u64>(R<u64>(game + offsetof(GameState, save_data)) + offsetof(SaveData, counters));
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    const u32 controller_name = StaticName(At::PlayerControllerName, At::PlayerControllerNameReady, At::TextPlayerControllerExt, 0x15); // "Player_controller-ext"
    const u64 controller = NamedOfClass(controller_name, At::LookAttachmentClass);
    if (controller == 0 || R<u32>(controller + offsetof(PlayerController, active)) == 0) {
        return;
    }
    const u64 g = R<u64>(Global(At::Game));
    if (R<u32>(R<u64>(g + offsetof(GameState, guide_world)) + offsetof(GuideWorld, clock_stopped)) != 0 || (R<u8>(R<u64>(g + offsetof(GameState, screen_effects)) + offsetof(ScreenEffects, state_bits)) & 2) == 0) {
        return;
    }
    const float t = dt + R<float>(counters + offsetof(PlayCounters, play_remainder));
    W<float>(counters + offsetof(PlayCounters, play_remainder), t);
    if (t >= 1.0f) {
        const u32 whole = static_cast<u32>(static_cast<s64>(t));
        W<u32>(counters + offsetof(PlayCounters, play_seconds), R<u32>(counters + offsetof(PlayCounters, play_seconds)) + whole);
        W<float>(counters + offsetof(PlayCounters, play_remainder), R<float>(counters + offsetof(PlayCounters, play_remainder)) - static_cast<float>(whole));
    }
    const u64 party = R<u64>(R<u64>(g + offsetof(GameState, trico_physics)) + offsetof(TricoPhysics, spear_set));
    CallA(At::SettleSpearSet, party + offsetof(SpearSet, entries));
    u32 active = 0;
    for (s32 k = 0, n = R<s32>(party + offsetof(SpearSet, entries.count)); k < n; ++k) {
        active += R<u8>(R<u64>(R<u64>(party + offsetof(SpearSet, entries)) + offsetof(SpearEntry, spear) + sizeof(SpearEntry) * k) + offsetof(SpearObject, stuck));
    }
    s32 expected = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(party + offsetof(SpearSet, entries.lock))).compare_exchange_strong(expected, 0);
    W<float>(counters + offsetof(PlayCounters, companion_time), static_cast<float>(active) * dt + R<float>(counters + offsetof(PlayCounters, companion_time)));
}
/// The save countdown (game + 0x108 -> + 0x60): when it runs out, the save memory is synced.
void SaveCountdown(u64 game) {
    const u64 s = R<u64>(game + offsetof(GameState, save_data));
    float left = R<float>(s + offsetof(SaveData, sync_countdown));
    if (0.0f >= left) {
        return;
    }
    left -= R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, raw_frame_time));
    W<float>(s + offsetof(SaveData, sync_countdown), left);
    if (left > 0.0f) {
        return;
    }
    alignas(16) u8 param[0x28] = {};
    const u32 user = R<u32>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, user_record)) + offsetof(UserRecord, user_id));
    std::memcpy(param, &user, sizeof(user));
    CallA(At::LibSaveDataSync, reinterpret_cast<u64>(param)); // sceSaveDataSyncSaveDataMemory
    game_saves.fetch_add(1, std::memory_order_relaxed);
}
/// The command queue at app + 0xf68 (80 ids from + 4, -1 = empty): when its worker is idle (+ 0x178 == 0), the first id is taken, marked
/// in the done bits (+ 0x14c) and handed over (+ 0x15c) with the worker's semaphore (+ 0x168).
void CommandQueue() {
    const u64 c = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, trophy_queue));
    if (R<u8>(c) == 0) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (R<u32>(c + offsetof(TrophyQueue, busy)) != 0) {
        return;
    }
    const u64 m = R<u64>(c + offsetof(TrophyQueue, mutex));
    CallA(At::MutexLock, m);
    W<u32>(m + offsetof(QueueMutex, held), 1);
    const s32 id = R<s32>(c + offsetof(TrophyQueue, ids));
    if (id == -1) {
        W<u32>(R<u64>(c + offsetof(TrophyQueue, mutex)) + offsetof(QueueMutex, held), 0);
        CallA(At::MutexUnlock, R<u64>(c + offsetof(TrophyQueue, mutex)));
        return;
    }
    std::memmove(reinterpret_cast<void*>(c + offsetof(TrophyQueue, ids)), reinterpret_cast<const void*>(c + offsetof(TrophyQueue, ids[1])), sizeof(TrophyQueue::ids) - sizeof(s32));
    W<s32>(c + offsetof(TrophyQueue, ids[79]), -1);
    W<u32>(R<u64>(c + offsetof(TrophyQueue, mutex)) + offsetof(QueueMutex, held), 0);
    CallA(At::MutexUnlock, R<u64>(c + offsetof(TrophyQueue, mutex)));
    W<s32>(c + offsetof(TrophyQueue, running_id), id);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(c + offsetof(TrophyQueue, busy))).exchange(1);
    W<u32>(c + offsetof(TrophyQueue, done_bits) + 4ull * static_cast<u64>(id >> 5), R<u32>(c + offsetof(TrophyQueue, done_bits) + 4ull * static_cast<u64>(id >> 5)) | (1u << (id & 31)));
    CallA(At::SignalSema, R<u64>(c + offsetof(TrophyQueue, semaphore)), u64{1}); // sceKernelSignalSema
    game_commands.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI GameStep(u64 game, u64, u64, u64, u64, u64, u64, u64) {
    game_runs.fetch_add(1, std::memory_order_relaxed);
    BootRegions(game);
    W<u32>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, hud_state)) + offsetof(HudState, mode), R<u32>(R<u64>(game + offsetof(GameState, hud)) + offsetof(Hud, mode)));
    PlayGoDialog();
    PlayTime(game);
    SaveCountdown(game);
    CommandQueue();
    W<u32>(game + offsetof(GameState, play_bits), R<u32>(game + offsetof(GameState, next_play_bits)));
    W<u32>(game + offsetof(GameState, next_play_bits), R<u32>(game + offsetof(GameState, next_play_bits)) & ~1u);
    // a system overlay (app + 0x20) blocks play: menu mode 7 while it is up, back to 0 when it goes
    const u64 app = R<u64>(Global(At::App));
    const u64 mode = R<u64>(game + offsetof(GameState, menu_mode));
    const s32 current = R<s32>(mode + offsetof(MenuMode, mode));
    bool changed = false;
    if (R<u32>(app + offsetof(GameApp, callbacks_waiting)) != 0) {
        if (current == 0) {
            CallA(At::PrintLog, u64{0}, Global(At::TextOverlayStarted), u64{R<u32>(app + offsetof(GameApp, frame_number))}); // "%d : blocking overlay started.\n"
            W<u32>(R<u64>(game + offsetof(GameState, menu_mode)) + offsetof(MenuMode, mode), 7);
            changed = true;
        }
    } else if (current == 7) {
        CallA(At::PrintLog, u64{0}, Global(At::TextOverlayEnded), u64{R<u32>(app + offsetof(GameApp, frame_number))}); // "%d : blocking overlay ended.\n"
        W<u32>(R<u64>(game + offsetof(GameState, menu_mode)) + offsetof(MenuMode, mode), 0);
        changed = true;
    }
    if (changed) {
        const u64 m2 = R<u64>(game + offsetof(GameState, menu_mode));
        W<u32>(m2 + offsetof(MenuMode, cleared_word), 0);
        W<u16>(m2 + offsetof(MenuMode, change_wanted), 1);
    }
    // the input repeat (app + 0x38 -> + 0x110): 1 frame while playing (not paused, time running, mode <= 4), else 0x20
    u32 repeat = 0x20;
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    if ((R<u8>(R<u64>(game + offsetof(GameState, screen_effects)) + offsetof(ScreenEffects, state_bits)) & 4) == 0 && (dt < 0.0f || dt > 0.0f) && R<s32>(R<u64>(game + offsetof(GameState, menu_mode)) + offsetof(MenuMode, mode)) <= 4) {
        repeat = 1;
    }
    W<u32>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, input_repeat), repeat);
    return 1ull << 63;
}

// ---- region unload (UnloadRegion), run by RegionTick ----
namespace {
std::atomic<u64> runload_runs{0}, runload_expired{0}, runload_moved{0};
/// The region object "Region[<name>]", if loaded.
u64 RegionNamed(u32 name) {
    char text[0x40];
    std::snprintf(text, sizeof(text), "Region[%s]", NameTextOf(name));
    u32 id = 0;
    if (text[0] != 0) {
        const u64 hash = CallA(At::NameHash, reinterpret_cast<u64>(text));
        id = static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{std::strlen(text)}, u64{0}));
    }
    const u64 region = NamedOfClass(id, At::NamedClass);
    NameUnref(id);
    return region;
}
/// Components expired (EmitterDetach) after the scan that found them; true when there were any.
bool ExpireAll(std::vector<u64>& held) {
    for (const u64 c : held) {
        Expire(c);
    }
    for (const u64 c : held) {
        Release(c);
    }
    runload_expired.fetch_add(held.size(), std::memory_order_relaxed);
    const bool any = !held.empty();
    held.clear();
    return any;
}
/// Re-parents node `o` under `parent`, keeping its world matrix (+ 0x70).
void Reparent(u64 o, u64 parent) {
    WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    CallA(At::SyncNodeTransform, o);
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    alignas(16) u8 matrix[0x40];
    std::memcpy(matrix, reinterpret_cast<const void*>(o + offsetof(SceneNode, local_to_world)), sizeof(matrix));
    CallA(At::CameraSetUp, o, parent, u64{0});
    CallA(At::PlaceNodeByMatrix, o, reinterpret_cast<u64>(matrix), u64{1});
    runload_moved.fetch_add(1, std::memory_order_relaxed);
}
/// An engine array emptied of its storage (data + 0, count + 8, capacity + 0xc, allocator + 0x10): reallocated to 0 bytes as the engine does.
void ShrinkToNothing(u64 array) {
    W<u32>(array + offsetof(GameArray, count), 0);
    if (R<u32>(array + offsetof(GameArray, capacity)) == 0) {
        return;
    }
    W<u32>(array + offsetof(GameArray, capacity), 0);
    const u64 data = R<u64>(array);
    u64 fresh;
    if (data != 0) {
        const u64 a = AllocatorAt(AllocatorIndexOf(data));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, 0, 8, 1);
    } else {
        const u64 a = AllocatorAt(R<u32>(array + offsetof(GameArray, allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, 0, 8, 1);
    }
    W<u64>(array, fresh);
}
/// `o` removed from an object list (data + 0, count + 8) at its first place; true when it is (still) in it afterwards.
bool StillListedAfterRemove(u64 list, u64 o, bool by_engine) {
    const auto find = [&]() -> s32 {
        for (u32 k = 0, n = R<u32>(list + offsetof(GameArray, count)); k < n; ++k) {
            if (R<u64>(R<u64>(list) + 8ull * k) == o) {
                return static_cast<s32>(k);
            }
        }
        return -1;
    };
    if (const s32 at = find(); at >= 0) {
        if (by_engine) {
            CallA(At::SoundListRemoveAt, list, u64{static_cast<u32>(at)});
        } else {
            const u32 n = R<u32>(list + offsetof(GameArray, count));
            if (static_cast<u32>(at) < n - 1) {
                W<u64>(R<u64>(list) + 8ull * at, R<u64>(R<u64>(list) + 8ull * (n - 1)));
            }
            W<u32>(list + offsetof(GameArray, count), n - 1);
        }
    }
    return find() >= 0;
}
} // namespace

u64 PS4_SYSV_ABI RegionUnload(u64 region, u64, u64, u64, u64, u64, u64, u64) {
    runload_runs.fetch_add(1, std::memory_order_relaxed);
    const u32 state = R<u32>(region + offsetof(Region, state));
    // the region's loaded parts (+ 0xe0) leave the active parts list ActiveRegionParts; their streamed components (class AnimChildClass) are told
    for (u32 i = 0, n = R<u32>(region + offsetof(Region, parts.count)); i < n; ++i) {
        const u64 part = R<u64>(R<u64>(region + offsetof(Region, parts)) + 8ull * i);
        if (StillListedAfterRemove(Global(At::ActiveRegionParts), part, false)) {
            continue;
        }
        for (u32 k = 0, m = R<u32>(part + offsetof(RegionPart, component_count)); k < m; ++k) {
            const u64 c = R<u64>(R<u64>(part + offsetof(RegionPart, components)) + 8ull * k);
            if (c != 0 && IsClass(c, At::AnimChildClass)) {
                // the engine leaves rsi unset here; in practice it is 0 (or count - 1 of a one-entry list), and the method (the one for
                // most classes) does nothing more with a null second argument than return early: 0 stated explicitly
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(c, offsetof(AnimChildFunctions, region_left)))(c, 0);
            }
        }
    }
    W<u32>(region + offsetof(Region, loaded_part), 0);
    ShrinkToNothing(region + offsetof(Region, held_objects.data));
    CallA(At::ObjectsUpdate, region + offsetof(Region, emptied_part), u64{0});
    for (u32 i = 0; i < R<u32>(region + offsetof(Region, parts.count)); ++i) {
        const u64 slot = R<u64>(region + offsetof(Region, parts)) + 8ull * i;
        if (const u64 part = R<u64>(slot); part != 0) {
            W<u64>(slot, 0);
            Release(part);
        }
    }
    ShrinkToNothing(region + offsetof(Region, parts));
    W<u32>(region + offsetof(Region, state), 0);
    if (state == 3) {
        // a full unload: the script's RegionSetting.<name>.OnDisconnect, connected objects leave the connected list and are detached
        char function[0x110];
        std::snprintf(function, sizeof(function), "RegionSetting.%s.OnDisconnect", NameTextOf(R<u32>(region + offsetof(Region, name))));
        CallA(At::LuaCallNamed, reinterpret_cast<u64>(function), u64{0}, u64{0}, u64{0});
        for (u32 i = 0, n = R<u32>(region + offsetof(Region, connected_names.count)); i < n; ++i) {
            const u64 o = NamedLive(R<u32>(R<u64>(region + offsetof(Region, connected_names)) + 4ull * i));
            if (o == 0) {
                continue;
            }
            AddRef(o);
            if (!StillListedAfterRemove(Global(At::ConnectedObjects), o, true) && IsClass(o, At::NamedClass)) {
                CallA(At::DetachEntity, o);
            }
            Release(o);
        }
    }
    if (const u64 root = R<u64>(region + offsetof(Region, object_holder)); root != 0) {
        Expire(root);
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(region + offsetof(Region, object_holder))).exchange(0));
    }
    if (const u64 node = R<u64>(region + offsetof(Region, root_node)); node != 0) {
        CallA(At::DetachEntity, node);
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(region + offsetof(Region, root_node))).exchange(0));
    }
    if (state == 3) {
        bool expired_any = false;
        std::vector<u64> held;
        const char* shared_name = reinterpret_cast<const char*>(Global(At::TextRegionCommonSharedItems)); // "Region[common_shared_items]"
        const u64 hash = CallA(At::NameHash, reinterpret_cast<u64>(shared_name));
        const u32 id = static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(shared_name), hash & 0xffffffffu, u64{0x1b}, u64{0}));
        const u64 shared = NamedOfClass(id, At::NamedClass);
        NameUnref(id);
        if (shared != 0 && R<u32>(shared + offsetof(SceneNode, children.count)) != 0) {
            // the shared-items region's children lose this region's tags and tags of regions no longer loaded
            for (u32 i = 0; i < R<u32>(shared + offsetof(SceneNode, children.count)); ++i) {
                const u64 child = R<u64>(R<u64>(shared + offsetof(SceneNode, children)) + 8ull * i);
                u32 next = 0;
                for (u64 tag = NextComponent(child, At::TagClass, next); tag != 0; tag = NextComponent(R<u64>(R<u64>(shared + offsetof(SceneNode, children)) + 8ull * i), At::TagClass, next)) {
                    if (R<u32>(tag + offsetof(RegionTag, region_name)) == R<u32>(region + offsetof(Region, name)) || RegionNamed(R<u32>(tag + offsetof(RegionTag, region_name))) == 0) {
                        AddRef(tag);
                        held.push_back(tag);
                    }
                }
                expired_any |= ExpireAll(held);
            }
            // from the last child back: one tag left -> moved to that tag's region; none -> detached
            for (s64 k = R<s32>(shared + offsetof(SceneNode, children.count)); k >= 1; --k) {
                const u64 child = R<u64>(R<u64>(shared + offsetof(SceneNode, children)) + 8ull * (k - 1));
                if (child == 0) {
                    continue;
                }
                u32 next = 0, tags = 0, name = 0;
                for (u64 tag = NextComponent(child, At::TagClass, next); tag != 0; tag = NextComponent(child, At::TagClass, next)) {
                    NameSet(reinterpret_cast<u64>(&name), R<u32>(tag + offsetof(RegionTag, region_name)));
                    ++tags;
                }
                if (tags <= 1) {
                    if (const u64 home = RegionNamed(name); home != 0) {
                        W<u8>(child + offsetof(SceneNode, dirty_bits), R<u8>(child + offsetof(SceneNode, dirty_bits)) | 1);
                        Reparent(child, home);
                    }
                    if (tags == 0) {
                        CallA(At::DetachEntity, child);
                    }
                }
                NameUnref(name);
            }
            if (expired_any) {
                goto parts;
            }
        }
        // this region's own objects lose all their region tags
        for (u32 i = 0, n = R<u32>(region + offsetof(Region, object_names.count)); i < n; ++i) {
            const u64 o = NamedLive(R<u32>(R<u64>(region + offsetof(Region, object_names)) + 4ull * i));
            if (o == 0) {
                continue;
            }
            AddRef(o);
            if (IsClass(o, At::NamedClass)) {
                u32 next = 0;
                for (u64 tag = NextComponent(o, At::TagClass, next); tag != 0; tag = NextComponent(o, At::TagClass, next)) {
                    if (R<u32>(tag + offsetof(RegionTag, kind_name)) == R<u32>(Global(At::RegionTagKind))) {
                        AddRef(tag);
                        held.push_back(tag);
                    }
                }
                ExpireAll(held);
            }
            Release(o);
        }
    }
parts:
    // its sub-parts (+ 0x38, count + 0x40) unloaded from the last, told whether this was a partial unload (state 2)
    for (s32 k = R<s32>(region + offsetof(Region, sub_parts.count)) - 1; k >= 0; --k) {
        CallA(At::UnloadRegionPart, R<u64>(R<u64>(region + offsetof(Region, sub_parts)) + 8ull * k), region, u64{state == 2 ? 1u : 0u});
    }
    if (R<u32>(region + offsetof(Region, reload_wanted)) != 0) {
        CallA(At::DropRegion, region);
        W<u32>(region + offsetof(Region, reload_wanted), 0);
    }
    return 1ull << 63;
}

// ---- Task:WorldPostAnim (the World task's second method, with world, a, b) ----
namespace {
std::atomic<u64> postanim_runs{0}, postanim_calls[4]{};
// the class walk (Gather) calls these with (object, 0)
u64 PS4_SYSV_ABI PostAnimNode(u64 o, u64) { // nodes flagged for detach (+ 0x25 bit 3)
    if ((R<u8>(o + offsetof(SceneNode, state_flags[1])) & 8) != 0) {
        CallA(At::DetachEntity, o);
    }
    postanim_calls[0].fetch_add(1, std::memory_order_relaxed);
    return 1;
}
u64 PS4_SYSV_ABI PostAnimActive(u64 o, u64) { // active objects (+ 0x30) told the frame's animation is done
    if (R<u32>(o + offsetof(NodeObject, active)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, offsetof(NodeObjectFunctions, step)))(o, 0);
    }
    postanim_calls[1].fetch_add(1, std::memory_order_relaxed);
    return 1;
}
u64 PS4_SYSV_ABI PostAnimDirty(u64 o, u64) { // changed (+ 0x24 bit 0) or pending (+ 0x270) objects updated
    if ((R<u8>(o + offsetof(ChangedObject, changed_bits)) & 1) != 0 || R<u32>(o + offsetof(ChangedObject, pending)) != 0) {
        CallA(At::UpdateChangedObject, o, u64{0});
    }
    postanim_calls[2].fetch_add(1, std::memory_order_relaxed);
    return 1;
}
} // namespace

u64 PS4_SYSV_ABI WorldPostAnim(u64 world, u64 a, u64 b, u64, u64, u64, u64, u64) {
    // the task runner calls it per phase b with a == 0 (a != 0: nothing, done); phases 0-2 walk three classes, phase 3 runs the world
    // transform, the scene update (app + 0xb0) and the scene's listeners (+ 0x3c8, count + 0x3d0, vtable + 0x48); 1 = done, 0 = go on
    postanim_runs.fetch_add(1, std::memory_order_relaxed);
    if (static_cast<u32>(a) != 0) {
        return (1ull << 63) | 1;
    }
    const u32 phase = static_cast<u32>(b);
    const auto walk = [](u64 class_global, u64 fn) { CallA(At::Gather, R<u64>(Global(class_global)), fn, u64{0}); };
    switch (phase) {
    case 0:
        walk(At::NamedClass, reinterpret_cast<u64>(&PostAnimNode));
        return 1ull << 63;
    case 1:
        walk(At::PostAnimationClass, reinterpret_cast<u64>(&PostAnimActive));
        return 1ull << 63;
    case 2:
        walk(At::RigEntityClass, reinterpret_cast<u64>(&PostAnimDirty));
        return 1ull << 63;
    case 3: {
        // the world transform on this world (rdi, which the decompile hides): ours, or the engine's when that part is off
        WorldTransform(0, 0, 0, 0, 0, 0, 0, 0);
        const u64 scene = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
        CallA(At::PhysicsAfterTransforms, scene);
        const u64 listeners = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager)) + offsetof(PhysicsManager, characters));
        for (u32 k = 0, n = R<u32>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager)) + offsetof(PhysicsManager, characters.count)); k < n; ++k) {
            const u64 l = R<u64>(listeners + 8ull * k);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(l, offsetof(PhysicsCharacterFunctions, after_animation)))(l);
        }
        postanim_calls[3].fetch_add(1, std::memory_order_relaxed);
        return (1ull << 63) | 1;
    }
    default:
        return 1ull << 63;
    }
}

namespace {
void EventPhase(u32 phase) {
    event_runs[phase - 1].fetch_add(1, std::memory_order_relaxed);
    const u64 events = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, event_manager));
    const u32 n = R<u32>(events + offsetof(EventManager, handlers.objects.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 h = R<u64>(R<u64>(events + offsetof(EventManager, handlers.objects)) + 8ull * i);
        if (R<u32>(h + offsetof(EventHandler, phase)) == phase) {
            CallA(At::RunEventHandler, h);
            event_handlers[phase - 1].fetch_add(1, std::memory_order_relaxed);
        }
    }
}
} // namespace

u64 PS4_SYSV_ABI EventPrePhysics(u64 a0, u64 a1, u64, u64, u64, u64, u64, u64) {
    if (EventVerifyOn()) {
        return VerifyEventPhase(1, "WorldEventPrePhysics", a0, a1);
    }
    EventPhase(1);
    return 1ull << 63;
}
u64 PS4_SYSV_ABI EventBeginFrame(u64 a0, u64 a1, u64, u64, u64, u64, u64, u64) {
    if (EventVerifyOn()) {
        return VerifyEventPhase(2, "WorldEventBeginFrame", a0, a1);
    }
    EventPhase(2);
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (const u64 effects = NativeEffects::FindHandler(name); effects != 0) { // A17f (native_effects.cpp)
        return effects;
    }
    if (const u64 particles = NativeParticles::FindHandler(name); particles != 0) { // A17g (native_particles.cpp)
        return particles;
    }
    if (const u64 systems = NativeSystems::FindHandler(name); systems != 0) { // A17h (native_systems.cpp)
        return systems;
    }
    if (const u64 scene_draw = NativeSceneDraw::FindHandler(name); scene_draw != 0) { // A1 (native_scene_draw.cpp)
        return scene_draw;
    }
    if (const u64 scene_cull = NativeSceneCull::FindHandler(name); scene_cull != 0) { // A3 (native_scene_cull.cpp)
        return scene_cull;
    }
    if (const u64 spatial = NativeSpatial::FindHandler(name); spatial != 0) { // A17e (native_spatial.cpp)
        return spatial;
    }
    if (n == "world_gom_tick") {
        return reinterpret_cast<u64>(&GameObjectManagerTick);
    }
    if (n == "world_region_tick") {
        return reinterpret_cast<u64>(&RegionTick);
    }
    if (n == "world_step") {
        return reinterpret_cast<u64>(&WorldStep);
    }
    if (n == "world_post_anim") {
        return reinterpret_cast<u64>(&WorldPostAnim);
    }
    if (n == "world_region_unload") {
        return reinterpret_cast<u64>(&RegionUnload);
    }
    if (n == "world_game_step") {
        return reinterpret_cast<u64>(&GameStep);
    }
    if (n == "world_region_load") {
        return reinterpret_cast<u64>(&RegionLoad);
    }
    if (n == "world_event_handler") {
        return reinterpret_cast<u64>(&EventHandlerRun);
    }
    if (n == "world_deferred_drain") {
        return reinterpret_cast<u64>(&DeferredDrain);
    }
    if (n == "world_modifier") {
        return reinterpret_cast<u64>(&ModifierTask);
    }
    if (n == "world_event") {
        return reinterpret_cast<u64>(&EventTask);
    }
    if (n == "world_allocator_sweep") {
        return reinterpret_cast<u64>(&AllocatorSweep);
    }
    if (n == "world_volumes") {
        return reinterpret_cast<u64>(&WorldVolumes);
    }
    if (n == "world_transform") {
        return reinterpret_cast<u64>(&WorldTransform);
    }
    if (n == "world_event_pre_physics") {
        return reinterpret_cast<u64>(&EventPrePhysics);
    }
    if (n == "world_event_begin_frame") {
        return reinterpret_cast<u64>(&EventBeginFrame);
    }
    return 0;
}

/// A u32 of an App sub-object (App + `slot` -> + `field`) for the reports, 0 while the object is not made yet (a report asked for at boot
/// read App + 0xf8 -> + 0x140 before it existed and crashed).
u32 AppField32(u64 slot, u64 field) {
    const u64 app = R<u64>(Global(At::App));
    const u64 o = app != 0 ? R<u64>(app + slot) : 0;
    return o != 0 ? R<u32>(o + field) : 0u;
}

nlohmann::json Report() {
    nlohmann::json gathered = nlohmann::json::array();
    // Task:Game calls app + 0x30's vtable + 0x30: named here so the next step knows its function
    std::string game_target;
    if (const u64 app = R<u64>(Global(At::App)); app != 0 && R<u64>(app + offsetof(GameApp, game_state)) != 0) {
        game_target = fmt::format("{:x}", Binding::GameAddressOf(Vcall(R<u64>(app + offsetof(GameApp, game_state)), offsetof(GameStateFunctions, run))));
    }
    for (const auto& g : step_gathered) {
        gathered.push_back(g.load());
    }
    return {{"event_verify", {{"on", EventVerifyOn()}, {"same", ev_same.load()}, {"differ", ev_differ.load()}, {"handler_runs", ev_runs_checked.load()},
                              {"first", [] { std::scoped_lock lock(ev_lock); return ev_first; }()}}},
            {"game_task_target", game_target},
            {"spatial", NativeSpatial::Report()},
            {"effects", NativeEffects::Report()},
            {"particles", NativeParticles::Report()},
            {"systems", NativeSystems::Report()},
            {"scene_draw", NativeSceneDraw::Report()},
            {"scene_cull", NativeSceneCull::Report()},
            {"post_anim", {{"runs", postanim_runs.load()}, {"nodes", postanim_calls[0].load()}, {"active", postanim_calls[1].load()},
                           {"dirty", postanim_calls[2].load()}, {"finals", postanim_calls[3].load()}}},
            {"game", {{"runs", game_runs.load()}, {"commands", game_commands.load()}, {"saves", game_saves.load()}}},
            {"gom", {{"runs", gom_runs.load()}, {"queued", gom_queued.load()}, {"objects", gom_objects.load()}, {"moved", gom_moved.load()},
                     {"expired", gom_expired.load()}}},
            {"region", {{"runs", region_runs.load()}, {"loads", region_loads.load()}, {"unloads", region_unloads.load()},
                        {"load_body", {{"runs", rload_runs.load()}, {"tags", rload_tags.load()}, {"kept", rload_kept.load()}, {"queued", rload_queued.load()}}},
                        {"unload_body", {{"runs", runload_runs.load()}, {"expired", runload_expired.load()}, {"moved", runload_moved.load()}}}}},
            {"step", {{"runs", step_runs.load()}, {"jobs", step_jobs.load()}, {"gathered", gathered}}},
            {"modifier", {{"runs", modifier_runs.load()}, {"entries_stepped", modifier_items.load()}, {"entry_changes", modifier_moves.load()},
                          {"live", {AppField32(offsetof(GameApp, modifier_manager), offsetof(ModifierManager, modifiers.objects.count)), AppField32(offsetof(GameApp, modifier_manager), offsetof(ModifierManager, stepped_objects.objects.count))}}}},
            {"event_handler", {{"runs", handler_runs.load()}, {"events", handler_events.load()},
                               {"actions", {handler_actions[0].load(), handler_actions[1].load(), handler_actions[2].load(), handler_actions[3].load(),
                                            handler_actions[4].load(), handler_actions[5].load()}}}},
            {"deferred_drain", {{"runs", drain_runs.load()}, {"released", drain_released.load()}, {"full", drain_full.load()}}},
            {"allocator_sweep", {{"runs", sweep_runs.load()}, {"dropped", sweep_dropped.load()}}},
            {"volumes", {{"runs", volume_runs.load()}, {"nodes", volume_nodes.load()}, {"big", volume_big.load()},
                         {"pending", volume_pending.load()}, {"last_total", AppField32(offsetof(GameApp, world), offsetof(World, node_count))}}},
            {"transform", {{"runs", transform_runs.load()}, {"attached", transform_attach.load()}, {"nodes", transform_nodes.load()},
                           {"jobs", transform_jobs.load()}, {"last_total", AppField32(offsetof(GameApp, world), offsetof(World, transforms_done))}}},
            {"events", {{"task", {event_task_runs.load(), event_added.load(), event_dropped.load()}},
                        {"live", AppField32(offsetof(GameApp, event_manager), offsetof(EventManager, handlers.objects.count))},
                        {"pre_physics", {event_runs[0].load(), event_handlers[0].load()}},
                        {"begin_frame", {event_runs[1].load(), event_handlers[1].load()}}}}};
}

} // namespace Core::NativeWorld
