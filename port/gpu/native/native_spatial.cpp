// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17e: spatial queries and navigation done by our code. Written from the engine's code read in Ghidra (asm and
// decompile side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_SPATIAL=1, per part with TLG_SPATIAL_OFF=points,
// tracking,update.

#include <xmmintrin.h>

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

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "spatial_point_tracker") {
        return reinterpret_cast<u64>(&PointTrackerTick);
    }
    if (n == "spatial_tracking_tick") {
        return reinterpret_cast<u64>(&TrackingTick);
    }
    if (n == "spatial_tracking_update") {
        return reinterpret_cast<u64>(&TrackingUpdate);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"points", {{"runs", point_runs.load()}, {"queued", point_queued.load()}}},
            {"tracking", {{"runs", tracking_runs.load()}, {"found", tracking_found.load()}, {"removed", tracking_removed.load()}}},
            {"update", {{"runs", update_runs.load()}, {"nodes", update_nodes.load()}}}};
}

} // namespace Core::NativeSpatial
