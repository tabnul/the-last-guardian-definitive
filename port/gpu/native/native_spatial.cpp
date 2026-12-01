// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17e: spatial queries and navigation done by our code. Written from the engine's code read in Ghidra (asm and
// decompile side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_SPATIAL=1, per part with TLG_SPATIAL_OFF=points,
// tracking,update.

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

#include "native/native_c_path.h"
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
std::atomic<u64> before_runs{0}, before_meshes{0}, before_sections{0}, before_tris{0}, before_swept{0}, before_hits{0};
#pragma clang fp contract(off)
// MeshSectionBeforeQuery_Tick (0x01257370) with query meshes, ours. Written from the asm (no FMA; rsqrtss + one Newton step as the engine).
float BqG(u64 ghidra) {
    return R<float>(Global(ghidra));
}
/// 1 / sqrt(l) as the engine writes it: (y y l - 3) (y * -0.5), y = rsqrtss(l).
float BqNewton(float l) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(l)));
    return (y * y * l + BqG(0x024eb09c)) * (y * BqG(0x024eb098));
}
/// The same, 0 unless l - 1e-10 > 0.
float BqNewtonOrZero(float l) {
    return l + BqG(0x024eb0a4) > 0.f ? BqNewton(l) : 0.f;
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
    const u64 a = R<u64>(GuestTcb() - 0x40);
    return a != 0 ? R<u32>(a + 0x18) : 0;
}
u32 BqAllocator() { // the scratch allocator ([0x06833208] when set, else the thread's)
    const u64 a = R<u64>(Global(0x06833208));
    return a != 0 ? R<u32>(a + 0x18) : BqTlsAllocator();
}
u64 BqAlloc(u32 index, u64 bytes, u64 align) {
    const u64 a = AllocatorAt(index);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, align, 1);
}
u64 BqRealloc(u64 data, u64 bytes, u64 align) {
    const u32 header = R<u32>(data - 0x10);
    const u64 a = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, data, bytes, align, 1);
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
    const float a = R<float>(q), b = R<float>(q + 4), c = R<float>(q + 8), d = R<float>(q + 0xc);
    const float a2 = a * a, b2 = b * b, c2 = c * c, d2 = d * d;
    const float inv = BqG(0x024eb0a0) / ((b2 + a2) + (c2 + d2));
    const float t = ((b2 - a2) - c2) + d2;
    const float twice = inv + inv;
    h[0] = (b * a - d * c) * twice;
    h[1] = inv * t;
    h[2] = (d * a + c * b) * twice;
    h[3] = 1.f;
}
/// The heading handed on: the mesh's own direction (+ 0xe0..0xec) unless its x, y, z are all zero (or NaN), then minus the body's.
void BqDirection(u64 mesh, const float* h, float* out) {
    const float x = R<float>(mesh + 0xe0), y = R<float>(mesh + 0xe4), z = R<float>(mesh + 0xe8);
    if (BqZeroOrNan(x) && BqZeroOrNan(y) && BqZeroOrNan(z)) {
        out[0] = -h[0], out[1] = -h[1], out[2] = -h[2], out[3] = h[3];
        return;
    }
    out[0] = x, out[1] = y, out[2] = z, out[3] = R<float>(mesh + 0xec);
}
/// The turn that brings the forward axis (0x06833160..) onto the direction seen from the mesh (+ 0xd0 set), else identity.
void BqTurn(u64 mesh, const float* dir, float* q) {
    std::memcpy(q, reinterpret_cast<const void*>(Global(0x06833180)), 16);
    if (R<u32>(mesh + 0xd0) == 0) {
        return;
    }
    alignas(16) float a[4] = {-dir[0], -dir[1], -dir[2], dir[3]};
    alignas(16) float b[4] = {-R<float>(mesh + 0x190), -R<float>(mesh + 0x194), -R<float>(mesh + 0x198), R<float>(mesh + 0x19c)};
    alignas(16) float local[4];
    CallA(0x01272150, reinterpret_cast<u64>(local), reinterpret_cast<u64>(a), reinterpret_cast<u64>(b));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float)>(Global(0x01272270))(
        reinterpret_cast<u64>(q), BqG(0x06833160), BqG(0x06833164), BqG(0x06833168), local[0], local[1], local[2]);
}
/// A triangle's unit normal and plane distance from three points (x, y, z at + 0, + 0x10, + 0x20), the engine's operation order.
void BqPlane(u64 v, float* n, float& d) {
    const float x0 = R<float>(v), y0 = R<float>(v + 4), z0 = R<float>(v + 8);
    const float x1 = R<float>(v + 0x10), y1 = R<float>(v + 0x14), z1 = R<float>(v + 0x18);
    const float x2 = R<float>(v + 0x20), y2 = R<float>(v + 0x24), z2 = R<float>(v + 0x28);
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
/// 0xb0 bytes each) with each one's surface mask from the filters (mesh + 0x88 ? + 0x90 : none), then 0x0128c780 adds those of the found
/// objects; then the grid (+ 0x1f0, cells of 0.2 over the box + 0x200 .. + 0x21f) of record lists.
void BqTriangles(u64 mesh, BqArray& found, const float* box) {
    const u64 list = mesh + 0x1d0;
    CallA(0x0128bf10, list);
    W<u32>(mesh + 0x1e0, 0);
    if (R<u32>(mesh + 0x1e4) != 0) {
        W<u32>(mesh + 0x1e4, 0);
        const u64 data = R<u64>(mesh + 0x1d8);
        W<u64>(mesh + 0x1d8, data != 0 ? BqRealloc(data, 0, 0x10) : BqAlloc(R<u32>(mesh + 0x1e8), 0, 0x10));
    }
    alignas(16) BqArray a{}, b{};
    a.allocator = BqAllocator();
    b.allocator = BqAllocator();
    const bool own_filters = R<u32>(mesh + 0x88) != 0;
    const u64 filters = own_filters ? mesh + 0x90 : reinterpret_cast<u64>(&a);
    if (R<u32>(R<u64>(mesh + 0x260) + 0x18) != 0) {
        CallA(0x0128c100, list, R<u64>(mesh + 0x260), filters, R<u64>(mesh + 0xf8));
    } else if (const u64 tris = R<u64>(R<u64>(mesh + 0x10) + 0x120); R<u32>(tris + 0x50) != 0) {
        u32 slot = R<u32>(mesh + 0x1e0);
        CallA(0x0128c690, mesh + 0x1d8, u64{R<u32>(tris + 0x50)});
        for (u32 i = 0; i < R<u32>(tris + 0x50); ++i, ++slot) {
            const u64 e = R<u64>(tris + 0x48) + 0xb0ull * i;
            const u64 from = R<u32>(tris + 0x20) != 0 ? R<u64>(tris + 0x18) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(e + 0xa4))) : tris + 0x10;
            const u64 o = R<u64>(from);
            const u64 c = R<u64>(o + 0x28);
            u64 comp = 0;
            if (c != 0) {
                u32 next = 0;
                comp = NextComponent(c, 0x06833540, next);
            }
            float n[3], d;
            BqPlane(e, n, d);
            if (BqFlat(n)) {
                continue;
            }
            before_tris.fetch_add(1, std::memory_order_relaxed);
            const u32 index = R<u32>(e + 0xa8);
            u32 mask = 0xffffffffu;
            if (const u32 nf = R<u32>(filters + 8); nf != 0) {
                u32 hit = 0, miss = 0;
                const u64 fd = R<u64>(filters);
                for (u32 j = 0; j < nf; ++j) {
                    const u64 f = fd + 0x48ull * j;
                    if (const u32 names = R<u32>(f + 0x10); names != 0) {
                        if (c == 0) {
                            continue;
                        }
                        bool named = false;
                        for (u32 k = 0; k < names && !named; ++k) {
                            named = R<u32>(R<u64>(f + 8) + 4ull * k) == R<u32>(c + 0x210);
                        }
                        if (!named) {
                            continue;
                        }
                    }
                    const u32 values = R<u32>(f + 0x28);
                    if (values == 0) {
                        continue;
                    }
                    bool matched = false;
                    if (comp != 0) {
                        const u64 s = R<u64>(comp + 0x38);
                        const u64 at = R<u64>(s + 0x38) == 0 || R<u32>(s + 0x40) - 1u < 2u ? s + 0x50 : R<u64>(R<u64>(s + 0x38) + 0x20) + 0x30;
                        const u64 kind = Global(0x068335a0) + 0x28ull * R<u32>(f);
                        const u32 shift = R<u8>(kind + 0x18) & 31, width = R<u8>(kind + 0x1c) & 31;
                        const u32 v = (R<u32>(R<u64>(at) + 4ull * index) >> shift) & ((1u << width) - 1u);
                        for (u32 k = 0; k < values && !matched; ++k) {
                            matched = R<u32>(R<u64>(f + 0x20) + 4ull * k) == v;
                        }
                    }
                    hit |= R<u32>(f + (matched ? 0x38 : 0x3c));
                    miss |= R<u32>(f + (matched ? 0x40 : 0x44));
                }
                mask = ~miss & hit;
            }
            const u64 r = R<u64>(mesh + 0x1d8) + 0x70ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(slot)));
            std::memcpy(reinterpret_cast<void*>(r), reinterpret_cast<const void*>(e), 0x30);
            W<float>(r + 0x30, n[0]);
            W<float>(r + 0x34, n[1]);
            W<float>(r + 0x38, n[2]);
            W<float>(r + 0x3c, d);
            W<u64>(r + 0x40, o);
            std::memset(reinterpret_cast<void*>(r + 0x48), 0, 0x14);
            W<s32>(r + 0x5c, -1);
            W<u32>(r + 0x60, index);
            W<u32>(r + 0x64, mask);
        }
    }
    CallA(0x0128c780, list, reinterpret_cast<u64>(&found), u64{R<u32>(mesh + 0x50)}, own_filters ? mesh + 0xa8 : reinterpret_cast<u64>(&b),
          reinterpret_cast<u64>(box), R<u64>(mesh + 0xf8));
    if (const u32 records = R<u32>(mesh + 0x1e0); records != 0) {
        std::memcpy(reinterpret_cast<void*>(mesh + 0x200), box, 0x20);
        const float k5 = BqG(0x024eb0a8);
        const u32 nx = static_cast<u32>(BqCvt64((R<float>(mesh + 0x210) - R<float>(mesh + 0x200)) * k5)) + 1;
        const u32 ny = static_cast<u32>(BqCvt64((R<float>(mesh + 0x214) - R<float>(mesh + 0x204)) * k5)) + 1;
        const u32 nz = static_cast<u32>(BqCvt64((R<float>(mesh + 0x218) - R<float>(mesh + 0x208)) * k5)) + 1;
        W<u32>(mesh + 0x220, nx);
        W<u32>(mesh + 0x224, ny);
        W<u32>(mesh + 0x228, nz);
        const u32 bytes = nz * nx * ny * 8;
        const u64 pool = R<u64>(mesh + 0x1d0);
        u64 grid = 0;
        if (bytes != 0) {
            if (pool != 0) {
                grid = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(pool, 0x20))(pool, bytes, 0x20, 1);
            } else {
                u64 a2 = R<u64>(GuestTcb() - 0x40);
                if (a2 == 0) {
                    a2 = R<u64>(Global(0x069ac2c0));
                    W<u64>(GuestTcb() - 0x40, a2);
                }
                if (a2 != 0) {
                    grid = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a2, 0x20))(a2, bytes, 0x20, 1);
                } else if (const u64 raw = CallA(0x024bdc18, u64{(bytes + 0x10u) & ~7u}); raw != 0) {
                    W<u8>(raw, 0xc);
                    W<u16>(raw + 2, 0);
                    W<u8>(raw + 1, 0);
                    W<u32>(raw + 4, bytes);
                    W<u32>(raw + 8, bytes + 0x10);
                    grid = raw + 0x10;
                }
            }
        }
        W<u64>(mesh + 0x1f0, grid);
        std::memset(reinterpret_cast<void*>(grid), 0, u64{nz} * ny * ((u64{nx} * 8) & 0x7fffffff8ull));
        const float big = BqG(0x024eb0ac), nbig = BqG(0x024eb0b0), lo_pad = BqG(0x024eb0b4), hi_pad = BqG(0x024eb0b8);
        const auto clamp = [](s32 v, u32 last) -> u32 {
            s32 r = static_cast<s32>(last);
            if (v <= r) {
                r = v;
            }
            return v < 0 ? 0u : static_cast<u32>(r);
        };
        for (u32 k = 0; k < R<u32>(mesh + 0x1e0); ++k) {
            const u64 r = R<u64>(mesh + 0x1d8) + 0x70ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k)));
            const float x0 = R<float>(r), y0 = R<float>(r + 4), z0 = R<float>(r + 8);
            const float x1 = R<float>(r + 0x10), y1 = R<float>(r + 0x14), z1 = R<float>(r + 0x18);
            const float x2 = R<float>(r + 0x20), y2 = R<float>(r + 0x24), z2 = R<float>(r + 0x28);
            const float mnx = BqMin(BqMin(big, x0), BqMin(x1, x2)), mny = BqMin(BqMin(big, y0), BqMin(y1, y2));
            const float mnz = BqMin(BqMin(big, z0), BqMin(z1, z2));
            const float mxx = BqMax(BqMax(nbig, x0), BqMax(x1, x2)), mxy = BqMax(BqMax(nbig, y0), BqMax(y1, y2));
            const float mxz = BqMax(BqMax(nbig, z0), BqMax(z1, z2));
            const float lx = R<float>(mesh + 0x200), ly = R<float>(mesh + 0x204), lz = R<float>(mesh + 0x208);
            const u32 gx = R<u32>(mesh + 0x220), gy = R<u32>(mesh + 0x224), gz = R<u32>(mesh + 0x228);
            const u32 x_lo = clamp(BqCvt32(((mnx + lo_pad) - lx) * k5), gx - 1), y_lo = clamp(BqCvt32(((mny + lo_pad) - ly) * k5), gy - 1);
            const u32 z_lo = clamp(BqCvt32(((mnz + lo_pad) - lz) * k5), gz - 1);
            const u32 x_hi = clamp(BqCvt32(((hi_pad - lx) + mxx) * k5), gx - 1), y_hi = clamp(BqCvt32(((hi_pad - ly) + mxy) * k5), gy - 1);
            const u32 z_hi = clamp(BqCvt32(((hi_pad - lz) + mxz) * k5), gz - 1);
            for (u32 z = z_lo; z <= z_hi; ++z) {
                for (u32 y = y_lo; y <= y_hi; ++y) {
                    for (u32 x = x_lo; x <= x_hi; ++x) {
                        const u32 cell = (R<u32>(mesh + 0x224) * z + y) * R<u32>(mesh + 0x220) + x;
                        u64 l = R<u64>(grid + 8ull * cell);
                        if (l == 0) {
                            u32 allocator;
                            if (pool != 0) {
                                l = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(pool, 0x20))(pool, 0x18, 0x20, 1);
                                allocator = R<u32>(pool + 0x18);
                            } else {
                                l = CallA(0x024bd918, u64{0x18});
                                allocator = BqTlsAllocator();
                            }
                            W<u64>(l, 0);
                            W<u32>(l + 8, 0);
                            W<u32>(l + 0xc, R<u32>(mesh + 0x1e0));
                            W<u32>(l + 0x10, allocator);
                            W<u32>(l + 0x14, 0);
                            const u64 old = R<u64>(l);
                            const u32 cap_bytes = R<u32>(l + 0xc) << 2;
                            W<u64>(l, old != 0 ? BqRealloc(old, cap_bytes, 4) : BqAlloc(R<u32>(l + 0x10), cap_bytes, 4));
                            W<u64>(grid + 8ull * cell, l);
                        }
                        const u32 at = R<u32>(l + 8), count = at + 1;
                        W<u32>(l + 8, count);
                        if (count > R<u32>(l + 0xc)) {
                            const u32 capacity = BqGrow(count, 0x100000);
                            W<u32>(l + 0xc, capacity);
                            const u64 old = R<u64>(l);
                            W<u64>(l, old != 0 ? BqRealloc(old, capacity << 2, 4) : BqAlloc(R<u32>(l + 0x10), capacity << 2, 4));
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
    CallA(0x01271f90, reinterpret_cast<u64>(&a));
}

/// The swept check (mesh + 0xc8): each of the mesh's triangles (previous corners + 0, current + 0x40) is kept with both planes; the
/// body's position is carried from the current triangle's frame into the previous one's and 0x0128b480 tests the move against it. Any hit:
/// the position (into `p`) and the heading are taken from the hit. Returns whether any triangle hit.
bool BqSweep(u64 mesh, u64 body, float* p, float* h) {
    const u32 allocator = BqTlsAllocator();
    const u64 tris = R<u64>(R<u64>(mesh + 0x10) + 0x120);
    alignas(16) float moved[4];
    std::memcpy(moved, p, 16);
    u64 data = 0;
    u32 count = 0, capacity = 0;
    for (u32 i = 0; i < R<u32>(tris + 0x50); ++i) {
        const u64 e = R<u64>(tris + 0x48) + 0xb0ull * i;
        float n1[3], d1, n2[3], d2;
        BqPlane(e, n1, d1);
        BqPlane(e + 0x40, n2, d2);
        if (BqFlat(n1) || BqFlat(n2)) {
            continue;
        }
        const u32 at = count++;
        if (count > capacity) {
            capacity = BqGrow(count, 0x8000);
            data = data != 0 ? BqRealloc(data, u64{capacity} << 7, 0x10) : BqAlloc(allocator, u64{capacity} << 7, 0x10);
        }
        const u64 s = data + 0x80ull * at;
        std::memcpy(reinterpret_cast<void*>(s), reinterpret_cast<const void*>(e), 0x30);
        W<float>(s + 0x30, n1[0]);
        W<float>(s + 0x34, n1[1]);
        W<float>(s + 0x38, n1[2]);
        W<float>(s + 0x3c, d1);
        std::memcpy(reinterpret_cast<void*>(s + 0x40), reinterpret_cast<const void*>(e + 0x40), 0x30);
        W<float>(s + 0x70, n2[0]);
        W<float>(s + 0x74, n2[1]);
        W<float>(s + 0x78, n2[2]);
        W<float>(s + 0x7c, d2);
    }
    bool hit = false;
    const float third = BqG(0x024eb0bc);
    const float px = R<float>(body + 0x20), py = R<float>(body + 0x24), pz = R<float>(body + 0x28);
    for (u32 j = 0; j < count; ++j) {
        const u64 s = data + 0x80ull * j;
        // the current triangle's frame: edge u (corner 1 - corner 0), normal n, w = corner 0's fourth value
        const float X0 = R<float>(s + 0x40), ex = R<float>(s + 0x50) - X0, ey = R<float>(s + 0x54) - R<float>(s + 0x44);
        const float ez = R<float>(s + 0x58) - R<float>(s + 0x48);
        const float r = BqNewtonOrZero(ey * ey + (ex * ex + ez * ez));
        const float uz = r * ez, ux = r * ex, uy = r * ey;
        const float nx = R<float>(s + 0x70), ny = R<float>(s + 0x74), nz = R<float>(s + 0x78), w = R<float>(s + 0x4c);
        const float cy = nz * ux - nx * uz;
        const float cz = nx * uy - ux * ny;
        const float wnz = w * nz, wuz = w * uz, wcz = w * cz;
        const float A = wuz * ny - wnz * uy;
        const float L0 = uz * ny - nz * uy, L1 = wuz * cy - wcz * uy;
        const float B0 = -(wcz * ny) + wnz * cy, B1 = 0.f + -0.f * cy;
        const float mx = ((X0 + R<float>(s + 0x50)) + R<float>(s + 0x60)) * third;
        const float lane0 = A * L0 + B0 * ux, lane1 = nx * L1 + B1 * mx;
        const float det = lane0 - lane1, neg = lane1 - lane0;
        const float size = 0.f < det ? det : neg;
        // the inverse frame's entries; identity when the frame is degenerate
        float invA = 1.f, q10 = 0.f, invwcz = 0.f, r14 = 0.f, r13 = 0.f, r4 = 0.f;
        float m228 = 0.f, m230 = 1.f, m238 = 1.f, m240 = 0.f, m250 = 0.f, m258 = 0.f;
        if (size > BqG(0x024eb0c4)) {
            const float Z0 = R<float>(s + 0x48), Z1 = R<float>(s + 0x58);
            const float p250 = ny * L0 - cy * nx;
            const float p230 = L0 * uy - cy * ux;
            const float my = ((R<float>(s + 0x54) + R<float>(s + 0x44)) + R<float>(s + 0x64)) * third;
            const float p238 = my * L0 - mx * cy;
            const float q9 = my * nx - mx * ny;
            const float q0 = my * ux - mx * uy;
            const float qa = wnz * ux - wuz * nx;
            const float q12 = wuz * L0 - wcz * ux;
            const float q15 = wcz * nx - wnz * L0;
            const float inv = BqG(0x024eb0a0) / det;
            const float ninv = -inv;
            m228 = L1 * ninv;
            m258 = (w * p230) * ninv;
            const float mz = ((Z1 + Z0) + R<float>(s + 0x68)) * third;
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
        const float x0 = R<float>(s), z0 = R<float>(s + 8), z1 = R<float>(s + 0x18);
        const float fx = R<float>(s + 0x10) - x0, fy = R<float>(s + 0x14) - R<float>(s + 4), fz = z1 - z0;
        const float rr = BqNewtonOrZero(fy * fy + (fx * fx + fz * fz));
        const float vx = rr * fx, vy = rr * fy, vz = rr * fz;
        const float mx1 = R<float>(s + 0x30), my1 = R<float>(s + 0x34), mz1 = R<float>(s + 0x38);
        const float k13 = vz * my1 - mz1 * vy, k15 = mz1 * vx - mx1 * vz, k8 = mx1 * vy - vx * my1;
        const float cx1 = ((x0 + R<float>(s + 0x10)) + R<float>(s + 0x20)) * third;
        const float cy1 = ((R<float>(s + 0x14) + R<float>(s + 4)) + R<float>(s + 0x24)) * third;
        const float cz1 = ((z0 + z1) + R<float>(s + 0x28)) * third;
        alignas(16) float q[4];
        q[0] = k13 * t0 + ((vx * t2 + mx1 * t1) + cx1);
        q[1] = k15 * t0 + ((vy * t2 + my1 * t1) + cy1);
        q[2] = k8 * t0 + ((vz * t2 + mz1 * t1) + cz1);
        q[3] = 1.f;
        const u64 out = reinterpret_cast<u64>(moved);
        if (static_cast<u32>(CallA(0x0128b480, s, s + 0x10, s + 0x20, s + 0x30, reinterpret_cast<u64>(q), out, out, u64{1})) != 0) {
            hit = true;
        }
    }
    if (hit) {
        std::memcpy(p, moved, 16);
        BqHeading(body + 0x10, h);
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
    CallA(0x01283020, R<u64>(mesh + 0x10));
    const u64 body = R<u64>(mesh + 0x10);
    // the body's rotation (+ 0x280) normalised, identity when tiny
    alignas(16) float qn[4];
    {
        const float x = R<float>(body + 0x280), y = R<float>(body + 0x284), z = R<float>(body + 0x288), w = R<float>(body + 0x28c);
        const float l = (y * y + x * x) + (z * z + w * w);
        if (l > BqG(0x024eb094)) {
            const float r = BqNewton(l);
            qn[0] = r * x, qn[1] = r * y, qn[2] = r * z, qn[3] = r * w;
        } else {
            std::memcpy(qn, reinterpret_cast<const void*>(Global(0x06833180)), 16);
        }
    }
    u64 kind_a = 0, kind_b = 0; // the body's + 0x1a8 object when of the class in 0x069b1088 / 0x069af500
    if (const u64 o = R<u64>(body + 0x1a8); o != 0) {
        kind_a = IsClass(o, 0x069b1088) ? o : 0;
        kind_b = IsClass(o, 0x069af500) ? o : 0;
    }
    const u32 part = R<u32>(body + 0x200);
    float h[4] = {R<float>(body + 0x1e0), R<float>(body + 0x1e4), R<float>(body + 0x1e8), R<float>(body + 0x1ec)};
    alignas(16) float rot[4], tmp[4];
    std::memcpy(rot, reinterpret_cast<const void*>(Global(0x06833180)), 16);
    float ox = 0.f, oy = 0.f, oz = 0.f;
    bool attached = false;
    if (R<u32>(mesh + 0xc4) != 0 && R<u32>(mesh + 0x120) != 0) {
        CallA(0x01270d70, reinterpret_cast<u64>(tmp), reinterpret_cast<u64>(rot), mesh + 0x180);
        std::memcpy(rot, tmp, 16);
        ox = R<float>(mesh + 0x160), oy = R<float>(mesh + 0x164), oz = R<float>(mesh + 0x168);
        attached = true;
    } else if (R<u32>(mesh + 0xc0) != 0) {
        ox = R<float>(body + 0x290), oy = R<float>(body + 0x294), oz = R<float>(body + 0x298);
        CallA(0x01270d70, reinterpret_cast<u64>(tmp), reinterpret_cast<u64>(rot), reinterpret_cast<u64>(qn));
        std::memcpy(rot, tmp, 16);
    }
    CallA(0x01270d70, reinterpret_cast<u64>(tmp), body + 0x10, reinterpret_cast<u64>(rot));
    std::memcpy(reinterpret_cast<void*>(mesh + 0x190), tmp, 16);
    const float px = R<float>(body + 0x20) + ox, py = R<float>(body + 0x24) + oy, pz = R<float>(body + 0x28) + oz;
    W<float>(mesh + 0x1a0, px);
    W<float>(mesh + 0x1a4, py);
    W<float>(mesh + 0x1a8, pz);
    W<u32>(mesh + 0x1ac, R<u32>(body + 0x2c));
    if (attached) {
        BqHeading(body + 0x10, h);
    }
    // the box around the position (half size |max(+ 0x1c, + 0x18)|) and the physics query of objects in it
    const float half = std::fabs(BqMax(R<float>(mesh + 0x1c), R<float>(mesh + 0x18)));
    alignas(16) float box[8] = {px - half, py - half, pz - half, 1.f, px + half, py + half, pz + half, 1.f};
    alignas(16) BqArray found{};
    found.allocator = BqAllocator();
    struct alignas(16) Query {
        float box[8];
        u32 group, pad;
        BqArray hits;
    } query{};
    std::memcpy(query.box, box, 32);
    query.group = R<u32>(mesh + 0x50);
    query.hits.allocator = BqAllocator();
    const u64 phys = R<u64>(R<u64>(Global(App)) + 0xb0);
    CallA(0x0120d030, phys + 0x360);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(phys, 0x90))(phys, reinterpret_cast<u64>(&query));
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(phys + 0x360)).fetch_sub(1);
    for (u32 i = 0, n = query.hits.count; i < n; ++i) {
        const u64 o = R<u64>(query.hits.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
        if (R<u32>(R<u64>(o + 0x68) + 0xb0) - 5u > 1u || !IsClass(o, 0x069af960)) {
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
    if (const u32 names = R<u32>(mesh + 0x78); names != 0) {
        // only objects whose + 0x28 name (+ 0x210) is in the mesh's list (+ 0x70)
        const u32 allocator = BqAllocator();
        u64 keep = 0;
        u32 kept = 0, room = 0;
        for (u32 i = 0; i < found.count; ++i) {
            const u64 o = R<u64>(found.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            const u64 c = R<u64>(o + 0x28);
            if (c == 0) {
                continue;
            }
            for (u32 k = 0; k < R<u32>(mesh + 0x78); ++k) {
                if (R<u32>(R<u64>(mesh + 0x70) + 4ull * k) == R<u32>(c + 0x210)) {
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
    if (R<u32>(mesh + 0xcc) != 0) {
        BqTriangles(mesh, found, box);
    }
    alignas(16) float p[4];
    std::memcpy(p, reinterpret_cast<const void*>(mesh + 0x1a0), 16);
    bool swept = false;
    if (R<u32>(mesh + 0xc8) != 0) {
        before_swept.fetch_add(1, std::memory_order_relaxed);
        swept = BqSweep(mesh, body, p, h);
    }
    // the triangle record the body stands on (+ 0x1a8 object's class kinds and its part + 0x200), when not moved this step
    s32 before = -1;
    if (!swept && !attached && R<u32>(mesh + 0xc0) != 0 && R<u32>(mesh + 0x1e0) != 0) {
        const u32 n = R<u32>(mesh + 0x1e0);
        const u64 frames = R<u64>(mesh + 0x1d8);
        for (u32 i = 0; i < n; ++i) {
            const u64 r = frames + 0x70ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
            const bool same_part = R<u32>(r + 0x60) == part;
            if ((kind_a != 0 && R<u64>(r + 0x40) == kind_a && same_part) || (kind_b != 0 && R<u64>(r + 0x48) == kind_b && same_part)) {
                before = static_cast<s32>(i);
            }
        }
    }
    s32 now = before;
    const u64 list = mesh + 0x1d0;
    if (R<u32>(mesh + 0xc0) != 0) {
        float dir[4];
        BqDirection(mesh, h, dir);
        alignas(16) float turn[4];
        BqTurn(mesh, dir, turn);
        // probes up and down by + 0x18 along the turned mesh frame
        alignas(16) float up_in[4] = {0.f, R<float>(mesh + 0x18), 0.f, 1.f}, down_in[4] = {0.f, -R<float>(mesh + 0x18), 0.f, 1.f};
        alignas(16) float frame[4], up[4], down[4];
        CallA(0x01270d70, reinterpret_cast<u64>(frame), mesh + 0x190, reinterpret_cast<u64>(turn));
        CallA(0x01272150, reinterpret_cast<u64>(up), reinterpret_cast<u64>(up_in), reinterpret_cast<u64>(frame));
        CallA(0x01270d70, reinterpret_cast<u64>(frame), mesh + 0x190, reinterpret_cast<u64>(turn));
        CallA(0x01272150, reinterpret_cast<u64>(down), reinterpret_cast<u64>(down_in), reinterpret_cast<u64>(frame));
        const float fmax = BqG(0x024eb0c8);
        alignas(16) u8 r1[0x80], r2[0x80];
        alignas(16) float top[4] = {up[0] + p[0], up[1] + p[1], p[2] + up[2], p[3]};
        CallA(0x0128d940, list, reinterpret_cast<u64>(r1), reinterpret_cast<u64>(p), reinterpret_cast<u64>(top), u64{0xffffffffu});
        if (fmax > R<float>(reinterpret_cast<u64>(r1))) {
            const u64 a = reinterpret_cast<u64>(r1);
            up[0] = R<float>(a + 0x10) - p[0], up[1] = R<float>(a + 0x14) - p[1], up[2] = R<float>(a + 0x18) - p[2];
            up[3] = R<float>(a + 0x1c);
        }
        alignas(16) float from[4] = {up[0] + p[0], up[1] + p[1], p[2] + up[2], p[3]};
        alignas(16) float to[4] = {p[0] + down[0], p[1] + down[1], p[2] + down[2], p[3]};
        CallA(0x0128d940, list, reinterpret_cast<u64>(r2), reinterpret_cast<u64>(from), reinterpret_cast<u64>(to), u64{R<u32>(mesh + 0x40)});
        const float r2_d = R<float>(reinterpret_cast<u64>(r2));
        const auto take = [&](u64 a) {
            std::memcpy(p, reinterpret_cast<const void*>(a + 0x10), 16);
            h[0] = R<float>(a + 0x20), h[1] = R<float>(a + 0x24), h[2] = R<float>(a + 0x28), h[3] = R<float>(a + 0x2c);
            now = R<s32>(a + 0x30);
        };
        if (fmax > r2_d) {
            take(reinterpret_cast<u64>(r2));
        }
        if (attached && !(r2_d < fmax)) {
            CallA(0x0128d3e0, list, reinterpret_cast<u64>(r1), mesh + 0x190, reinterpret_cast<u64>(p), u64{R<u32>(mesh + 0x40)}, u64{0}, fmax, fmax,
                  fmax);
            if (fmax > R<float>(reinterpret_cast<u64>(r1))) {
                take(reinterpret_cast<u64>(r1));
            }
        }
        if (now != before) {
            W<u32>(mesh + 0x1b0, 1);
        }
        W<s32>(mesh + 0x1b4, now);
        before_hits.fetch_add(now >= 0 ? 1 : 0, std::memory_order_relaxed);
    } else {
        W<s32>(mesh + 0x1b4, now);
    }
    // the probe points (+ 0x28, count + 0x30) placed by the mesh frame and resolved; the chosen one (+ 0x4c, or all) kept in + 0x1b8
    float dir[4];
    BqDirection(mesh, h, dir);
    alignas(16) float turn[4];
    BqTurn(mesh, dir, turn);
    W<u32>(mesh + 0x1c0, 0);
    for (u32 k = 0; k < R<u32>(mesh + 0x30); ++k) {
        alignas(16) float placed[4], point[4], world[4];
        alignas(16) u8 result[0x90];
        CallA(0x01270d70, reinterpret_cast<u64>(placed), mesh + 0x190, reinterpret_cast<u64>(turn));
        const u64 pt = R<u64>(mesh + 0x28) + 0x10ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(0x01275af0))(reinterpret_cast<u64>(point), R<float>(pt),
                                                                                         R<float>(pt + 4), R<float>(pt + 8));
        CallA(0x01270d70, reinterpret_cast<u64>(world), reinterpret_cast<u64>(placed), reinterpret_cast<u64>(point));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(0x01275c30))(
            reinterpret_cast<u64>(result), reinterpret_cast<u64>(p), reinterpret_cast<u64>(world), R<float>(mesh + 0x18), 0.f);
        if (const s32 chosen = R<s32>(mesh + 0x4c); chosen < 0 || k == static_cast<u32>(chosen)) {
            CallA(0x01276130, mesh + 0x1b8, reinterpret_cast<u64>(result));
        }
    }
    const u32 hits = R<u32>(mesh + 0x1c0);
    W<u32>(mesh + 0x238, 0);
    W<u32>(mesh + 0x250, 0);
    if (R<u32>(mesh + 0x254) != hits * 2) {
        W<u32>(mesh + 0x254, hits * 2);
        const u64 old = R<u64>(mesh + 0x248);
        W<u64>(mesh + 0x248, old != 0 ? BqRealloc(old, hits * 0x38u, 4) : BqAlloc(R<u32>(mesh + 0x258), hits * 0x38u, 4));
    }
    if (hits * 2 != 0) {
        W<u32>(mesh + 0x250, hits * 2);
        for (u32 k = 0; k < R<u32>(mesh + 0x250); ++k) {
            std::memset(reinterpret_cast<void*>(R<u64>(mesh + 0x248) + 0x1cull * k), 0, 0x1c);
        }
    }
    // one job (engine body 0x01272510) per hit
    for (u32 j = 0; j < R<u32>(mesh + 0x1c0); ++j) {
        Job(Global(0x01272510), 0x50, 0x026d0e70, [&](u64 job) {
            W<u64>(job + 0x40, mesh + 0x230);
            W<u64>(job + 0x48, mesh + 0x248);
            W<u32>(job + 0x50, j);
            W<u64>(job + 0x58, mesh + 0x290);
            W<u64>(job + 0x60, mesh + 0x1d8);
            W<u64>(job + 0x68, R<u64>(mesh + 0x1b8) + 0x90ull * j);
            W<u32>(job + 0x70, R<u32>(mesh + 0x40));
            W<u32>(job + 0x74, R<u32>(mesh + 0x44));
            W<u32>(job + 0x78, R<u32>(mesh + 0x48));
            W<float>(job + 0x80, dir[0]);
            W<float>(job + 0x84, dir[1]);
            W<float>(job + 0x88, dir[2]);
            W<float>(job + 0x8c, dir[3]);
            W<s32>(job + 0x90, now);
            W<u64>(job + 0x98, R<u64>(mesh + 0x110));
        });
    }
    if (found.data != 0) {
        FreeBlock(found.data);
    }
}
#pragma clang fp contract(on)
} // namespace

u64 PS4_SYSV_ABI MeshBeforeTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("before")) {
        return 0;
    }
    before_runs.fetch_add(1, std::memory_order_relaxed);
    // the query lock (0x0683324c, 0 -> 1; the engine waits 100 us PS4 timer steps between tries, ours backs off), held for the whole step
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(Global(0x0683324c)));
    u32 tries = 0;
    for (u32 free = 0; !lock.compare_exchange_strong(free, 1u); free = 0) {
        Backoff(tries);
    }
    before_sections.fetch_add(R<u32>(Global(0x06833250) + 8), std::memory_order_relaxed);
    for (u32 i = 0; i < R<u32>(Global(0x06833238) + 8); ++i) {
        before_meshes.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a17_before_query_mesh", "query mesh {:#x} ({} meshes)", R<u64>(R<u64>(Global(0x06833238)) + 8ull * i), R<u32>(Global(0x06833238) + 8));
        BqMesh(R<u64>(R<u64>(Global(0x06833238)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)))));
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
