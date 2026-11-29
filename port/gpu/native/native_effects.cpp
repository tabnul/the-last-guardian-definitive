// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17f: effects and environment tasks done by our code. Written from the engine's code read in Ghidra (asm and
// decompile side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_EFFECTS=1, per part with TLG_EFFECTS_OFF=wind,area,
// color.

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_effects.h"
#include "native/native_guest.h"

namespace Core::NativeEffects {
using namespace Core::NativeGuest;
namespace {

bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_ENGINE_EFFECTS");
    static const char* parts = std::getenv("TLG_EFFECTS_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}

std::atomic<u64> wind_runs{0}, wind_objects{0}, wind_far{0}, area_runs{0}, color_runs[2]{};

float FrameTime() {
    return R<float>(R<u64>(Global(App)) + 0x19c);
}
/// The engine's class walk (0x01d89a30): fn(object, user) for every live object of the class in `class_global`.
void Walk(u64 class_global, u64 fn, u64 user) {
    CallA(Gather, R<u64>(Global(class_global)), Global(fn), user);
}

} // namespace

u64 PS4_SYSV_ABI WindSwingTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("wind")) {
        return 0;
    }
    wind_runs.fetch_add(1, std::memory_order_relaxed);
    float dt = FrameTime();
    // the wind settings singleton (class 0x069f3550, key 0x069f3690): + 0x24 bit 0 switches the swing off
    const u64 settings = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x069f3550)), Global(0x069f3690), u64{0});
    if ((R<u8>(settings + 0x24) & 1) != 0) {
        return 1ull << 63;
    }
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } swings{0, 0, 0, 0, 0};
    if (const u64 a = R<u64>(GuestTcb() - 0x40); a != 0) {
        swings.allocator = R<u32>(a + 0x18);
    }
    if (static_cast<u32>(CallA(0x01d897c0, R<u64>(Global(0x069f3558)), reinterpret_cast<u64>(&swings))) != 0) {
        // Trico ("Condor"), its position lifted by 2.5 (0x024eb068)
        const u64 hash = CallA(0x01e45080, Global(0x025a5c7b));
        const u32 name = static_cast<u32>(CallA(0x01e45240, Global(0x025a5c7b), hash & 0xffffffffu, u64{6}, u64{0}));
        const u64 condor = NamedLive(name);
        NameUnref(name);
        float cx = 0.f, cy = 0.f, cz = 0.f;
        if (condor != 0) {
            cx = R<float>(condor + 0x120);
            cz = R<float>(condor + 0x128);
            cy = R<float>(condor + 0x124) + R<float>(Global(0x024eb068));
        }
        const float far2 = R<float>(Global(0x024eb06c)); // 5.7 m squared
        for (u32 i = 0; i < swings.count; ++i) {
            const u64 w = R<u64>(swings.data + 8ull * i);
            if (R<u32>(w + 0x30) == 0) {
                continue;
            }
            if (condor != 0 && ((R<u64>(w + 0x30) >> 34) & 1) != 0) {
                const u64 body = R<u64>(w + 0x28);
                const float dx = R<float>(body + 0x120) - cx, dy = R<float>(body + 0x124) - cy, dz = R<float>(body + 0x128) - cz;
                const float d2 = dy * dy + dx * dx + dz * dz;
                const u32 flags = R<u32>(w + 0x178);
                W<u32>(w + 0x178, d2 > far2 ? (flags | 1) : (flags & ~1u));
                if (d2 > far2) {
                    wind_far.fetch_add(1, std::memory_order_relaxed);
                }
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(0x01e68040))(w, dt);
            wind_objects.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (swings.data != 0) {
        FreeBlock(swings.data);
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI AreaFxTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("area")) {
        return 0;
    }
    area_runs.fetch_add(1, std::memory_order_relaxed);
    if (float dt = FrameTime(); !(R<float>(Global(0x024eb070)) > dt)) {
        Walk(0x06883b30, 0x018a4d30, reinterpret_cast<u64>(&dt));
    }
    return 1ull << 63;
}

namespace {
u64 ColorWalk(u64 threshold, u64 fn, u32 which) {
    if (Off("color")) {
        return 0;
    }
    color_runs[which].fetch_add(1, std::memory_order_relaxed);
    if (float dt = FrameTime(); !(R<float>(Global(threshold)) > dt)) {
        ClassLock();
        Walk(0x06838618, fn, reinterpret_cast<u64>(&dt));
        ClassUnlock();
    }
    return 1ull << 63;
}
} // namespace

u64 PS4_SYSV_ABI ColorPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return ColorWalk(0x024eb074, 0x013d9f70, 0);
}

u64 PS4_SYSV_ABI ColorTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return ColorWalk(0x024eb078, 0x013da030, 1);
}

namespace {
std::atomic<u64> water_runs{0}, water_samplers{0}, water_dropped{0};
/// An engine array of 16-byte entries (counted pointer + 0, a value + 8): data + 0, count + 8, capacity + 0xc, allocator + 0x10.
struct alignas(8) PairArray {
    u64 data = 0;
    u32 count = 0, capacity = 0, allocator = 0, lock = 0;
};
void ReleasePairs(PairArray& a) {
    for (u32 k = 0; k < a.count; ++k) {
        const u64 slot = a.data + 0x10ull * k;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    if (a.data != 0) {
        FreeBlock(a.data);
    }
}
/// The water class walk's callback (engine 0x018e4540): a water body that is off (+ 0x30 == 0), asleep (+ 0x9c bit 0) or busy (+ 0xe0)
/// samples into a throwaway list when it has samples (+ 0xe4) and clears + 0x9d bit 0; otherwise it samples the frame's samplers. The
/// sampling is the body's vtable + 0x48 (body, list, frame time in xmm0).
u64 PS4_SYSV_ABI WaterBody(u64 w, u64 user) {
    const float dt = R<float>(user + 8);
    const auto sample = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(w, 0x48));
    if (R<u32>(w + 0x30) != 0 && (R<u8>(w + 0x9c) & 1) == 0 && R<u32>(w + 0xe0) == 0) {
        sample(w, R<u64>(user), dt);
        return 1;
    }
    if (R<u32>(w + 0xe4) != 0) {
        PairArray scratch;
        scratch.allocator = ThreadAllocatorIndex();
        sample(w, reinterpret_cast<u64>(&scratch), dt);
        ReleasePairs(scratch);
    }
    W<u8>(w + 0x9d, R<u8>(w + 0x9d) & 0xfe);
    return 1;
}
} // namespace

u64 PS4_SYSV_ABI WaterSamplerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("water")) {
        return 0;
    }
    water_runs.fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    if (R<float>(Global(0x024eb064)) > dt || R<u32>(R<u64>(Global(0x06885dc8)) + 0x88) == 0) {
        return 1ull << 63;
    }
    // the frame's water samplers (0x0199b860), those without a live target (+ 0x38 -> + 0x30) dropped from the last back
    PairArray samplers;
    samplers.allocator = ThreadAllocatorIndex();
    CallA(0x0199b860, reinterpret_cast<u64>(&samplers));
    if (samplers.count != 0) {
        for (s32 i = static_cast<s32>(samplers.count) - 1; i >= 0; --i) {
            const u64 target = R<u64>(R<u64>(samplers.data + 0x10ull * static_cast<u32>(i)) + 0x38);
            if (target != 0 && R<u32>(target + 0x30) != 0) {
                continue;
            }
            const u32 last = samplers.count - 1;
            if (static_cast<u32>(i) < last) {
                const u64 at = samplers.data + 0x10ull * static_cast<u32>(i), from = samplers.data + 0x10ull * last;
                const u64 moved = R<u64>(from);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(at)).exchange(moved);
                if (moved != old) {
                    AddRef(moved);
                    Release(old);
                }
                W<u64>(at + 8, R<u64>(from + 8));
            }
            const u64 tail = samplers.data + 0x10ull * (samplers.count - 1);
            if (const u64 o = R<u64>(tail); o != 0) {
                W<u64>(tail, 0);
                Release(o);
            }
            samplers.count -= 1;
            water_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        water_samplers.fetch_add(samplers.count, std::memory_order_relaxed);
        // every water body (class 0x06885dc8) samples them, under the class lock
        struct alignas(8) {
            u64 list;
            float dt;
        } user{reinterpret_cast<u64>(&samplers), dt};
        ClassLock();
        CallA(Gather, R<u64>(Global(0x06885dc8)), reinterpret_cast<u64>(&WaterBody), reinterpret_cast<u64>(&user));
        ClassUnlock();
        for (u32 k = 0; k < samplers.count; ++k) {
            const u64 slot = samplers.data + 0x10ull * k;
            if (const u64 o = R<u64>(slot); o != 0) {
                W<u64>(slot, 0);
                Release(o);
            }
        }
    }
    if (samplers.data != 0) {
        FreeBlock(samplers.data);
    }
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "effects_wind_swing") {
        return reinterpret_cast<u64>(&WindSwingTick);
    }
    if (n == "effects_water_sampler") {
        return reinterpret_cast<u64>(&WaterSamplerTick);
    }
    if (n == "effects_area_fx") {
        return reinterpret_cast<u64>(&AreaFxTick);
    }
    if (n == "effects_color_prepare") {
        return reinterpret_cast<u64>(&ColorPrepareTick);
    }
    if (n == "effects_color_tick") {
        return reinterpret_cast<u64>(&ColorTick);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out = {{"wind", {{"runs", wind_runs.load()}, {"objects", wind_objects.load()}, {"far", wind_far.load()}}},
                          {"area", {{"runs", area_runs.load()}}},
                          {"water", {{"runs", water_runs.load()}, {"samplers", water_samplers.load()}, {"dropped", water_dropped.load()}}},
                          {"color", {color_runs[0].load(), color_runs[1].load()}}};
    return out;
}

} // namespace Core::NativeEffects
