// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17e: spatial queries and navigation done by our code. Written from the engine's code read in Ghidra (asm and
// decompile side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_SPATIAL=1, per part with TLG_SPATIAL_OFF=points,
// tracking,update.

#include <xmmintrin.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_spatial.h"

namespace Core::NativeSpatial {
using namespace Core::NativeGuest;
namespace {

constexpr u64 Game = 0x06832568; // the game globals

bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_ENGINE_SPATIAL");
    static const char* parts = std::getenv("TLG_SPATIAL_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}

std::atomic<u64> point_runs{0}, point_queued{0}, tracking_runs{0}, tracking_found{0}, tracking_removed{0}, update_runs{0},
    update_nodes{0};

/// The current view (the game's view slot, or the app's view ring when the game's flag + 0x134 bit 0 says so).
u64 CurrentView() {
    const u64 g = R<u64>(Global(Game));
    const u64 views = R<u64>(g + 0x98);
    if ((R<u8>(views + 0x134) & 1) == 0) {
        return R<u64>(views + 0x28);
    }
    const u64 app = R<u64>(Global(App));
    return R<u64>(app + 0x58 + 8ull * R<u32>(app + 0x88));
}
/// `point` added to the view's point list (view + 0x31e30) by the engine's list push (0x01ce5bd0: lock, counted push, unlock).
void QueuePoint(u64 point) {
    CallA(0x01ce5bd0, CurrentView() + 0x31e30, point);
}
/// The live object behind a name if it is exactly of the class in `class_global` (no parent classes).
u64 NamedExact(u32 name, u64 class_global) {
    const u64 cls = R<u64>(Global(class_global));
    if (cls == 0) {
        return 0;
    }
    const u64 o = NamedLive(name);
    return o != 0 && R<u64>(o + 0x18) == cls ? o : 0;
}
u32 Intern(u64 text, u32 length) {
    const u64 hash = CallA(0x01e45080, Global(text));
    return static_cast<u32>(CallA(0x01e45240, Global(text), hash & 0xffffffffu, u64{length}, u64{0}));
}

} // namespace

u64 PS4_SYSV_ABI PointTrackerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("points")) {
        return 0;
    }
    point_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(Game)) + 0x90);
    for (u32 i = 0; i < R<u32>(m + 0x18); ++i) {
        const u64 tracker = R<u64>(R<u64>(m + 0x10) + 8ull * i);
        if (R<u32>(tracker + 8) == 0) {
            continue;
        }
        const u64 point = R<u64>(tracker + 0x120);
        if (R<u32>(point + 0x38) == 0) {
            continue;
        }
        QueuePoint(point);
        point_queued.fetch_add(1, std::memory_order_relaxed);
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TrackingTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("tracking")) {
        return 0;
    }
    tracking_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(Game)) + 0x138);
    // once: Trico ("Condor", exactly of class 0x069ae2e0) -> its "condorA_model" child (class 0x069b1a20) -> the "cdrA_skin_low" part ->
    // that part's tracking component (class 0x069b1e28), kept at the manager's holder + 0x10
    if (R<u64>(R<u64>(m + 0x10) + 0x10) == 0) {
        const u32 condor_name = Intern(0x025a5c7b, 6);
        const u64 condor = NamedExact(condor_name, 0x069ae2e0);
        NameUnref(condor_name);
        if (condor != 0) {
            u32 iterator = 0;
            for (u64 child = CallA(0x01d1d340, condor, R<u64>(Global(0x069b1a20)), reinterpret_cast<u64>(&iterator)); child != 0;
                 child = CallA(0x01d1d340, condor, R<u64>(Global(0x069b1a20)), reinterpret_cast<u64>(&iterator))) {
                if (std::strstr(NameTextOf(R<u32>(child + 0xc)), reinterpret_cast<const char*>(Global(0x02579dad))) == nullptr) {
                    continue;
                }
                const u32 skin_name = Intern(0x02577c1a, 0xd);
                const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
                WorldReadLock(world);
                u64 skin = 0;
                for (u32 k = 0, n = R<u32>(child + 0x48); k < n; ++k) {
                    const u64 c = R<u64>(R<u64>(child + 0x40) + 8ull * k);
                    if (c != 0 && R<u32>(c + 0x210) == skin_name) {
                        skin = c;
                        break;
                    }
                }
                WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
                NameUnref(skin_name);
                if (skin == 0) {
                    continue;
                }
                u32 next = 0;
                const u64 holder = R<u64>(m + 0x10);
                const u64 tracking = NextComponent(skin, 0x069b1e28, next);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(holder + 0x10)).exchange(tracking);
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
    CallA(0x018c9c40, m);
    if (const s32 n = R<s32>(m + 0x20); n != 0) {
        for (s64 k = n; k >= 1; --k) {
            const u64 e = R<u64>(R<u64>(m + 0x18) + 8ull * (k - 1));
            if (R<u32>(e + 8) == 1) {
                AddRef(e);
                finished.push_back(e);
            }
        }
        QueuePoint(R<u64>(m + 0x10));
    }
    s32 locked = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(m + 0x30)).compare_exchange_strong(locked, 0);
    for (const u64 e : finished) {
        AddRef(e);
        CallA(0x018c9e40, m, e);
        Release(e);
    }
    for (const u64 e : finished) {
        Release(e);
    }
    tracking_removed.fetch_add(finished.size(), std::memory_order_relaxed);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TrackingUpdate(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("update")) {
        return 0;
    }
    update_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(Game)) + 0x138);
    CallA(0x018c9c40, m);
    const auto finite = [](float f) { return (std::bit_cast<u32>(f) & 0x7f800000u) != 0x7f800000u; };
    const auto not_nan = [](float f) {
        const u32 b = std::bit_cast<u32>(f);
        return (b & 0x7f800000u) != 0x7f800000u || (b & 0x7fffffu) == 0;
    };
    const float tiny = R<float>(Global(0x024eb07c)), three = R<float>(Global(0x024eb080)), half = R<float>(Global(0x024eb084));
    for (s64 i = R<s32>(m + 0x20) - 1; i >= 0; --i) {
        const u64 e = R<u64>(R<u64>(m + 0x18) + 8ull * i);
        if ((R<u8>(e + 0x34) & 1) != 0) {
            continue;
        }
        const u64 node = R<u64>(e + 0x28);
        if (node == 0 || (R<u8>(node + 0x24) & 1) == 0) {
            continue;
        }
        // the record (0xf0 bytes each): position + 0, first axis + 0x10 (finite), second axis + 0x20 (no NaN), both longer than ~0.003
        const u64 rec = R<u64>(R<u64>(R<u64>(R<u64>(Global(Game)) + 0x138) + 0x10) + 0x30) + 0xf0ull * static_cast<u64>(i);
        const float ax = R<float>(rec + 0x10), ay = R<float>(rec + 0x14), az = R<float>(rec + 0x18);
        if (!finite(ax) || !finite(ay) || !finite(az)) {
            continue;
        }
        const float bx = R<float>(rec + 0x20), by = R<float>(rec + 0x24), bz = R<float>(rec + 0x28);
        if (!not_nan(bx) || !not_nan(by) || !not_nan(bz)) {
            continue;
        }
        if (!(ay * ay + ax * ax + az * az > tiny) || !(by * by + bx * bx + bz * bz > tiny)) {
            continue;
        }
        alignas(16) float frame[16];
        std::memcpy(&frame[0], reinterpret_cast<const void*>(rec + 0x10), 16);
        std::memcpy(&frame[4], reinterpret_cast<const void*>(rec + 0x20), 16);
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
        CallA(0x01d1e960, node, reinterpret_cast<u64>(frame), u64{0});
        WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
        CallA(0x01d1c3b0, node);
        WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
        WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
        CallA(0x01d1c410, node, u64{0});
        WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
        update_nodes.fetch_add(1, std::memory_order_relaxed);
    }
    s32 locked = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(m + 0x30)).compare_exchange_strong(locked, 0);
    return 1ull << 63;
}

namespace {
std::atomic<u64> path_runs{0}, path_steps{0}, path_dropped{0}, volume_runs{0}, volume_jobs{0}, volume_steps{0};

/// A volume batch (our job body; the engine's is 0x018db310). `p` is the job + 0x30: the volume array at + 0x10, the frame time + 0x18,
/// the first index + 0x1c, the count + 0x20. Each volume not asleep (vtable + 0x110 bit 1) is stepped (vtable + 0x50, time in xmm0).
void PS4_SYSV_ABI VolumeBatch(u64 p) {
    const u32 n = R<u32>(p + 0x20);
    if (n == 0) {
        return;
    }
    const float dt = R<float>(p + 0x18);
    const u64 first = R<u64>(R<u64>(p + 0x10)) + 8ull * static_cast<u64>(R<s32>(p + 0x1c));
    for (u32 k = 0; k < n; ++k) {
        const u64 v = R<u64>(first + 8ull * k);
        if ((reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(v, 0x110))(v) & 2) == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(v, 0x50))(v, dt);
        }
    }
    volume_steps.fetch_add(n, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI PathManagerRun(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("paths")) {
        return 0;
    }
    path_runs.fetch_add(1, std::memory_order_relaxed);
    const float dt = R<float>(R<u64>(Global(App)) + 0x194);
    // first run: the path settings named at + 0xc0 loaded when asked (+ 0x98 bit 1), then the manager marked ready (bit 0)
    if ((R<u32>(m + 0x98) & 1) == 0) {
        if ((R<u32>(m + 0x98) & 2) != 0) {
            CallA(0x018bdb30, m, reinterpret_cast<u64>(NameTextOf(R<u32>(m + 0xc0))));
            CallA(0x01d4cc10, m, Global(0x02577984), reinterpret_cast<u64>(NameTextOf(R<u32>(m + 0xc0))));
            W<u32>(m + 0x98, R<u32>(m + 0x98) & ~2u);
        }
        W<u32>(m + 0x98, R<u32>(m + 0x98) | 1);
    }
    // the paths (+ 0xa0, under its lock) from the last: live ones (+ 0x24 bit 0) stepped (vtable + 0x58, time in xmm0), others removed
    const u64 paths = m + 0xa0;
    ArrayLock(paths);
    for (s32 i = R<s32>(paths + 8) - 1; i >= 0; --i) {
        const u64 path = R<u64>(R<u64>(paths) + 8ull * static_cast<u32>(i));
        if ((R<u8>(path + 0x24) & 1) == 0) {
            CallA(0x018bdd30, paths, u64{static_cast<u32>(i)});
            path_dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(path, 0x58))(path, dt);
            path_steps.fetch_add(1, std::memory_order_relaxed);
        }
    }
    s32 was = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(m + 0xb4)).compare_exchange_strong(was, 0);
    W<float>(m + 0xd0, dt + R<float>(m + 0xd0));
    return (1ull << 63) | static_cast<u32>(was);
}

u64 PS4_SYSV_ABI VolumeManagerRun(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("volumes")) {
        return 0;
    }
    volume_runs.fetch_add(1, std::memory_order_relaxed);
    // the volumes' managed lists (at + 0x98: new + 0, dropped + 8, live + 0x10, array + 0x18, new-list lock + 0x34; link + 0x238) settled
    // under the array lock, the live count kept at + 0xc8
    const u64 l = m + 0x98;
    ArrayLock(l + 0x18);
    Settle(l, ListSet{0, 8, 0x10, 0x18, 0x34, 0x238}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(l + 0x30, R<u32>(l + 0x20));
    ArrayUnlock(l + 0x18);
    // the live volumes stepped in jobs of at least 16 (count / 16 + 1 when larger)
    const u32 dt_bits = R<u32>(R<u64>(Global(App)) + 0x194);
    const u32 batch = std::max<u32>(16, (R<u32>(m + 0xc8) >> 4) + 1);
    struct alignas(8) Description {
        u64 function, zero0, zero1, zero2;
    } description{reinterpret_cast<u64>(&VolumeBatch), 0, 0, 0};
    u32 left = R<u32>(m + 0xb8), first = 0;
    while (left != 0) {
        const u32 n = std::min(batch, left);
        const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&description));
        W<u64>(job + 0x38, 0);
        W<u64>(job + 0x30, Global(0x026da4d8));
        W<u64>(job + 0x40, m + 0xb0);
        W<u32>(job + 0x48, dt_bits);
        W<u32>(job + 0x4c, first);
        W<u32>(job + 0x50, n);
        const u64 owner = R<u64>(job + 0x10);
        W<u64>(job + 0x38, owner != 0 ? (u64{R<u32>(owner + 0x1c)} << 32) | R<u32>(owner + 0x20) : 0);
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
    for (u32 i = 0; i < R<u32>(array + 8); ++i) {
        const u64 slot = R<u64>(array) + 8ull * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    W<u32>(array + 8, 0);
    if (R<u32>(array + 0xc) == n) {
        return;
    }
    W<u32>(array + 0xc, n);
    const u64 data = R<u64>(array);
    u64 fresh;
    if (data != 0) {
        const u64 a = AllocatorAt(R<u16>(data - 0xe));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, data, 8ull * n, 8, 1);
    } else {
        const u64 a = AllocatorAt(R<u32>(array + 0x10));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, 8ull * n, 8, 1);
    }
    W<u64>(array, fresh);
}
} // namespace

u64 PS4_SYSV_ABI NavmeshManagerRun(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("navmesh")) {
        return 0;
    }
    navmesh_runs.fetch_add(1, std::memory_order_relaxed);
    // only with navmeshes loaded (+ 0xa0) and when the updater thread is idle (its flag + 0xf8 taken here, released by the thread)
    if (R<u32>(m + 0xa0) == 0) {
        return 1ull << 63;
    }
    u32 idle = 0;
    if (!std::atomic_ref<u32>(*reinterpret_cast<u32*>(m + 0xf8)).compare_exchange_strong(idle, 1)) {
        return 1ull << 63;
    }
    // the bodies that block navigation (class 0x069af960: active + 0x30 with a shape + 0x58 that is moving (+ 0x58 bit 61), or flagged
    // + 0x63 bit 5, or + 0xaa bits 0-2) handed over in + 0xc8
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } all{0, 0, 0, 0, 0};
    if (const u64 a = R<u64>(GuestTcb() - 0x40); a != 0) {
        all.allocator = R<u32>(a + 0x18);
    }
    CallA(0x01d897c0, R<u64>(Global(0x069af960)), reinterpret_cast<u64>(&all));
    const u64 bodies = m + 0xc8;
    ResetCounted(bodies, all.count);
    for (u32 i = 0; i < all.count; ++i) {
        const u64 b = R<u64>(all.data + 8ull * i);
        const u64 shape = R<u64>(b + 0x58);
        if (R<u32>(b + 0x30) == 0 || static_cast<u32>(shape) == 0) {
            continue;
        }
        if (((shape >> 61) & 1) == 0 && (R<u8>(b + 0x63) & 0x20) == 0 && (R<u8>(b + 0xaa) & 7) == 0) {
            continue;
        }
        AddRef(b);
        u64 slot = b;
        CallA(0x01246340, bodies, reinterpret_cast<u64>(&slot));
        Release(b);
        navmesh_bodies.fetch_add(1, std::memory_order_relaxed);
    }
    // the live navmeshes (+ 0x98, count + 0xa0; + 0x24 bit 0) in + 0xe0
    const u32 n = R<u32>(m + 0xa0);
    const u64 meshes = m + 0xe0;
    ResetCounted(meshes, n);
    for (u32 i = 0; i < n; ++i) {
        const u64 mesh = R<u64>(R<u64>(m + 0x98) + 8ull * i);
        if ((R<u8>(mesh + 0x24) & 1) == 0) {
            continue;
        }
        AddRef(mesh);
        u64 slot = mesh;
        CallA(0x019a48d0, meshes, reinterpret_cast<u64>(&slot));
        Release(mesh);
        navmesh_meshes.fetch_add(1, std::memory_order_relaxed);
    }
    if (all.data != 0) {
        FreeBlock(all.data);
    }
    CallA(0x024bf028, R<u64>(m + 0x108), u64{1}); // sceKernelSignalSema: the NavmeshUpdater thread goes
    navmesh_handoffs.fetch_add(1, std::memory_order_relaxed);
    return 1ull << 63;
}

namespace {
std::atomic<u64> nearest_runs{0}, nearest_jobs{0};
/// A job from a description (function, second word, 0, 0) with the engine's payload vtable at + 0x30 and `fill` writing its fields from
/// + 0x40; the owner pair at + 0x38 as the engine sets it; handed to the pool.
template <class Fill>
void Job(u64 function, u64 second, u64 vtable, Fill fill) {
    struct alignas(8) Description {
        u64 function, second, zero0, zero1;
    } description{function, second, 0, 0};
    const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&description));
    W<u64>(job + 0x38, 0);
    W<u64>(job + 0x30, Global(vtable));
    fill(job);
    const u64 owner = R<u64>(job + 0x10);
    W<u64>(job + 0x38, owner != 0 ? (u64{R<u32>(owner + 0x1c)} << 32) | R<u32>(owner + 0x20) : 0);
    SubmitJob(job);
}
} // namespace

u64 PS4_SYSV_ABI MeshNearestTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("nearest")) {
        return 0;
    }
    nearest_runs.fetch_add(1, std::memory_order_relaxed);
    // the nearest-point queries (array 0x06833268), one engine job (0x01276300) each, under the array's lock
    const u64 queries = Global(0x06833268);
    ArrayLock(queries);
    for (u32 i = 0; i < R<u32>(queries + 8); ++i) {
        const u64 q = R<u64>(R<u64>(queries) + 8ull * i);
        Job(Global(0x01276300), 0x50, 0x026d0e90, [q](u64 job) { W<u64>(job + 0x40, q); });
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
    const s32 first = R<s32>(slot + 4);
    const u32 count = R<u32>(slot + 8);
    for (u32 k = 1; k <= count; ++k) {
        const s32 candidate = first + static_cast<s32>(k) - 1;
        if (R<s32>(nodes + 0xc0ull * static_cast<u64>(static_cast<s64>(candidate)) + 0xb4) >= 0) {
            return candidate;
        }
    }
    return none;
}
/// The section's hit-pair array (+ 0x130: 0x1c-byte entries, count + 0x138, capacity + 0x13c, allocator + 0x140) given `capacity`
/// entries (bytes = capacity / 2 * 0x38, as the engine computes from the hit count).
void SizeHitPairs(u64 s, u32 capacity) {
    if (R<u32>(s + 0x13c) == capacity) {
        return;
    }
    W<u32>(s + 0x13c, capacity);
    const u64 data = R<u64>(s + 0x130);
    const u64 bytes = u64{capacity / 2} * 0x38;
    u64 fresh;
    if (data != 0) {
        const u32 header = R<u32>(data - 0x10);
        const u64 a = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, data, bytes, 4, 1);
    } else {
        const u64 a = AllocatorAt(R<u32>(s + 0x140));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, 4, 1);
    }
    W<u64>(s + 0x130, fresh);
}
} // namespace

u64 PS4_SYSV_ABI MeshAfterTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("after")) {
        return 0;
    }
    after_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 sections = Global(0x06833250), meshes = Global(0x06833238);
    ArrayLock(sections);
    for (u32 i = 0; i < R<u32>(sections + 8); ++i) {
        const u64 s = R<u64>(R<u64>(sections) + 8ull * i);
        const u64 mesh = R<u64>(s + 0x38);
        bool known = false;
        for (u32 k = 0; k < R<u32>(meshes + 8) && !known; ++k) {
            known = R<u64>(R<u64>(meshes) + 8ull * k) == mesh;
        }
        if (!known) {
            continue;
        }
        after_sections.fetch_add(1, std::memory_order_relaxed);
        // the section's record slot (index + 0x40 into the mesh's slots + 0x248) or else slot (~index & 1): its first usable node
        const u64 slots = R<u64>(mesh + 0x248);
        const s32 index = R<s32>(s + 0x40);
        const u64 slot = slots + 0x1cull * static_cast<u64>(static_cast<s64>(index));
        const u64 nodes = R<u64>(mesh + 0x230);
        s32 hit = -1;
        if (R<u32>(slot) != 0) {
            hit = FirstNode(slot, nodes, -1);
            if (hit < 0) {
                hit = FirstNode(slots + 0x1cull * (~static_cast<u32>(index) & 1u), nodes, hit);
            }
        }
        if (hit < 0) {
            W<u32>(s + 0x108, 0);
            W<u32>(s + 0x120, 0);
            W<u32>(s + 0x138, 0);
            SizeHitPairs(s, 0);
            continue;
        }
        after_hits.fetch_add(1, std::memory_order_relaxed);
        const u64 node = nodes + 0xc0ull * static_cast<u64>(hit);
        W<u32>(s + 0x70, R<u32>(node + 0xb4));
        W<u32>(s + 0x74, hit > 0 ? 1 : 0);
        // the engine copies the slot's first node (not the usable one) here
        std::memcpy(reinterpret_cast<void*>(s + 0x80),
                    reinterpret_cast<const void*>(nodes + 0xc0ull * static_cast<u64>(static_cast<s64>(R<s32>(slot + 4)))), 16);
        const u64 frame = R<u64>(mesh + 0x1d8) + 0x70ull * static_cast<u64>(static_cast<s64>(R<s32>(node + 0xb4)));
        CallA(0x0128ac60, frame, s + 0x90, R<u64>(frame + 0x40), R<u64>(frame + 0x48), frame + 0x50, u64{R<u32>(frame + 0x60)}, node);
        const float a = R<float>(s + 0xc0), b = R<float>(s + 0xc4), c = R<float>(s + 0xc8);
        const u32 d = R<u32>(s + 0xcc);
        W<u32>(s + 0x108, 0);
        // each probe point (+ 0x10, 16 bytes each, count + 0x18) placed in the mesh's frame and resolved against the node; the chosen
        // probe (+ 0x34, or all when negative) kept in the hits (+ 0x100, 0x90 bytes each)
        alignas(16) u8 origin[16];
        std::memcpy(origin, reinterpret_cast<const void*>(mesh + 0x190), 16);
        for (u32 k = 0; k < R<u32>(s + 0x18); ++k) {
            alignas(16) u8 placed[16], point[16], world[16], result[0x90];
            CallA(0x01270d70, reinterpret_cast<u64>(placed), reinterpret_cast<u64>(origin), s + 0x50);
            const u64 p = R<u64>(s + 0x10) + 0x10ull * k;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(0x01275b00))(reinterpret_cast<u64>(point), R<float>(p),
                                                                                             R<float>(p + 4), R<float>(p + 8));
            CallA(0x01270d70, reinterpret_cast<u64>(world), reinterpret_cast<u64>(placed), reinterpret_cast<u64>(point));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(0x01275c30))(
                reinterpret_cast<u64>(result), node, reinterpret_cast<u64>(world), R<float>(s + 0xc), 0.f);
            if (const s32 chosen = R<s32>(s + 0x34); chosen < 0 || k == static_cast<u32>(chosen)) {
                CallA(0x01276130, s + 0x100, reinterpret_cast<u64>(result));
            }
        }
        const u32 hits = R<u32>(s + 0x108);
        W<u32>(s + 0x120, 0);
        W<u32>(s + 0x138, 0);
        SizeHitPairs(s, hits * 2);
        if (hits * 2 != 0) {
            W<u32>(s + 0x138, hits * 2);
            for (u32 k = 0; k < R<u32>(s + 0x138); ++k) {
                std::memset(reinterpret_cast<void*>(R<u64>(s + 0x130) + 0x1cull * k), 0, 0x1c);
            }
        }
        // one job (engine body 0x01272510) per hit
        for (u32 j = 0; j < R<u32>(s + 0x108); ++j) {
            Job(Global(0x01272510), 0x50, 0x026d0e70, [&](u64 job) {
                W<u64>(job + 0x40, s + 0x118);
                W<u64>(job + 0x48, s + 0x130);
                W<u32>(job + 0x50, j);
                W<u64>(job + 0x58, s + 0x148);
                W<u64>(job + 0x60, mesh + 0x1d8);
                W<u64>(job + 0x68, R<u64>(s + 0x100) + 0x90ull * j);
                W<u64>(job + 0x70, R<u64>(s + 0x28));
                W<u32>(job + 0x78, R<u32>(s + 0x30));
                W<float>(job + 0x80, -a);
                W<float>(job + 0x84, -b);
                W<float>(job + 0x88, -c);
                W<u32>(job + 0x8c, d);
                W<u32>(job + 0x90, R<u32>(s + 0x70));
                W<u64>(job + 0x98, R<u64>(s + 0x60));
            });
            after_jobs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ArrayUnlock(sections);
    return 1ull << 63;
}

namespace {
std::atomic<u64> before_runs{0}, before_meshes{0}, before_sections{0};
} // namespace

u64 PS4_SYSV_ABI MeshBeforeProbe(u64, u64, u64, u64, u64, u64, u64, u64) {
    // a census only (the engine's Before tick still runs): how many query meshes (0x06833238) and sections (0x06833250) it would see
    before_runs.fetch_add(1, std::memory_order_relaxed);
    before_meshes.fetch_add(R<u32>(Global(0x06833238) + 8), std::memory_order_relaxed);
    before_sections.fetch_add(R<u32>(Global(0x06833250) + 8), std::memory_order_relaxed);
    return 0;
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
        return reinterpret_cast<u64>(&MeshBeforeProbe);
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
    extra["before"] = {{"runs", before_runs.load()}, {"meshes", before_meshes.load()}, {"sections", before_sections.load()}};
    out.update(extra);
    return out;
}

} // namespace Core::NativeSpatial
