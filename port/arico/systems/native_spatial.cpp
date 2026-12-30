// SPDX-License-Identifier: GPL-2.0-or-later
// Spatial queries and navigation done by our code. Written from the engine's code as it stands in the game program (asm and
// decompile side by side; no decompiler output copied).

#include <xmmintrin.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "arico/binding/physics_body.h"
#include "arico/binding/allocator.h"
#include "arico/binding/delayed_tasks.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/job.h"
#include "arico/binding/navigation.h"
#include "arico/binding/object_lists.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/query_mesh.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/tracking.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/native_guest.h"
#include "arico/systems/native_spatial.h"

namespace Core::NativeSpatial {
using namespace Core::Binding;
using namespace Core::NativeGuest;
namespace {

std::atomic<u64> point_runs{0}, point_queued{0}, tracking_runs{0}, tracking_found{0}, tracking_removed{0}, update_runs{0},
    update_nodes{0};

/// The current view (the game's view slot, or the app's view ring when the game's flag + 0x134 bit 0 says so).
u64 CurrentView() {
    const u64 g = R<u64>(Global(At::Game));
    const u64 views = R<u64>(g + offsetof(GameState, delayed_tasks));
    if ((R<u8>(views + offsetof(DelayedTasks, gather_flags)) & 1) == 0) {
        return R<u64>(views + offsetof(DelayedTasks, current_view));
    }
    const u64 app = R<u64>(Global(At::App));
    return R<u64>(app + offsetof(GameApp, frame_data) + 8ull * R<u32>(app + offsetof(GameApp, frame_data_index)));
}
/// `point` added to the view's point list (view + 0x31e30) by the engine's list push (PushToObjectList: lock, counted push, unlock).
void QueuePoint(u64 point) {
    CallA(At::PushToObjectList, CurrentView() + offsetof(GameView, point_list), point);
}
/// The live object behind a name if it is exactly of the class in `class_global` (no parent classes).
u64 NamedExact(u32 name, u64 class_global) {
    const u64 cls = R<u64>(Global(class_global));
    if (cls == 0) {
        return 0;
    }
    const u64 o = NamedLive(name);
    return o != 0 && R<u64>(o + offsetof(SceneNode, class_record)) == cls ? o : 0;
}
u32 Intern(u64 text, u32 length) {
    const u64 hash = CallA(At::NameHash, Global(text));
    return static_cast<u32>(CallA(At::NameId, Global(text), hash & 0xffffffffu, u64{length}, u64{0}));
}

} // namespace

u64 PS4_SYSV_ABI PointTrackerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    point_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, point_trackers));
    for (u32 i = 0; i < R<u32>(m + offsetof(PointTrackerManager, trackers.count)); ++i) {
        const u64 tracker = R<u64>(R<u64>(m + offsetof(PointTrackerManager, trackers)) + 8ull * i);
        if (R<u32>(tracker + offsetof(PointTracker, references)) == 0) {
            continue;
        }
        const u64 point = R<u64>(tracker + offsetof(PointTracker, point));
        if (R<u32>(point + offsetof(TrackedPoint, active)) == 0) {
            continue;
        }
        QueuePoint(point);
        point_queued.fetch_add(1, std::memory_order_relaxed);
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TrackingTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    tracking_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, tracking_manager));
    // once: Trico ("Condor", exactly of class AnimEntityClass) -> its "condorA_model" child (class RigEntityClass) -> the "cdrA_skin_low" part ->
    // that part's tracking component (class SkinnedClass), kept at the manager's holder + 0x10
    if (R<u64>(R<u64>(m + offsetof(TrackingManager, holder)) + offsetof(TrackingHolder, component)) == 0) {
        const u32 condor_name = Intern(At::CondorName, 6);
        const u64 condor = NamedExact(condor_name, At::AnimEntityClass);
        NameUnref(condor_name);
        if (condor != 0) {
            u32 iterator = 0;
            for (u64 child = CallA(At::NextComponentOfClass, condor, R<u64>(Global(At::RigEntityClass)), reinterpret_cast<u64>(&iterator)); child != 0;
                 child = CallA(At::NextComponentOfClass, condor, R<u64>(Global(At::RigEntityClass)), reinterpret_cast<u64>(&iterator))) {
                if (std::strstr(NameTextOf(R<u32>(child + offsetof(SceneNode, name))), reinterpret_cast<const char*>(Global(At::TextCondorAModel))) == nullptr) {
                    continue;
                }
                const u32 skin_name = Intern(At::TextCdrASkinLow, 0xd);
                const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
                WorldReadLock(world);
                u64 skin = 0;
                for (u32 k = 0, n = R<u32>(child + offsetof(SceneNode, children.count)); k < n; ++k) {
                    const u64 c = R<u64>(R<u64>(child + offsetof(SceneNode, children)) + 8ull * k);
                    if (c != 0 && R<u32>(c + offsetof(SceneNode, part_name)) == skin_name) {
                        skin = c;
                        break;
                    }
                }
                WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
                NameUnref(skin_name);
                if (skin == 0) {
                    continue;
                }
                u32 next = 0;
                const u64 holder = R<u64>(m + offsetof(TrackingManager, holder));
                const u64 tracking = NextComponent(skin, At::SkinnedClass, next);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(holder + offsetof(TrackingHolder, component))).exchange(tracking);
                if (tracking != old) {
                    AddRef(tracking);
                    Release(old);
                }
                tracking_found.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    }
    // under the manager's lock: the finished trackers (+ 8 == 1) taken from the last back, then the tracking component handed to the
    // view when there were any trackers at all
    std::vector<u64> finished;
    CallA(At::TrackingSettle, m);
    if (const s32 n = R<s32>(m + offsetof(TrackingManager, trackers.count)); n != 0) {
        for (s64 k = n; k >= 1; --k) {
            const u64 e = R<u64>(R<u64>(m + offsetof(TrackingManager, trackers)) + 8ull * (k - 1));
            if (R<u32>(e + offsetof(NodeTracker, references)) == 1) {
                AddRef(e);
                finished.push_back(e);
            }
        }
        QueuePoint(R<u64>(m + offsetof(TrackingManager, holder)));
    }
    s32 locked = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(m + offsetof(TrackingManager, list_lock))).compare_exchange_strong(locked, 0);
    for (const u64 e : finished) {
        AddRef(e);
        CallA(At::TrackingEntryStep, m, e);
        Release(e);
    }
    for (const u64 e : finished) {
        Release(e);
    }
    tracking_removed.fetch_add(finished.size(), std::memory_order_relaxed);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TrackingUpdate(u64, u64, u64, u64, u64, u64, u64, u64) {
    update_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, tracking_manager));
    CallA(At::TrackingSettle, m);
    const auto finite = [](float f) { return (std::bit_cast<u32>(f) & 0x7f800000u) != 0x7f800000u; };
    const auto not_nan = [](float f) {
        const u32 b = std::bit_cast<u32>(f);
        return (b & 0x7f800000u) != 0x7f800000u || (b & 0x7fffffu) == 0;
    };
    const float tiny = R<float>(Global(At::Number1EMinus05_8)), three = R<float>(Global(At::NumberMinus3_3)), half = R<float>(Global(At::NumberMinus0_5_3));
    for (s64 i = R<s32>(m + offsetof(TrackingManager, trackers.count)) - 1; i >= 0; --i) {
        const u64 e = R<u64>(R<u64>(m + offsetof(TrackingManager, trackers)) + 8ull * i);
        if ((R<u8>(e + offsetof(NodeTracker, stop_bits)) & 1) != 0) {
            continue;
        }
        const u64 node = R<u64>(e + offsetof(NodeTracker, node));
        if (node == 0 || (R<u8>(node + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        // the record (0xf0 bytes each): position + 0, first axis + 0x10 (finite), second axis + 0x20 (no NaN), both longer than ~0.003
        const u64 rec = R<u64>(R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, tracking_manager)) + offsetof(TrackingManager, holder)) + offsetof(TrackingHolder, records)) + sizeof(TrackingRecord) * static_cast<u64>(i);
        const float ax = R<float>(rec + offsetof(TrackingRecord, first_axis)), ay = R<float>(rec + offsetof(TrackingRecord, first_axis[1])), az = R<float>(rec + offsetof(TrackingRecord, first_axis[2]));
        if (!finite(ax) || !finite(ay) || !finite(az)) {
            continue;
        }
        const float bx = R<float>(rec + offsetof(TrackingRecord, second_axis)), by = R<float>(rec + offsetof(TrackingRecord, second_axis[1])), bz = R<float>(rec + offsetof(TrackingRecord, second_axis[2]));
        if (!not_nan(bx) || !not_nan(by) || !not_nan(bz)) {
            continue;
        }
        if (!(ay * ay + ax * ax + az * az > tiny) || !(by * by + bx * bx + bz * bz > tiny)) {
            continue;
        }
        alignas(16) float frame[16];
        std::memcpy(&frame[0], reinterpret_cast<const void*>(rec + offsetof(TrackingRecord, first_axis)), 16);
        std::memcpy(&frame[4], reinterpret_cast<const void*>(rec + offsetof(TrackingRecord, second_axis)), 16);
        const float cx = bz * ay - by * az, cy = bx * az - ax * bz, cz = ax * by - bx * ay;
        const float len2 = cy * cy + cx * cx + cz * cz;
        // the engine's one Newton step on the hardware estimate: r * -0.5 * (r * r * len2 - 3)
        const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
        const float inv = (r * r * len2 + three) * (r * half);
        frame[8] = inv * cx;
        frame[9] = inv * cy;
        frame[10] = inv * cz;
        frame[11] = 0.f;
        std::memcpy(&frame[12], reinterpret_cast<const void*>(rec), 16);
        CallA(At::PlaceNodeByMatrix, node, reinterpret_cast<u64>(frame), u64{0});
        WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        CallA(At::Refresh, node);
        WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        CallA(At::RefreshNodeTree, node, u64{0});
        WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        update_nodes.fetch_add(1, std::memory_order_relaxed);
    }
    s32 locked = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(m + offsetof(TrackingManager, list_lock))).compare_exchange_strong(locked, 0);
    return 1ull << 63;
}

namespace {
std::atomic<u64> path_runs{0}, path_steps{0}, path_dropped{0}, volume_runs{0}, volume_jobs{0}, volume_steps{0};

/// A volume batch (our job body). `p` is the job + 0x30: the volume array at + 0x10, the frame time + 0x18,
/// the first index + 0x1c, the count + 0x20. Each volume not asleep (vtable + 0x110 bit 1) is stepped (vtable + 0x50, time in xmm0).
void PS4_SYSV_ABI VolumeBatch(u64 p) {
    const u32 n = R<u32>(p + offsetof(VolumeTask, count));
    if (n == 0) {
        return;
    }
    const float dt = R<float>(p + offsetof(VolumeTask, frame_time));
    const u64 first = R<u64>(R<u64>(p + offsetof(VolumeTask, volumes))) + 8ull * static_cast<u64>(R<s32>(p + offsetof(VolumeTask, first)));
    for (u32 k = 0; k < n; ++k) {
        const u64 v = R<u64>(first + 8ull * k);
        if ((reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(v, offsetof(VolumeFunctions, state)))(v) & 2) == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(v, offsetof(VolumeFunctions, step)))(v, dt);
        }
    }
    volume_steps.fetch_add(n, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI PathManagerRun(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    path_runs.fetch_add(1, std::memory_order_relaxed);
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, real_step));
    // first run: the path settings named at + 0xc0 loaded when asked (+ 0x98 bit 1), then the manager marked ready (bit 0)
    if ((R<u32>(m + offsetof(PathManager, state_bits)) & 1) == 0) {
        if ((R<u32>(m + offsetof(PathManager, state_bits)) & 2) != 0) {
            CallA(At::PathLoadNamed, m, reinterpret_cast<u64>(NameTextOf(R<u32>(m + offsetof(PathManager, settings_name)))));
            CallA(At::PrintLog, m, Global(At::TextPathManager), reinterpret_cast<u64>(NameTextOf(R<u32>(m + offsetof(PathManager, settings_name)))));
            W<u32>(m + offsetof(PathManager, state_bits), R<u32>(m + offsetof(PathManager, state_bits)) & ~2u);
        }
        W<u32>(m + offsetof(PathManager, state_bits), R<u32>(m + offsetof(PathManager, state_bits)) | 1);
    }
    // the paths (+ 0xa0, under its lock) from the last: live ones (+ 0x24 bit 0) stepped (vtable + 0x58, time in xmm0), others removed
    const u64 paths = m + offsetof(PathManager, paths);
    ArrayLock(paths);
    for (s32 i = R<s32>(paths + offsetof(GameArray, count)) - 1; i >= 0; --i) {
        const u64 path = R<u64>(R<u64>(paths) + 8ull * static_cast<u32>(i));
        if ((R<u8>(path + offsetof(GamePath, live_bits)) & 1) == 0) {
            CallA(At::PathRemoveAt, paths, u64{static_cast<u32>(i)});
            path_dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(path, offsetof(GamePathFunctions, step)))(path, dt);
            path_steps.fetch_add(1, std::memory_order_relaxed);
        }
    }
    s32 was = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(m + offsetof(PathManager, paths.lock))).compare_exchange_strong(was, 0);
    W<float>(m + offsetof(PathManager, run_time), dt + R<float>(m + offsetof(PathManager, run_time)));
    return (1ull << 63) | static_cast<u32>(was);
}

u64 PS4_SYSV_ABI VolumeManagerRun(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    volume_runs.fetch_add(1, std::memory_order_relaxed);
    // the volumes' managed lists (at + 0x98: new + 0, dropped + 8, live + 0x10, array + 0x18, new-list lock + 0x34; link + 0x238) settled
    // under the array lock, the live count kept at + 0xc8
    const u64 l = m + offsetof(VolumeManager, volumes);
    ArrayLock(l + offsetof(ObjectLists, objects));
    Settle(l, ListSet{offsetof(ObjectLists, fresh), offsetof(ObjectLists, dropped), offsetof(ObjectLists, live), offsetof(ObjectLists, objects), offsetof(ObjectLists, fresh_lock), offsetof(GameVolume, next)}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(l + offsetof(ObjectLists, live_count), R<u32>(l + offsetof(ObjectLists, objects.count)));
    ArrayUnlock(l + offsetof(ObjectLists, objects));
    // the live volumes stepped in jobs of at least 16 (count / 16 + 1 when larger)
    const u32 dt_bits = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, real_step));
    const u32 batch = std::max<u32>(16, (R<u32>(m + offsetof(VolumeManager, volumes.live_count)) >> 4) + 1);
    struct alignas(8) Description {
        u64 function, zero0, zero1, zero2;
    } description{reinterpret_cast<u64>(&VolumeBatch), 0, 0, 0};
    u32 left = R<u32>(m + offsetof(VolumeManager, volumes.objects.count)), first = 0;
    while (left != 0) {
        const u32 n = std::min(batch, left);
        const u64 job = CallA(At::NewJob, reinterpret_cast<u64>(&description));
        W<u64>(job + offsetof(VolumeJob, task.owner_handle), 0);
        W<u64>(job + offsetof(VolumeJob, task), Global(At::VolumeTaskFunctions));
        W<u64>(job + offsetof(VolumeJob, task.volumes), m + offsetof(VolumeManager, volumes.objects));
        W<u32>(job + offsetof(VolumeJob, task.frame_time), dt_bits);
        W<u32>(job + offsetof(VolumeJob, task.first), first);
        W<u32>(job + offsetof(VolumeJob, task.count), n);
        const u64 owner = R<u64>(job + offsetof(VolumeJob, owner));
        W<u64>(job + offsetof(VolumeJob, task.owner_handle), owner != 0 ? (u64{R<u32>(owner + offsetof(JobOwner, handle_high))} << 32) | R<u32>(owner + offsetof(JobOwner, handle_low)) : 0);
        SubmitJob(job);
        volume_jobs.fetch_add(1, std::memory_order_relaxed);
        first += n;
        left -= n;
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> navmesh_runs{0}, navmesh_handoffs{0}, navmesh_bodies{0}, navmesh_meshes{0};
/// An engine array of counted pointers (data + 0, count + 8, capacity + 0xc, allocator + 0x10) emptied (references dropped) and its
/// storage set to exactly `n` entries, as the engine does before refilling it.
void ResetCounted(u64 array, u32 n) {
    for (u32 i = 0; i < R<u32>(array + offsetof(GameArray, count)); ++i) {
        const u64 slot = R<u64>(array) + 8ull * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    W<u32>(array + offsetof(GameArray, count), 0);
    if (R<u32>(array + offsetof(GameArray, capacity)) == n) {
        return;
    }
    W<u32>(array + offsetof(GameArray, capacity), n);
    const u64 data = R<u64>(array);
    u64 fresh;
    if (data != 0) {
        const u64 a = AllocatorAt(AllocatorIndexOf(data));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, 8ull * n, 8, 1);
    } else {
        const u64 a = AllocatorAt(R<u32>(array + offsetof(GameArray, allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, 8ull * n, 8, 1);
    }
    W<u64>(array, fresh);
}
} // namespace

u64 PS4_SYSV_ABI NavmeshManagerRun(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    navmesh_runs.fetch_add(1, std::memory_order_relaxed);
    // only with navmeshes loaded (+ 0xa0) and when the updater thread is idle (its flag + 0xf8 taken here, released by the thread)
    if (R<u32>(m + offsetof(NavmeshManager, meshes.count)) == 0) {
        return 1ull << 63;
    }
    u32 idle = 0;
    if (!std::atomic_ref<u32>(*reinterpret_cast<u32*>(m + offsetof(NavmeshManager, updater_busy))).compare_exchange_strong(idle, 1)) {
        return 1ull << 63;
    }
    // the bodies that block navigation (class ChainBodyClass: active + 0x30 with a shape + 0x58 that is moving (+ 0x58 bit 61), or flagged
    // + 0x63 bit 5, or + 0xaa bits 0-2) handed over in + 0xc8
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } all{0, 0, 0, 0, 0};
    if (const u64 a = R<u64>(ThreadAllocatorPlace()); a != 0) {
        all.allocator = R<u32>(a + offsetof(HeapAllocator, table_index));
    }
    CallA(At::LiveObjectsOfClass, R<u64>(Global(At::ChainBodyClass)), reinterpret_cast<u64>(&all));
    const u64 bodies = m + offsetof(NavmeshManager, blocking_bodies);
    ResetCounted(bodies, all.count);
    for (u32 i = 0; i < all.count; ++i) {
        const u64 b = R<u64>(all.data + 8ull * i);
        const u64 shape = R<u64>(b + offsetof(BlockingBody, shape));
        if (R<u32>(b + offsetof(BlockingBody, active)) == 0 || static_cast<u32>(shape) == 0) {
            continue;
        }
        if (((shape >> 61) & 1) == 0 && (R<u8>(b + offsetof(BlockingBody, motion_bits)) & 0x20) == 0 && (R<u8>(b + offsetof(BlockingBody, blocking_bits)) & 7) == 0) {
            continue;
        }
        AddRef(b);
        u64 slot = b;
        CallA(At::PushNearBody, bodies, reinterpret_cast<u64>(&slot));
        Release(b);
        navmesh_bodies.fetch_add(1, std::memory_order_relaxed);
    }
    // the live navmeshes (+ 0x98, count + 0xa0; + 0x24 bit 0) in + 0xe0
    const u32 n = R<u32>(m + offsetof(NavmeshManager, meshes.count));
    const u64 meshes = m + offsetof(NavmeshManager, handed_meshes);
    ResetCounted(meshes, n);
    for (u32 i = 0; i < n; ++i) {
        const u64 mesh = R<u64>(R<u64>(m + offsetof(NavmeshManager, meshes)) + 8ull * i);
        if ((R<u8>(mesh + offsetof(Navmesh, live_bits)) & 1) == 0) {
            continue;
        }
        AddRef(mesh);
        u64 slot = mesh;
        CallA(At::PushNearMesh, meshes, reinterpret_cast<u64>(&slot));
        Release(mesh);
        navmesh_meshes.fetch_add(1, std::memory_order_relaxed);
    }
    if (all.data != 0) {
        FreeBlock(all.data);
    }
    CallA(At::SignalSema, R<u64>(m + offsetof(NavmeshManager, updater_semaphore)), u64{1}); // sceKernelSignalSema: the NavmeshUpdater thread goes
    navmesh_handoffs.fetch_add(1, std::memory_order_relaxed);
    return 1ull << 63;
}

namespace {
std::atomic<u64> nearest_runs{0}, nearest_jobs{0};
} // namespace

u64 PS4_SYSV_ABI MeshNearestTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    nearest_runs.fetch_add(1, std::memory_order_relaxed);
    // the nearest-point queries (array NearestPointQueries), one engine job (NearestPointJobEntry) each, under the array's lock
    const u64 queries = Global(At::NearestPointQueries);
    ArrayLock(queries);
    for (u32 i = 0; i < R<u32>(queries + offsetof(GameArray, count)); ++i) {
        const u64 q = R<u64>(R<u64>(queries) + 8ull * i);
        Job(Global(At::NearestPointJobEntry), 0x50, At::NearestPointJobFunctions, [q](u64 job) { W<u64>(job + offsetof(NearestPointJob, query), q); });
        nearest_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    ArrayUnlock(queries);
    return 1ull << 63;
}

namespace {
std::atomic<u64> after_runs{0}, after_sections{0}, after_hits{0}, after_jobs{0};
/// The first usable node (+ 0xb4 >= 0, 0xc0 bytes each) of a record slot (0x1c bytes: active + 0, first + 4, count + 8), or `none`.
s32 FirstNode(u64 slot, u64 nodes, s32 none) {
    if (R<u32>(slot) == 0) {
        return none;
    }
    const s32 first = R<s32>(slot + offsetof(NodeSlot, first));
    const u32 count = R<u32>(slot + offsetof(NodeSlot, count));
    for (u32 k = 1; k <= count; ++k) {
        const s32 candidate = first + static_cast<s32>(k) - 1;
        if (R<s32>(nodes + sizeof(QueryContact) * static_cast<u64>(static_cast<s64>(candidate)) + offsetof(QueryContact, triangle)) >= 0) {
            return candidate;
        }
    }
    return none;
}
/// The section's hit-pair array (+ 0x130: 0x1c-byte entries, count + 0x138, capacity + 0x13c, allocator + 0x140) given `capacity`
/// entries (bytes = capacity / 2 * 0x38, as the engine computes from the hit count).
void SizeHitPairs(u64 s, u32 capacity) {
    if (R<u32>(s + offsetof(MeshSection, node_slots.capacity)) == capacity) {
        return;
    }
    W<u32>(s + offsetof(MeshSection, node_slots.capacity), capacity);
    const u64 data = R<u64>(s + offsetof(MeshSection, node_slots));
    const u64 bytes = u64{capacity / 2} * (sizeof(NodeSlot) * 2);
    u64 fresh;
    if (data != 0) {
        const u64 a = AllocatorOf(data);
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, bytes, 4, 1);
    } else {
        const u64 a = AllocatorAt(R<u32>(s + offsetof(MeshSection, node_slots.allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, 4, 1);
    }
    W<u64>(s + offsetof(MeshSection, node_slots), fresh);
}
} // namespace

u64 PS4_SYSV_ABI MeshAfterTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    after_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 sections = Global(At::QuerySections), meshes = Global(At::QueryMeshes);
    ArrayLock(sections);
    for (u32 i = 0; i < R<u32>(sections + offsetof(GameArray, count)); ++i) {
        const u64 s = R<u64>(R<u64>(sections) + 8ull * i);
        const u64 mesh = R<u64>(s + offsetof(MeshSection, mesh));
        bool known = false;
        for (u32 k = 0; k < R<u32>(meshes + offsetof(GameArray, count)) && !known; ++k) {
            known = R<u64>(R<u64>(meshes) + 8ull * k) == mesh;
        }
        if (!known) {
            continue;
        }
        after_sections.fetch_add(1, std::memory_order_relaxed);
        // the section's record slot (index + 0x40 into the mesh's slots + 0x248) or else slot (~index & 1): its first usable node
        const u64 slots = R<u64>(mesh + offsetof(QueryMesh, node_slots));
        const s32 index = R<s32>(s + offsetof(MeshSection, slot_index));
        const u64 slot = slots + sizeof(NodeSlot) * static_cast<u64>(static_cast<s64>(index));
        const u64 nodes = R<u64>(mesh + offsetof(QueryMesh, nodes));
        s32 hit = -1;
        if (R<u32>(slot) != 0) {
            hit = FirstNode(slot, nodes, -1);
            if (hit < 0) {
                hit = FirstNode(slots + sizeof(NodeSlot) * (~static_cast<u32>(index) & 1u), nodes, hit);
            }
        }
        if (hit < 0) {
            W<u32>(s + offsetof(MeshSection, hits.count), 0);
            W<u32>(s + offsetof(MeshSection, nodes.count), 0);
            W<u32>(s + offsetof(MeshSection, node_slots.count), 0);
            SizeHitPairs(s, 0);
            continue;
        }
        after_hits.fetch_add(1, std::memory_order_relaxed);
        const u64 node = nodes + sizeof(QueryContact) * static_cast<u64>(hit);
        W<u32>(s + offsetof(MeshSection, triangle), R<u32>(node + offsetof(QueryContact, triangle)));
        W<u32>(s + offsetof(MeshSection, on_later_node), hit > 0 ? 1 : 0);
        // the engine copies the slot's first node (not the usable one) here
        std::memcpy(reinterpret_cast<void*>(s + offsetof(MeshSection, node_position)),
                    reinterpret_cast<const void*>(nodes + sizeof(QueryContact) * static_cast<u64>(static_cast<s64>(R<s32>(slot + offsetof(NodeSlot, first))))), 16);
        const u64 frame = R<u64>(mesh + offsetof(QueryMesh, triangles.records)) + sizeof(TriangleRecord) * static_cast<u64>(static_cast<s64>(R<s32>(node + offsetof(QueryContact, triangle))));
        CallA(At::MeshSectionFrame, frame, s + offsetof(MeshSection, frame), R<u64>(frame + offsetof(TriangleRecord, object)), R<u64>(frame + offsetof(TriangleRecord, other_object)), frame + offsetof(TriangleRecord, frame_values), u64{R<u32>(frame + offsetof(TriangleRecord, part))}, node);
        const float a = R<float>(s + offsetof(MeshSection, direction)), b = R<float>(s + offsetof(MeshSection, direction[1])), c = R<float>(s + offsetof(MeshSection, direction[2]));
        const u32 d = R<u32>(s + offsetof(MeshSection, direction[3]));
        W<u32>(s + offsetof(MeshSection, hits.count), 0);
        // each probe point (+ 0x10, 16 bytes each, count + 0x18) placed in the mesh's frame and resolved against the node; the chosen
        // probe (+ 0x34, or all when negative) kept in the hits (+ 0x100, 0x90 bytes each)
        alignas(16) u8 origin[16];
        std::memcpy(origin, reinterpret_cast<const void*>(mesh + offsetof(QueryMesh, rotation)), 16);
        for (u32 k = 0; k < R<u32>(s + offsetof(MeshSection, probes.count)); ++k) {
            alignas(16) u8 placed[16], point[16], world[16], result[sizeof(ProbeHit)];
            CallA(At::MulQuat, reinterpret_cast<u64>(placed), reinterpret_cast<u64>(origin), s + offsetof(MeshSection, placement));
            const u64 p = R<u64>(s + offsetof(MeshSection, probes)) + sizeof(Float4) * k;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(At::PointFromFloats))(reinterpret_cast<u64>(point), R<float>(p),
                                                                                             R<float>(p + offsetof(Float4, y)), R<float>(p + offsetof(Float4, z)));
            CallA(At::MulQuat, reinterpret_cast<u64>(world), reinterpret_cast<u64>(placed), reinterpret_cast<u64>(point));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(At::NearestOnMesh))(
                reinterpret_cast<u64>(result), node, reinterpret_cast<u64>(world), R<float>(s + offsetof(MeshSection, radius)), 0.f);
            if (const s32 chosen = R<s32>(s + offsetof(MeshSection, chosen_probe)); chosen < 0 || k == static_cast<u32>(chosen)) {
                CallA(At::PushMeshHit, s + offsetof(MeshSection, hits), reinterpret_cast<u64>(result));
            }
        }
        const u32 hits = R<u32>(s + offsetof(MeshSection, hits.count));
        W<u32>(s + offsetof(MeshSection, nodes.count), 0);
        W<u32>(s + offsetof(MeshSection, node_slots.count), 0);
        SizeHitPairs(s, hits * 2);
        if (hits * 2 != 0) {
            W<u32>(s + offsetof(MeshSection, node_slots.count), hits * 2);
            for (u32 k = 0; k < R<u32>(s + offsetof(MeshSection, node_slots.count)); ++k) {
                std::memset(reinterpret_cast<void*>(R<u64>(s + offsetof(MeshSection, node_slots)) + sizeof(NodeSlot) * k), 0, sizeof(NodeSlot));
            }
        }
        // one job (engine body QueryMeshJobEntry) per hit
        for (u32 j = 0; j < R<u32>(s + offsetof(MeshSection, hits.count)); ++j) {
            Job(Global(At::QueryMeshJobEntry), 0x50, At::QueryMeshJobFunctions, [&](u64 job) {
                W<u64>(job + offsetof(MeshHitJob, nodes), s + offsetof(MeshSection, nodes));
                W<u64>(job + offsetof(MeshHitJob, node_slots), s + offsetof(MeshSection, node_slots));
                W<u32>(job + offsetof(MeshHitJob, hit_index), j);
                W<u64>(job + offsetof(MeshHitJob, result_list), s + offsetof(MeshSection, result_list));
                W<u64>(job + offsetof(MeshHitJob, triangles), mesh + offsetof(QueryMesh, triangles.records));
                W<u64>(job + offsetof(MeshHitJob, hit), R<u64>(s + offsetof(MeshSection, hits)) + sizeof(ProbeHit) * j);
                W<u64>(job + offsetof(MeshHitJob, surface_mask), R<u64>(s + offsetof(MeshSection, surface_mask)));
                W<u32>(job + offsetof(MeshHitJob, hit_settings[1]), R<u32>(s + offsetof(MeshSection, hit_settings[1])));
                W<float>(job + offsetof(MeshHitJob, direction), -a);
                W<float>(job + offsetof(MeshHitJob, direction[1]), -b);
                W<float>(job + offsetof(MeshHitJob, direction[2]), -c);
                W<u32>(job + offsetof(MeshHitJob, direction[3]), d);
                W<u32>(job + offsetof(MeshHitJob, triangle), R<u32>(s + offsetof(MeshSection, triangle)));
                W<u64>(job + offsetof(MeshHitJob, owner_word), R<u64>(s + offsetof(MeshSection, owner_word)));
            });
            after_jobs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ArrayUnlock(sections);
    return 1ull << 63;
}

namespace {
std::atomic<u64> before_runs{0}, before_meshes{0}, before_sections{0}, before_tris{0}, before_swept{0}, before_hits{0};
#pragma clang fp contract(off)
// MeshSectionBeforeQuery_Tick with query meshes, ours. Written from the asm (no FMA; rsqrtss + one Newton step as the engine).
float BqG(u64 address) {
    return R<float>(Global(address));
}
/// 1 / sqrt(l) as the engine writes it: (y y l - 3) (y * -0.5), y = rsqrtss(l).
float BqNewton(float l) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(l)));
    return (y * y * l + BqG(At::NumberMinus3_4)) * (y * BqG(At::NumberMinus0_5_4));
}
/// The same, 0 unless l - 1e-10 > 0.
float BqNewtonOrZero(float l) {
    return l + BqG(At::NumberMinus1EMinus10) > 0.f ? BqNewton(l) : 0.f;
}
bool BqZeroOrNan(float x) { // ucomiss x, 0 sets ZF for 0 and for NaN
    return !(x < 0.f || x > 0.f);
}
float BqMin(float a, float b) { // minss
    return a < b ? a : b;
}
float BqMax(float a, float b) { // maxss
    return a > b ? a : b;
}
s32 BqCvt32(float f) { // cvttss2si r32 (out of range / NaN: 0x80000000)
    return f >= -2147483648.f && f < 2147483648.f ? static_cast<s32>(f) : static_cast<s32>(0x80000000u);
}
s64 BqCvt64(float f) { // cvttss2si r64
    return f >= -9223372036854775808.f && f < 9223372036854775808.f ? static_cast<s64>(f) : static_cast<s64>(0x8000000000000000ull);
}
u32 BqTlsAllocator() {
    const u64 a = R<u64>(ThreadAllocatorPlace());
    return a != 0 ? R<u32>(a + offsetof(HeapAllocator, table_index)) : 0;
}
u32 BqAllocator() { // the scratch allocator ([QueryScratchAllocator] when set, else the thread's)
    const u64 a = R<u64>(Global(At::QueryScratchAllocator));
    return a != 0 ? R<u32>(a + offsetof(HeapAllocator, table_index)) : BqTlsAllocator();
}
u64 BqAlloc(u32 index, u64 bytes, u64 align) {
    const u64 a = AllocatorAt(index);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, align, 1);
}
u64 BqRealloc(u64 data, u64 bytes, u64 align) {
    const u64 a = AllocatorOf(data);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, bytes, align, 1);
}
/// A growth step of the engine's arrays: count + min(count / 2 + 1, cap_step), at most 0x1fffffff.
u32 BqGrow(u32 count, u32 cap_step) {
    u32 step = (count >> 1) + 1;
    step = step < cap_step ? step : cap_step;
    const u32 capacity = step + count;
    return capacity < 0x1fffffff ? capacity : 0x1fffffff;
}
/// A local engine array (data, count, capacity, allocator index).
struct BqArray {
    u64 data = 0;
    u32 count = 0, capacity = 0, allocator = 0, pad = 0;
};
/// The heading (row 0 of the body's rotation as the engine reads it: x, y, z, and w = 1) from the quaternion at q.
void BqHeading(u64 q, float* h) {
    const float a = R<float>(q), b = R<float>(q + offsetof(Float4, y)), c = R<float>(q + offsetof(Float4, z)), d = R<float>(q + offsetof(Float4, w));
    const float a2 = a * a, b2 = b * b, c2 = c * c, d2 = d * d;
    const float inv = BqG(At::Number1_5) / ((b2 + a2) + (c2 + d2));
    const float t = ((b2 - a2) - c2) + d2;
    const float twice = inv + inv;
    h[0] = (b * a - d * c) * twice;
    h[1] = inv * t;
    h[2] = (d * a + c * b) * twice;
    h[3] = 1.f;
}
/// The heading handed on: the mesh's own direction (+ 0xe0..0xec) unless its x, y, z are all zero (or NaN), then minus the body's.
void BqDirection(u64 mesh, const float* h, float* out) {
    const float x = R<float>(mesh + offsetof(QueryMesh, direction)), y = R<float>(mesh + offsetof(QueryMesh, direction[1])), z = R<float>(mesh + offsetof(QueryMesh, direction[2]));
    if (BqZeroOrNan(x) && BqZeroOrNan(y) && BqZeroOrNan(z)) {
        out[0] = -h[0], out[1] = -h[1], out[2] = -h[2], out[3] = h[3];
        return;
    }
    out[0] = x, out[1] = y, out[2] = z, out[3] = R<float>(mesh + offsetof(QueryMesh, direction[3]));
}
/// The turn that brings the forward axis (QueryForwardX..) onto the direction seen from the mesh (+ 0xd0 set), else identity.
void BqTurn(u64 mesh, const float* dir, float* q) {
    std::memcpy(q, reinterpret_cast<const void*>(Global(At::QueryTurnDefault)), 16);
    if (R<u32>(mesh + offsetof(QueryMesh, turns)) == 0) {
        return;
    }
    alignas(16) float a[4] = {-dir[0], -dir[1], -dir[2], dir[3]};
    alignas(16) float b[4] = {-R<float>(mesh + offsetof(QueryMesh, rotation)), -R<float>(mesh + offsetof(QueryMesh, rotation[1])), -R<float>(mesh + offsetof(QueryMesh, rotation[2])), R<float>(mesh + offsetof(QueryMesh, rotation[3]))};
    alignas(16) float local[4];
    CallA(At::RotateVector, reinterpret_cast<u64>(local), reinterpret_cast<u64>(a), reinterpret_cast<u64>(b));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float)>(Global(At::RotationBetween))(
        reinterpret_cast<u64>(q), BqG(At::QueryForwardX), BqG(At::QueryForwardY), BqG(At::QueryForwardZ), local[0], local[1], local[2]);
}
/// A triangle's unit normal and plane distance from three points (x, y, z at + 0, + 0x10, + 0x20), the engine's operation order.
void BqPlane(u64 v, float* n, float& d) {
    const float x0 = R<float>(v), y0 = R<float>(v + offsetof(TriangleCorners, first[1])), z0 = R<float>(v + offsetof(TriangleCorners, first[2]));
    const float x1 = R<float>(v + offsetof(TriangleCorners, second)), y1 = R<float>(v + offsetof(TriangleCorners, second[1])), z1 = R<float>(v + offsetof(TriangleCorners, second[2]));
    const float x2 = R<float>(v + offsetof(TriangleCorners, third)), y2 = R<float>(v + offsetof(TriangleCorners, third[1])), z2 = R<float>(v + offsetof(TriangleCorners, third[2]));
    const float dz1 = z1 - z0, dz2 = z2 - z0, dx1 = x1 - x0, dy1 = y1 - y0, dy2 = y2 - y0, dx2 = x2 - x0;
    const float nx = dz2 * dy1 - dy2 * dz1;
    const float ny = dx2 * dz1 - dz2 * dx1;
    const float nz = dy2 * dx1 - dx2 * dy1;
    const float r = BqNewtonOrZero((nx * nx + nz * nz) + ny * ny);
    n[0] = r * nx, n[1] = r * ny, n[2] = r * nz;
    d = -(n[2] * z0 + (n[0] * x0 + y0 * n[1]));
}
bool BqFlat(const float* n) {
    return BqZeroOrNan(n[0]) && BqZeroOrNan(n[1]) && BqZeroOrNan(n[2]);
}

/// The triangle records (+ 0x1d0 list, records + 0x1d8: 0x70 bytes, count + 0x1e0) of the mesh's own triangles ([[mesh + 0x10] + 0x120],
/// 0xb0 bytes each) with each one's surface mask from the filters (mesh + 0x88 ? + 0x90 : none), then TriangleListAddFound adds those of the found
/// objects; then the grid (+ 0x1f0, cells of 0.2 over the box + 0x200 .. + 0x21f) of record lists.
void BqTriangles(u64 mesh, BqArray& found, const float* box) {
    const u64 list = mesh + offsetof(QueryMesh, triangles);
    CallA(At::TriangleListClear, list);
    W<u32>(mesh + offsetof(QueryMesh, triangles.records.count), 0);
    if (R<u32>(mesh + offsetof(QueryMesh, triangles.records.capacity)) != 0) {
        W<u32>(mesh + offsetof(QueryMesh, triangles.records.capacity), 0);
        const u64 data = R<u64>(mesh + offsetof(QueryMesh, triangles.records));
        W<u64>(mesh + offsetof(QueryMesh, triangles.records), data != 0 ? BqRealloc(data, 0, 0x10) : BqAlloc(R<u32>(mesh + offsetof(QueryMesh, triangles.records.allocator)), 0, 0x10));
    }
    alignas(16) BqArray a{}, b{};
    a.allocator = BqAllocator();
    b.allocator = BqAllocator();
    const bool own_filters = R<u32>(mesh + offsetof(QueryMesh, has_filters)) != 0;
    const u64 filters = own_filters ? mesh + offsetof(QueryMesh, filters) : reinterpret_cast<u64>(&a);
    if (R<u32>(R<u64>(mesh + offsetof(QueryMesh, given_triangles)) + offsetof(GivenTriangles, count)) != 0) {
        CallA(At::TriangleListAddGiven, list, R<u64>(mesh + offsetof(QueryMesh, given_triangles)), filters, R<u64>(mesh + offsetof(QueryMesh, triangle_settings)));
    } else if (const u64 tris = R<u64>(R<u64>(mesh + offsetof(QueryMesh, body)) + offsetof(QueryBody, triangles)); R<u32>(tris + offsetof(BodyTriangles, triangles.count)) != 0) {
        u32 slot = R<u32>(mesh + offsetof(QueryMesh, triangles.records.count));
        CallA(At::TriangleRecordsGrow, mesh + offsetof(QueryMesh, triangles.records), u64{R<u32>(tris + offsetof(BodyTriangles, triangles.count))});
        for (u32 i = 0; i < R<u32>(tris + offsetof(BodyTriangles, triangles.count)); ++i, ++slot) {
            const u64 e = R<u64>(tris + offsetof(BodyTriangles, triangles)) + sizeof(BodyTriangle) * i;
            const u64 from = R<u32>(tris + offsetof(BodyTriangles, objects.count)) != 0 ? R<u64>(tris + offsetof(BodyTriangles, objects)) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(e + offsetof(BodyTriangle, object_index)))) : tris + offsetof(BodyTriangles, single_object);
            const u64 o = R<u64>(from);
            const u64 c = R<u64>(o + offsetof(NodeObject, owner_node));
            u64 comp = 0;
            if (c != 0) {
                u32 next = 0;
                comp = NextComponent(c, At::SurfaceClass, next);
            }
            float n[3], d;
            BqPlane(e, n, d);
            if (BqFlat(n)) {
                continue;
            }
            before_tris.fetch_add(1, std::memory_order_relaxed);
            const u32 index = R<u32>(e + offsetof(BodyTriangle, part));
            u32 mask = 0xffffffffu;
            if (const u32 nf = R<u32>(filters + offsetof(GameArray, count)); nf != 0) {
                u32 hit = 0, miss = 0;
                const u64 fd = R<u64>(filters);
                for (u32 j = 0; j < nf; ++j) {
                    const u64 f = fd + sizeof(SurfaceFilter) * j;
                    if (const u32 names = R<u32>(f + offsetof(SurfaceFilter, part_names.count)); names != 0) {
                        if (c == 0) {
                            continue;
                        }
                        bool named = false;
                        for (u32 k = 0; k < names && !named; ++k) {
                            named = R<u32>(R<u64>(f + offsetof(SurfaceFilter, part_names)) + 4ull * k) == R<u32>(c + offsetof(SceneNode, part_name));
                        }
                        if (!named) {
                            continue;
                        }
                    }
                    const u32 values = R<u32>(f + offsetof(SurfaceFilter, values.count));
                    if (values == 0) {
                        continue;
                    }
                    bool matched = false;
                    if (comp != 0) {
                        const u64 s = R<u64>(comp + offsetof(SurfaceComponent, surface_data));
                        const u64 at = R<u64>(s + offsetof(SurfaceSet, source)) == 0 || R<u32>(s + offsetof(SurfaceSet, source_state)) - 1u < 2u ? s + offsetof(SurfaceSet, values) : R<u64>(R<u64>(s + offsetof(SurfaceSet, source)) + offsetof(SurfaceSource, shared)) + offsetof(SharedSurfaces, values);
                        const u64 kind = Global(At::SurfaceKinds) + sizeof(SurfaceKind) * R<u32>(f);
                        const u32 shift = R<u8>(kind + offsetof(SurfaceKind, shift)) & 31, width = R<u8>(kind + offsetof(SurfaceKind, width)) & 31;
                        const u32 v = (R<u32>(R<u64>(at) + 4ull * index) >> shift) & ((1u << width) - 1u);
                        for (u32 k = 0; k < values && !matched; ++k) {
                            matched = R<u32>(R<u64>(f + offsetof(SurfaceFilter, values)) + 4ull * k) == v;
                        }
                    }
                    hit |= R<u32>(f + (matched ? offsetof(SurfaceFilter, hit_mask) : offsetof(SurfaceFilter, hit_mask_otherwise)));
                    miss |= R<u32>(f + (matched ? offsetof(SurfaceFilter, miss_mask) : offsetof(SurfaceFilter, miss_mask_otherwise)));
                }
                mask = ~miss & hit;
            }
            const u64 r = R<u64>(mesh + offsetof(QueryMesh, triangles.records)) + sizeof(TriangleRecord) * static_cast<u64>(static_cast<s64>(static_cast<s32>(slot)));
            std::memcpy(reinterpret_cast<void*>(r), reinterpret_cast<const void*>(e), sizeof(TriangleCorners));
            W<float>(r + offsetof(TriangleRecord, normal), n[0]);
            W<float>(r + offsetof(TriangleRecord, normal[1]), n[1]);
            W<float>(r + offsetof(TriangleRecord, normal[2]), n[2]);
            W<float>(r + offsetof(TriangleRecord, plane_distance), d);
            W<u64>(r + offsetof(TriangleRecord, object), o);
            std::memset(reinterpret_cast<void*>(r + offsetof(TriangleRecord, other_object)), 0, offsetof(TriangleRecord, unset_index) - offsetof(TriangleRecord, other_object));
            W<s32>(r + offsetof(TriangleRecord, unset_index), -1);
            W<u32>(r + offsetof(TriangleRecord, part), index);
            W<u32>(r + offsetof(TriangleRecord, surface_mask), mask);
        }
    }
    CallA(At::TriangleListAddFound, list, reinterpret_cast<u64>(&found), u64{R<u32>(mesh + offsetof(QueryMesh, query_group))}, own_filters ? mesh + offsetof(QueryMesh, object_filters) : reinterpret_cast<u64>(&b),
          reinterpret_cast<u64>(box), R<u64>(mesh + offsetof(QueryMesh, triangle_settings)));
    if (const u32 records = R<u32>(mesh + offsetof(QueryMesh, triangles.records.count)); records != 0) {
        std::memcpy(reinterpret_cast<void*>(mesh + offsetof(QueryMesh, triangles.box_min)), box, sizeof(Float4) * 2);
        const float k5 = BqG(At::Number5);
        const u32 nx = static_cast<u32>(BqCvt64((R<float>(mesh + offsetof(QueryMesh, triangles.box_max)) - R<float>(mesh + offsetof(QueryMesh, triangles.box_min))) * k5)) + 1;
        const u32 ny = static_cast<u32>(BqCvt64((R<float>(mesh + offsetof(QueryMesh, triangles.box_max[1])) - R<float>(mesh + offsetof(QueryMesh, triangles.box_min[1]))) * k5)) + 1;
        const u32 nz = static_cast<u32>(BqCvt64((R<float>(mesh + offsetof(QueryMesh, triangles.box_max[2])) - R<float>(mesh + offsetof(QueryMesh, triangles.box_min[2]))) * k5)) + 1;
        W<u32>(mesh + offsetof(QueryMesh, triangles.cells), nx);
        W<u32>(mesh + offsetof(QueryMesh, triangles.cells[1]), ny);
        W<u32>(mesh + offsetof(QueryMesh, triangles.cells[2]), nz);
        const u32 bytes = nz * nx * ny * 8;
        const u64 pool = R<u64>(mesh + offsetof(QueryMesh, triangles));
        u64 grid = 0;
        if (bytes != 0) {
            if (pool != 0) {
                grid = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(pool, offsetof(AllocatorFunctions, allocate)))(pool, bytes, 0x20, 1);
            } else {
                u64 a2 = R<u64>(ThreadAllocatorPlace());
                if (a2 == 0) {
                    a2 = R<u64>(Global(At::Allocators));
                    W<u64>(ThreadAllocatorPlace(), a2);
                }
                if (a2 != 0) {
                    grid = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a2, offsetof(AllocatorFunctions, allocate)))(a2, bytes, 0x20, 1);
                } else if (const u64 raw = CallA(At::Malloc, u64{(bytes + static_cast<u32>(sizeof(HeapBlockHeader))) & ~7u}); raw != 0) {
                    W<u8>(raw, 0xc);
                    W<u16>(raw + offsetof(HeapBlockHeader, allocator_index), 0);
                    W<u8>(raw + offsetof(HeapBlockHeader, freed), 0);
                    W<u32>(raw + offsetof(HeapBlockHeader, wanted_bytes), bytes);
                    W<u32>(raw + offsetof(HeapBlockHeader, block_bytes), bytes + static_cast<u32>(sizeof(HeapBlockHeader)));
                    grid = raw + sizeof(HeapBlockHeader);
                }
            }
        }
        W<u64>(mesh + offsetof(QueryMesh, triangles.grid), grid);
        std::memset(reinterpret_cast<void*>(grid), 0, u64{nz} * ny * ((u64{nx} * 8) & 0x7fffffff8ull));
        const float big = BqG(At::Number1E09), nbig = BqG(At::NumberMinus1E09), lo_pad = BqG(At::NumberMinus0_001), hi_pad = BqG(At::Number0_001);
        const auto clamp = [](s32 v, u32 last) -> u32 {
            s32 r = static_cast<s32>(last);
            if (v <= r) {
                r = v;
            }
            return v < 0 ? 0u : static_cast<u32>(r);
        };
        for (u32 k = 0; k < R<u32>(mesh + offsetof(QueryMesh, triangles.records.count)); ++k) {
            const u64 r = R<u64>(mesh + offsetof(QueryMesh, triangles.records)) + sizeof(TriangleRecord) * static_cast<u64>(static_cast<s64>(static_cast<s32>(k)));
            const float x0 = R<float>(r), y0 = R<float>(r + offsetof(TriangleRecord, corners.first[1])), z0 = R<float>(r + offsetof(TriangleRecord, corners.first[2]));
            const float x1 = R<float>(r + offsetof(TriangleRecord, corners.second)), y1 = R<float>(r + offsetof(TriangleRecord, corners.second[1])), z1 = R<float>(r + offsetof(TriangleRecord, corners.second[2]));
            const float x2 = R<float>(r + offsetof(TriangleRecord, corners.third)), y2 = R<float>(r + offsetof(TriangleRecord, corners.third[1])), z2 = R<float>(r + offsetof(TriangleRecord, corners.third[2]));
            const float mnx = BqMin(BqMin(big, x0), BqMin(x1, x2)), mny = BqMin(BqMin(big, y0), BqMin(y1, y2));
            const float mnz = BqMin(BqMin(big, z0), BqMin(z1, z2));
            const float mxx = BqMax(BqMax(nbig, x0), BqMax(x1, x2)), mxy = BqMax(BqMax(nbig, y0), BqMax(y1, y2));
            const float mxz = BqMax(BqMax(nbig, z0), BqMax(z1, z2));
            const float lx = R<float>(mesh + offsetof(QueryMesh, triangles.box_min)), ly = R<float>(mesh + offsetof(QueryMesh, triangles.box_min[1])), lz = R<float>(mesh + offsetof(QueryMesh, triangles.box_min[2]));
            const u32 gx = R<u32>(mesh + offsetof(QueryMesh, triangles.cells)), gy = R<u32>(mesh + offsetof(QueryMesh, triangles.cells[1])), gz = R<u32>(mesh + offsetof(QueryMesh, triangles.cells[2]));
            const u32 x_lo = clamp(BqCvt32(((mnx + lo_pad) - lx) * k5), gx - 1), y_lo = clamp(BqCvt32(((mny + lo_pad) - ly) * k5), gy - 1);
            const u32 z_lo = clamp(BqCvt32(((mnz + lo_pad) - lz) * k5), gz - 1);
            const u32 x_hi = clamp(BqCvt32(((hi_pad - lx) + mxx) * k5), gx - 1), y_hi = clamp(BqCvt32(((hi_pad - ly) + mxy) * k5), gy - 1);
            const u32 z_hi = clamp(BqCvt32(((hi_pad - lz) + mxz) * k5), gz - 1);
            for (u32 z = z_lo; z <= z_hi; ++z) {
                for (u32 y = y_lo; y <= y_hi; ++y) {
                    for (u32 x = x_lo; x <= x_hi; ++x) {
                        const u32 cell = (R<u32>(mesh + offsetof(QueryMesh, triangles.cells[1])) * z + y) * R<u32>(mesh + offsetof(QueryMesh, triangles.cells)) + x;
                        u64 l = R<u64>(grid + 8ull * cell);
                        if (l == 0) {
                            u32 allocator;
                            if (pool != 0) {
                                l = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(pool, offsetof(AllocatorFunctions, allocate)))(pool, sizeof(GameArray), 0x20, 1);
                                allocator = R<u32>(pool + offsetof(HeapAllocator, table_index));
                            } else {
                                l = CallA(At::OperatorNew, u64{sizeof(GameArray)});
                                allocator = BqTlsAllocator();
                            }
                            W<u64>(l, 0);
                            W<u32>(l + offsetof(GameArray, count), 0);
                            W<u32>(l + offsetof(GameArray, capacity), R<u32>(mesh + offsetof(QueryMesh, triangles.records.count)));
                            W<u32>(l + offsetof(GameArray, allocator), allocator);
                            W<u32>(l + offsetof(GameArray, lock), 0);
                            const u64 old = R<u64>(l);
                            const u32 cap_bytes = R<u32>(l + offsetof(GameArray, capacity)) << 2;
                            W<u64>(l, old != 0 ? BqRealloc(old, cap_bytes, 4) : BqAlloc(R<u32>(l + offsetof(GameArray, allocator)), cap_bytes, 4));
                            W<u64>(grid + 8ull * cell, l);
                        }
                        const u32 at = R<u32>(l + offsetof(GameArray, count)), count = at + 1;
                        W<u32>(l + offsetof(GameArray, count), count);
                        if (count > R<u32>(l + offsetof(GameArray, capacity))) {
                            const u32 capacity = BqGrow(count, 0x100000);
                            W<u32>(l + offsetof(GameArray, capacity), capacity);
                            const u64 old = R<u64>(l);
                            W<u64>(l, old != 0 ? BqRealloc(old, capacity << 2, 4) : BqAlloc(R<u32>(l + offsetof(GameArray, allocator)), capacity << 2, 4));
                        }
                        W<u32>(R<u64>(l) + 4ull * at, k);
                    }
                }
            }
        }
    }
    if (b.data != 0) {
        FreeBlock(b.data);
    }
    CallA(At::QueryAreaInit, reinterpret_cast<u64>(&a));
}

/// The swept check (mesh + 0xc8): each of the mesh's triangles (previous corners + 0, current + 0x40) is kept with both planes; the
/// body's position is carried from the current triangle's frame into the previous one's and SweepEdgeTest tests the move against it. Any hit:
/// the position (into `p`) and the heading are taken from the hit. Returns whether any triangle hit.
bool BqSweep(u64 mesh, u64 body, float* p, float* h) {
    const u32 allocator = BqTlsAllocator();
    const u64 tris = R<u64>(R<u64>(mesh + offsetof(QueryMesh, body)) + offsetof(QueryBody, triangles));
    alignas(16) float moved[4];
    std::memcpy(moved, p, 16);
    u64 data = 0;
    u32 count = 0, capacity = 0;
    for (u32 i = 0; i < R<u32>(tris + offsetof(BodyTriangles, triangles.count)); ++i) {
        const u64 e = R<u64>(tris + offsetof(BodyTriangles, triangles)) + sizeof(BodyTriangle) * i;
        float n1[3], d1, n2[3], d2;
        BqPlane(e, n1, d1);
        BqPlane(e + offsetof(BodyTriangle, current_corners), n2, d2);
        if (BqFlat(n1) || BqFlat(n2)) {
            continue;
        }
        const u32 at = count++;
        if (count > capacity) {
            capacity = BqGrow(count, 0x8000);
            data = data != 0 ? BqRealloc(data, u64{capacity} * sizeof(SweptTriangle), 0x10) : BqAlloc(allocator, u64{capacity} * sizeof(SweptTriangle), 0x10);
        }
        const u64 s = data + sizeof(SweptTriangle) * at;
        std::memcpy(reinterpret_cast<void*>(s), reinterpret_cast<const void*>(e), sizeof(TriangleCorners));
        W<float>(s + offsetof(SweptTriangle, before_plane), n1[0]);
        W<float>(s + offsetof(SweptTriangle, before_plane[1]), n1[1]);
        W<float>(s + offsetof(SweptTriangle, before_plane[2]), n1[2]);
        W<float>(s + offsetof(SweptTriangle, before_plane[3]), d1);
        std::memcpy(reinterpret_cast<void*>(s + offsetof(SweptTriangle, now)), reinterpret_cast<const void*>(e + offsetof(BodyTriangle, current_corners)), sizeof(SweptTriangle::now));
        W<float>(s + offsetof(SweptTriangle, now_plane), n2[0]);
        W<float>(s + offsetof(SweptTriangle, now_plane[1]), n2[1]);
        W<float>(s + offsetof(SweptTriangle, now_plane[2]), n2[2]);
        W<float>(s + offsetof(SweptTriangle, now_plane[3]), d2);
    }
    bool hit = false;
    const float third = BqG(At::Number0_333333);
    const float px = R<float>(body + offsetof(QueryBody, position)), py = R<float>(body + offsetof(QueryBody, position[1])), pz = R<float>(body + offsetof(QueryBody, position[2]));
    for (u32 j = 0; j < count; ++j) {
        const u64 s = data + sizeof(SweptTriangle) * j;
        // the current triangle's frame: edge u (corner 1 - corner 0), normal n, w = corner 0's fourth value
        const float X0 = R<float>(s + offsetof(SweptTriangle, now)), ex = R<float>(s + offsetof(SweptTriangle, now.second)) - X0, ey = R<float>(s + offsetof(SweptTriangle, now.second[1])) - R<float>(s + offsetof(SweptTriangle, now.first[1]));
        const float ez = R<float>(s + offsetof(SweptTriangle, now.second[2])) - R<float>(s + offsetof(SweptTriangle, now.first[2]));
        const float r = BqNewtonOrZero(ey * ey + (ex * ex + ez * ez));
        const float uz = r * ez, ux = r * ex, uy = r * ey;
        const float nx = R<float>(s + offsetof(SweptTriangle, now_plane)), ny = R<float>(s + offsetof(SweptTriangle, now_plane[1])), nz = R<float>(s + offsetof(SweptTriangle, now_plane[2])), w = R<float>(s + offsetof(SweptTriangle, now.first[3]));
        const float cy = nz * ux - nx * uz;
        const float cz = nx * uy - ux * ny;
        const float wnz = w * nz, wuz = w * uz, wcz = w * cz;
        const float A = wuz * ny - wnz * uy;
        const float L0 = uz * ny - nz * uy, L1 = wuz * cy - wcz * uy;
        const float B0 = -(wcz * ny) + wnz * cy, B1 = 0.f + -0.f * cy;
        const float mx = ((X0 + R<float>(s + offsetof(SweptTriangle, now.second))) + R<float>(s + offsetof(SweptTriangle, now.third))) * third;
        const float lane0 = A * L0 + B0 * ux, lane1 = nx * L1 + B1 * mx;
        const float det = lane0 - lane1, neg = lane1 - lane0;
        const float size = 0.f < det ? det : neg;
        // the inverse frame's entries; identity when the frame is degenerate
        float invA = 1.f, q10 = 0.f, invwcz = 0.f, r14 = 0.f, r13 = 0.f, r4 = 0.f;
        float m228 = 0.f, m230 = 1.f, m238 = 1.f, m240 = 0.f, m250 = 0.f, m258 = 0.f;
        if (size > BqG(At::Number1EMinus05_9)) {
            const float Z0 = R<float>(s + offsetof(SweptTriangle, now.first[2])), Z1 = R<float>(s + offsetof(SweptTriangle, now.second[2]));
            const float p250 = ny * L0 - cy * nx;
            const float p230 = L0 * uy - cy * ux;
            const float my = ((R<float>(s + offsetof(SweptTriangle, now.second[1])) + R<float>(s + offsetof(SweptTriangle, now.first[1]))) + R<float>(s + offsetof(SweptTriangle, now.third[1]))) * third;
            const float p238 = my * L0 - mx * cy;
            const float q9 = my * nx - mx * ny;
            const float q0 = my * ux - mx * uy;
            const float qa = wnz * ux - wuz * nx;
            const float q12 = wuz * L0 - wcz * ux;
            const float q15 = wcz * nx - wnz * L0;
            const float inv = BqG(At::Number1_5) / det;
            const float ninv = -inv;
            m228 = L1 * ninv;
            m258 = (w * p230) * ninv;
            const float mz = ((Z1 + Z0) + R<float>(s + offsetof(SweptTriangle, now.third[2]))) * third;
            const float t14 = q9 * uz - (q0 * nz + mz * cz);
            const float t13 = (q0 * cz + mz * p230) - p238 * uz;
            const float t4 = p238 * nz - (q9 * cz + mz * p250);
            invA = inv * A;
            m238 = inv * (w * p250);
            r14 = t14 * inv;
            r13 = inv * t13;
            m250 = inv * B0;
            q10 = qa * inv;
            r4 = t4 * inv;
            m230 = inv * q12;
            m240 = q15 * inv;
            invwcz = inv * wcz;
        }
        const float t0 = px * invA + ((r14 + py * q10) + pz * invwcz);
        const float t1 = py * m230 + ((px * m228 + r13) + pz * m258);
        const float t2 = ((px * m250 + r4) + py * m240) + pz * m238;
        // into the previous triangle's frame
        const float x0 = R<float>(s), z0 = R<float>(s + offsetof(SweptTriangle, before.first[2])), z1 = R<float>(s + offsetof(SweptTriangle, before.second[2]));
        const float fx = R<float>(s + offsetof(SweptTriangle, before.second)) - x0, fy = R<float>(s + offsetof(SweptTriangle, before.second[1])) - R<float>(s + offsetof(SweptTriangle, before.first[1])), fz = z1 - z0;
        const float rr = BqNewtonOrZero(fy * fy + (fx * fx + fz * fz));
        const float vx = rr * fx, vy = rr * fy, vz = rr * fz;
        const float mx1 = R<float>(s + offsetof(SweptTriangle, before_plane)), my1 = R<float>(s + offsetof(SweptTriangle, before_plane[1])), mz1 = R<float>(s + offsetof(SweptTriangle, before_plane[2]));
        const float k13 = vz * my1 - mz1 * vy, k15 = mz1 * vx - mx1 * vz, k8 = mx1 * vy - vx * my1;
        const float cx1 = ((x0 + R<float>(s + offsetof(SweptTriangle, before.second))) + R<float>(s + offsetof(SweptTriangle, before.third))) * third;
        const float cy1 = ((R<float>(s + offsetof(SweptTriangle, before.second[1])) + R<float>(s + offsetof(SweptTriangle, before.first[1]))) + R<float>(s + offsetof(SweptTriangle, before.third[1]))) * third;
        const float cz1 = ((z0 + z1) + R<float>(s + offsetof(SweptTriangle, before.third[2]))) * third;
        alignas(16) float q[4];
        q[0] = k13 * t0 + ((vx * t2 + mx1 * t1) + cx1);
        q[1] = k15 * t0 + ((vy * t2 + my1 * t1) + cy1);
        q[2] = k8 * t0 + ((vz * t2 + mz1 * t1) + cz1);
        q[3] = 1.f;
        const u64 out = reinterpret_cast<u64>(moved);
        if (static_cast<u32>(CallA(At::SweepEdgeTest, s, s + offsetof(SweptTriangle, before.second), s + offsetof(SweptTriangle, before.third), s + offsetof(SweptTriangle, before_plane), reinterpret_cast<u64>(q), out, out, u64{1})) != 0) {
            hit = true;
        }
    }
    if (hit) {
        std::memcpy(p, moved, 16);
        BqHeading(body + offsetof(QueryBody, rotation), h);
    }
    if (capacity != 0) {
        data = data != 0 ? BqRealloc(data, 0, 0x10) : BqAlloc(allocator, 0, 0x10);
    }
    if (data != 0) {
        FreeBlock(data);
    }
    return hit;
}

/// One query mesh's step.
void BqMesh(u64 mesh) {
    CallA(At::QueryBodySync, R<u64>(mesh + offsetof(QueryMesh, body)));
    const u64 body = R<u64>(mesh + offsetof(QueryMesh, body));
    // the body's rotation (+ 0x280) normalised, identity when tiny
    alignas(16) float qn[4];
    {
        const float x = R<float>(body + offsetof(QueryBody, stand_rotation)), y = R<float>(body + offsetof(QueryBody, stand_rotation[1])), z = R<float>(body + offsetof(QueryBody, stand_rotation[2])), w = R<float>(body + offsetof(QueryBody, stand_rotation[3]));
        const float l = (y * y + x * x) + (z * z + w * w);
        if (l > BqG(At::Number1EMinus10)) {
            const float r = BqNewton(l);
            qn[0] = r * x, qn[1] = r * y, qn[2] = r * z, qn[3] = r * w;
        } else {
            std::memcpy(qn, reinterpret_cast<const void*>(Global(At::QueryTurnDefault)), 16);
        }
    }
    u64 kind_a = 0, kind_b = 0; // the body's + 0x1a8 object when of the class in StoodObjectFirstClass / StoodObjectSecondClass
    if (const u64 o = R<u64>(body + offsetof(QueryBody, stood_object)); o != 0) {
        kind_a = IsClass(o, At::StoodObjectFirstClass) ? o : 0;
        kind_b = IsClass(o, At::StoodObjectSecondClass) ? o : 0;
    }
    const u32 part = R<u32>(body + offsetof(QueryBody, stood_part));
    float h[4] = {R<float>(body + offsetof(QueryBody, heading)), R<float>(body + offsetof(QueryBody, heading[1])), R<float>(body + offsetof(QueryBody, heading[2])), R<float>(body + offsetof(QueryBody, heading[3]))};
    alignas(16) float rot[4], tmp[4];
    std::memcpy(rot, reinterpret_cast<const void*>(Global(At::QueryTurnDefault)), 16);
    float ox = 0.f, oy = 0.f, oz = 0.f;
    bool attached = false;
    if (R<u32>(mesh + offsetof(QueryMesh, may_attach)) != 0 && R<u32>(mesh + offsetof(QueryMesh, attached)) != 0) {
        CallA(At::MulQuat, reinterpret_cast<u64>(tmp), reinterpret_cast<u64>(rot), mesh + offsetof(QueryMesh, attached_rotation));
        std::memcpy(rot, tmp, 16);
        ox = R<float>(mesh + offsetof(QueryMesh, attached_offset)), oy = R<float>(mesh + offsetof(QueryMesh, attached_offset[1])), oz = R<float>(mesh + offsetof(QueryMesh, attached_offset[2]));
        attached = true;
    } else if (R<u32>(mesh + offsetof(QueryMesh, stands)) != 0) {
        ox = R<float>(body + offsetof(QueryBody, stand_offset)), oy = R<float>(body + offsetof(QueryBody, stand_offset[1])), oz = R<float>(body + offsetof(QueryBody, stand_offset[2]));
        CallA(At::MulQuat, reinterpret_cast<u64>(tmp), reinterpret_cast<u64>(rot), reinterpret_cast<u64>(qn));
        std::memcpy(rot, tmp, 16);
    }
    CallA(At::MulQuat, reinterpret_cast<u64>(tmp), body + offsetof(QueryBody, rotation), reinterpret_cast<u64>(rot));
    std::memcpy(reinterpret_cast<void*>(mesh + offsetof(QueryMesh, rotation)), tmp, 16);
    const float px = R<float>(body + offsetof(QueryBody, position)) + ox, py = R<float>(body + offsetof(QueryBody, position[1])) + oy, pz = R<float>(body + offsetof(QueryBody, position[2])) + oz;
    W<float>(mesh + offsetof(QueryMesh, position), px);
    W<float>(mesh + offsetof(QueryMesh, position[1]), py);
    W<float>(mesh + offsetof(QueryMesh, position[2]), pz);
    W<u32>(mesh + offsetof(QueryMesh, position[3]), R<u32>(body + offsetof(QueryBody, position[3])));
    if (attached) {
        BqHeading(body + offsetof(QueryBody, rotation), h);
    }
    // the box around the position (half size |max(+ 0x1c, + 0x18)|) and the physics query of objects in it
    const float half = std::fabs(BqMax(R<float>(mesh + offsetof(QueryMesh, box_reach)), R<float>(mesh + offsetof(QueryMesh, radius))));
    alignas(16) float box[8] = {px - half, py - half, pz - half, 1.f, px + half, py + half, pz + half, 1.f};
    alignas(16) BqArray found{};
    found.allocator = BqAllocator();
    struct alignas(16) Query {
        float box[8];
        u32 group, pad;
        BqArray hits;
    } query{};
    std::memcpy(query.box, box, 32);
    query.group = R<u32>(mesh + offsetof(QueryMesh, query_group));
    query.hits.allocator = BqAllocator();
    const u64 phys = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
    CallA(At::ReaderLock, phys + offsetof(PhysicsManager, read_lock));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(phys, offsetof(PhysicsManagerFunctions, find_bodies)))(phys, reinterpret_cast<u64>(&query));
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(phys + offsetof(PhysicsManager, read_lock))).fetch_sub(1);
    for (u32 i = 0, n = query.hits.count; i < n; ++i) {
        const u64 o = R<u64>(query.hits.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
        if (R<u32>(R<u64>(o + offsetof(NodeObject, body)) + offsetof(RigidBody, group_word)) - 5u > 1u || !IsClass(o, At::ChainBodyClass)) {
            continue;
        }
        bool known = false;
        for (u32 k = 0; k < found.count && !known; ++k) {
            known = R<u64>(found.data + 8ull * k) == o;
        }
        if (!known) {
            ArrayPush8(reinterpret_cast<u64>(&found), o);
        }
    }
    if (const u32 names = R<u32>(mesh + offsetof(QueryMesh, wanted_parts.count)); names != 0) {
        // only objects whose + 0x28 name (+ 0x210) is in the mesh's list (+ 0x70)
        const u32 allocator = BqAllocator();
        u64 keep = 0;
        u32 kept = 0, room = 0;
        for (u32 i = 0; i < found.count; ++i) {
            const u64 o = R<u64>(found.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            const u64 c = R<u64>(o + offsetof(NodeObject, owner_node));
            if (c == 0) {
                continue;
            }
            for (u32 k = 0; k < R<u32>(mesh + offsetof(QueryMesh, wanted_parts.count)); ++k) {
                if (R<u32>(R<u64>(mesh + offsetof(QueryMesh, wanted_parts)) + 4ull * k) == R<u32>(c + offsetof(SceneNode, part_name))) {
                    const u32 at = kept++;
                    if (kept > room) {
                        room = BqGrow(kept, 0x80000);
                        keep = keep != 0 ? BqRealloc(keep, room * 8u, 8) : BqAlloc(allocator, room * 8u, 8);
                    }
                    W<u64>(keep + 8ull * at, o);
                    break;
                }
            }
        }
        found.count = 0;
        if (found.capacity != kept) {
            found.capacity = kept;
            found.data = found.data != 0 ? BqRealloc(found.data, kept * 8u, 8) : BqAlloc(found.allocator, kept * 8u, 8);
        }
        if (kept != 0) {
            found.count = kept;
            std::memcpy(reinterpret_cast<void*>(found.data), reinterpret_cast<const void*>(keep), kept << 3);
        }
        if (keep != 0) {
            FreeBlock(keep);
        }
    }
    if (query.hits.data != 0) {
        FreeBlock(query.hits.data);
    }
    if (R<u32>(mesh + offsetof(QueryMesh, collects_triangles)) != 0) {
        BqTriangles(mesh, found, box);
    }
    alignas(16) float p[4];
    std::memcpy(p, reinterpret_cast<const void*>(mesh + offsetof(QueryMesh, position)), 16);
    bool swept = false;
    if (R<u32>(mesh + offsetof(QueryMesh, sweeps)) != 0) {
        before_swept.fetch_add(1, std::memory_order_relaxed);
        swept = BqSweep(mesh, body, p, h);
    }
    // the triangle record the body stands on (+ 0x1a8 object's class kinds and its part + 0x200), when not moved this step
    s32 before = -1;
    if (!swept && !attached && R<u32>(mesh + offsetof(QueryMesh, stands)) != 0 && R<u32>(mesh + offsetof(QueryMesh, triangles.records.count)) != 0) {
        const u32 n = R<u32>(mesh + offsetof(QueryMesh, triangles.records.count));
        const u64 frames = R<u64>(mesh + offsetof(QueryMesh, triangles.records));
        for (u32 i = 0; i < n; ++i) {
            const u64 r = frames + sizeof(TriangleRecord) * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
            const bool same_part = R<u32>(r + offsetof(TriangleRecord, part)) == part;
            if ((kind_a != 0 && R<u64>(r + offsetof(TriangleRecord, object)) == kind_a && same_part) || (kind_b != 0 && R<u64>(r + offsetof(TriangleRecord, other_object)) == kind_b && same_part)) {
                before = static_cast<s32>(i);
            }
        }
    }
    s32 now = before;
    const u64 list = mesh + offsetof(QueryMesh, triangles);
    if (R<u32>(mesh + offsetof(QueryMesh, stands)) != 0) {
        float dir[4];
        BqDirection(mesh, h, dir);
        alignas(16) float turn[4];
        BqTurn(mesh, dir, turn);
        // probes up and down by + 0x18 along the turned mesh frame
        alignas(16) float up_in[4] = {0.f, R<float>(mesh + offsetof(QueryMesh, radius)), 0.f, 1.f}, down_in[4] = {0.f, -R<float>(mesh + offsetof(QueryMesh, radius)), 0.f, 1.f};
        alignas(16) float frame[4], up[4], down[4];
        CallA(At::MulQuat, reinterpret_cast<u64>(frame), mesh + offsetof(QueryMesh, rotation), reinterpret_cast<u64>(turn));
        CallA(At::RotateVector, reinterpret_cast<u64>(up), reinterpret_cast<u64>(up_in), reinterpret_cast<u64>(frame));
        CallA(At::MulQuat, reinterpret_cast<u64>(frame), mesh + offsetof(QueryMesh, rotation), reinterpret_cast<u64>(turn));
        CallA(At::RotateVector, reinterpret_cast<u64>(down), reinterpret_cast<u64>(down_in), reinterpret_cast<u64>(frame));
        const float fmax = BqG(At::Number3_40282E38);
        alignas(16) u8 r1[0x80], r2[0x80];
        alignas(16) float top[4] = {up[0] + p[0], up[1] + p[1], p[2] + up[2], p[3]};
        CallA(At::SweepListAddFirst, list, reinterpret_cast<u64>(r1), reinterpret_cast<u64>(p), reinterpret_cast<u64>(top), u64{0xffffffffu});
        if (fmax > R<float>(reinterpret_cast<u64>(r1))) {
            const u64 a = reinterpret_cast<u64>(r1);
            up[0] = R<float>(a + offsetof(SurfaceRayHit, position)) - p[0], up[1] = R<float>(a + offsetof(SurfaceRayHit, position[1])) - p[1], up[2] = R<float>(a + offsetof(SurfaceRayHit, position[2])) - p[2];
            up[3] = R<float>(a + offsetof(SurfaceRayHit, position[3]));
        }
        alignas(16) float from[4] = {up[0] + p[0], up[1] + p[1], p[2] + up[2], p[3]};
        alignas(16) float to[4] = {p[0] + down[0], p[1] + down[1], p[2] + down[2], p[3]};
        CallA(At::SweepListAddFirst, list, reinterpret_cast<u64>(r2), reinterpret_cast<u64>(from), reinterpret_cast<u64>(to), u64{R<u32>(mesh + offsetof(QueryMesh, surface_mask))});
        const float r2_d = R<float>(reinterpret_cast<u64>(r2));
        const auto take = [&](u64 a) {
            std::memcpy(p, reinterpret_cast<const void*>(a + offsetof(SurfaceRayHit, position)), 16);
            h[0] = R<float>(a + offsetof(SurfaceRayHit, normal)), h[1] = R<float>(a + offsetof(SurfaceRayHit, normal[1])), h[2] = R<float>(a + offsetof(SurfaceRayHit, normal[2])), h[3] = R<float>(a + offsetof(SurfaceRayHit, normal[3]));
            now = R<s32>(a + offsetof(SurfaceRayHit, triangle));
        };
        if (fmax > r2_d) {
            take(reinterpret_cast<u64>(r2));
        }
        if (attached && !(r2_d < fmax)) {
            CallA(At::SweepListAddMesh, list, reinterpret_cast<u64>(r1), mesh + offsetof(QueryMesh, rotation), reinterpret_cast<u64>(p), u64{R<u32>(mesh + offsetof(QueryMesh, surface_mask))}, u64{0}, fmax, fmax,
                  fmax);
            if (fmax > R<float>(reinterpret_cast<u64>(r1))) {
                take(reinterpret_cast<u64>(r1));
            }
        }
        if (now != before) {
            W<u32>(mesh + offsetof(QueryMesh, triangle_changed), 1);
        }
        W<s32>(mesh + offsetof(QueryMesh, triangle), now);
        before_hits.fetch_add(now >= 0 ? 1 : 0, std::memory_order_relaxed);
    } else {
        W<s32>(mesh + offsetof(QueryMesh, triangle), now);
    }
    // the probe points (+ 0x28, count + 0x30) placed by the mesh frame and resolved; the chosen one (+ 0x4c, or all) kept in + 0x1b8
    float dir[4];
    BqDirection(mesh, h, dir);
    alignas(16) float turn[4];
    BqTurn(mesh, dir, turn);
    W<u32>(mesh + offsetof(QueryMesh, hits.count), 0);
    for (u32 k = 0; k < R<u32>(mesh + offsetof(QueryMesh, probes.count)); ++k) {
        alignas(16) float placed[4], point[4], world[4];
        alignas(16) u8 result[sizeof(ProbeHit)];
        CallA(At::MulQuat, reinterpret_cast<u64>(placed), mesh + offsetof(QueryMesh, rotation), reinterpret_cast<u64>(turn));
        const u64 pt = R<u64>(mesh + offsetof(QueryMesh, probes)) + sizeof(Float4) * static_cast<u64>(static_cast<s64>(static_cast<s32>(k)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(At::QuaternionFromEuler))(reinterpret_cast<u64>(point), R<float>(pt),
                                                                                         R<float>(pt + offsetof(Float4, y)), R<float>(pt + offsetof(Float4, z)));
        CallA(At::MulQuat, reinterpret_cast<u64>(world), reinterpret_cast<u64>(placed), reinterpret_cast<u64>(point));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(At::NearestOnMesh))(
            reinterpret_cast<u64>(result), reinterpret_cast<u64>(p), reinterpret_cast<u64>(world), R<float>(mesh + offsetof(QueryMesh, radius)), 0.f);
        if (const s32 chosen = R<s32>(mesh + offsetof(QueryMesh, chosen_probe)); chosen < 0 || k == static_cast<u32>(chosen)) {
            CallA(At::PushMeshHit, mesh + offsetof(QueryMesh, hits), reinterpret_cast<u64>(result));
        }
    }
    const u32 hits = R<u32>(mesh + offsetof(QueryMesh, hits.count));
    W<u32>(mesh + offsetof(QueryMesh, nodes.count), 0);
    W<u32>(mesh + offsetof(QueryMesh, node_slots.count), 0);
    if (R<u32>(mesh + offsetof(QueryMesh, node_slots.capacity)) != hits * 2) {
        W<u32>(mesh + offsetof(QueryMesh, node_slots.capacity), hits * 2);
        const u64 old = R<u64>(mesh + offsetof(QueryMesh, node_slots));
        W<u64>(mesh + offsetof(QueryMesh, node_slots), old != 0 ? BqRealloc(old, hits * 2 * u32{sizeof(NodeSlot)}, 4) : BqAlloc(R<u32>(mesh + offsetof(QueryMesh, node_slots.allocator)), hits * 2 * u32{sizeof(NodeSlot)}, 4));
    }
    if (hits * 2 != 0) {
        W<u32>(mesh + offsetof(QueryMesh, node_slots.count), hits * 2);
        for (u32 k = 0; k < R<u32>(mesh + offsetof(QueryMesh, node_slots.count)); ++k) {
            std::memset(reinterpret_cast<void*>(R<u64>(mesh + offsetof(QueryMesh, node_slots)) + sizeof(NodeSlot) * k), 0, sizeof(NodeSlot));
        }
    }
    // one job (engine body QueryMeshJobEntry) per hit
    for (u32 j = 0; j < R<u32>(mesh + offsetof(QueryMesh, hits.count)); ++j) {
        Job(Global(At::QueryMeshJobEntry), 0x50, At::QueryMeshJobFunctions, [&](u64 job) {
            W<u64>(job + offsetof(MeshHitJob, nodes), mesh + offsetof(QueryMesh, nodes));
            W<u64>(job + offsetof(MeshHitJob, node_slots), mesh + offsetof(QueryMesh, node_slots));
            W<u32>(job + offsetof(MeshHitJob, hit_index), j);
            W<u64>(job + offsetof(MeshHitJob, result_list), mesh + offsetof(QueryMesh, result_list));
            W<u64>(job + offsetof(MeshHitJob, triangles), mesh + offsetof(QueryMesh, triangles.records));
            W<u64>(job + offsetof(MeshHitJob, hit), R<u64>(mesh + offsetof(QueryMesh, hits)) + sizeof(ProbeHit) * j);
            W<u32>(job + offsetof(MeshHitJob, surface_mask), R<u32>(mesh + offsetof(QueryMesh, surface_mask)));
            W<u32>(job + offsetof(MeshHitJob, hit_settings), R<u32>(mesh + offsetof(QueryMesh, hit_settings)));
            W<u32>(job + offsetof(MeshHitJob, hit_settings[1]), R<u32>(mesh + offsetof(QueryMesh, hit_settings[1])));
            W<float>(job + offsetof(MeshHitJob, direction), dir[0]);
            W<float>(job + offsetof(MeshHitJob, direction[1]), dir[1]);
            W<float>(job + offsetof(MeshHitJob, direction[2]), dir[2]);
            W<float>(job + offsetof(MeshHitJob, direction[3]), dir[3]);
            W<s32>(job + offsetof(MeshHitJob, triangle), now);
            W<u64>(job + offsetof(MeshHitJob, owner_word), R<u64>(mesh + offsetof(QueryMesh, owner_word)));
        });
    }
    if (found.data != 0) {
        FreeBlock(found.data);
    }
}
#pragma clang fp contract(on)
} // namespace

u64 PS4_SYSV_ABI MeshBeforeTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    before_runs.fetch_add(1, std::memory_order_relaxed);
    // the query lock (QueryLock, 0 -> 1; the engine waits 100 us PS4 timer steps between tries, ours backs off), held for the whole step
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(Global(At::QueryLock)));
    u32 tries = 0;
    for (u32 free = 0; !lock.compare_exchange_strong(free, 1u); free = 0) {
        Backoff(tries);
    }
    before_sections.fetch_add(R<u32>(Global(At::QuerySections) + offsetof(GameArray, count)), std::memory_order_relaxed);
    for (u32 i = 0; i < R<u32>(Global(At::QueryMeshes) + offsetof(GameArray, count)); ++i) {
        before_meshes.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH_EXPECTED("a17_before_query_mesh", "query mesh {:#x} ({} meshes)", R<u64>(R<u64>(Global(At::QueryMeshes)) + 8ull * i), R<u32>(Global(At::QueryMeshes) + offsetof(GameArray, count)));
        BqMesh(R<u64>(R<u64>(Global(At::QueryMeshes)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)))));
    }
    u32 held = 1;
    lock.compare_exchange_strong(held, 0u);
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "spatial_point_tracker") {
        return reinterpret_cast<u64>(&PointTrackerTick);
    }
    if (n == "spatial_tracking_tick") {
        return reinterpret_cast<u64>(&TrackingTick);
    }
    if (n == "spatial_path_manager") {
        return reinterpret_cast<u64>(&PathManagerRun);
    }
    if (n == "spatial_volume_manager") {
        return reinterpret_cast<u64>(&VolumeManagerRun);
    }
    if (n == "spatial_navmesh_manager") {
        return reinterpret_cast<u64>(&NavmeshManagerRun);
    }
    if (n == "spatial_mesh_nearest") {
        return reinterpret_cast<u64>(&MeshNearestTick);
    }
    if (n == "spatial_mesh_after") {
        return reinterpret_cast<u64>(&MeshAfterTick);
    }
    if (n == "spatial_mesh_before") {
        return reinterpret_cast<u64>(&MeshBeforeTick);
    }
    if (n == "spatial_tracking_update") {
        return reinterpret_cast<u64>(&TrackingUpdate);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json extra = nlohmann::json::object();
    nlohmann::json out = {{"points", {{"runs", point_runs.load()}, {"queued", point_queued.load()}}},
            {"tracking", {{"runs", tracking_runs.load()}, {"found", tracking_found.load()}, {"removed", tracking_removed.load()}}},
            {"update", {{"runs", update_runs.load()}, {"nodes", update_nodes.load()}}},
            {"paths", {{"runs", path_runs.load()}, {"steps", path_steps.load()}, {"dropped", path_dropped.load()}}},
            {"volumes", {{"runs", volume_runs.load()}, {"jobs", volume_jobs.load()}, {"steps", volume_steps.load()}}},
            {"navmesh", {{"runs", navmesh_runs.load()}, {"handoffs", navmesh_handoffs.load()}, {"bodies", navmesh_bodies.load()},
                         {"meshes", navmesh_meshes.load()}}},
            {"nearest", {{"runs", nearest_runs.load()}, {"jobs", nearest_jobs.load()}}}};
    extra["after"] = {{"runs", after_runs.load()}, {"sections", after_sections.load()}, {"hits", after_hits.load()}, {"jobs", after_jobs.load()}};
    extra["before"] = {{"runs", before_runs.load()}, {"meshes", before_meshes.load()}, {"sections", before_sections.load()},
                       {"triangles", before_tris.load()}, {"swept", before_swept.load()}, {"stand_hits", before_hits.load()}};
    out.update(extra);
    return out;
}

} // namespace Core::NativeSpatial
