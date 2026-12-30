// SPDX-License-Identifier: GPL-2.0-or-later
// Effects and environment tasks done by our code. Written from the engine's code as it stands in the game program (asm and
// decompile side by side; no decompiler output copied).

#include <atomic>
#include <cmath>
#include <cstring>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_array.h"
#include "arico/binding/allocator.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/effects.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_object.h"
#include "arico/binding/game_state.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/systems/native_effects.h"
#include "arico/binding/native_guest.h"

namespace Core::NativeEffects {
using namespace Core::Binding;
using namespace Core::NativeGuest;
namespace {

std::atomic<u64> wind_runs{0}, wind_objects{0}, wind_far{0}, area_runs{0}, color_runs[2]{};

float FrameTime() {
    return R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
}
/// The engine's class walk (Gather): fn(object, user) for every live object of the class in `class_global`.
void Walk(u64 class_global, u64 fn, u64 user) {
    CallA(At::Gather, R<u64>(Global(class_global)), Global(fn), user);
}

} // namespace

u64 PS4_SYSV_ABI WindSwingTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    wind_runs.fetch_add(1, std::memory_order_relaxed);
    float dt = FrameTime();
    // the wind settings singleton (class WindSettingsClassRecord, key WindSettingsKey): + 0x24 bit 0 switches the swing off
    const u64 settings = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::WindSettingsClassRecord)), Global(At::WindSettingsKey), u64{0});
    if ((R<u8>(settings + offsetof(WindSettings, switches)) & 1) != 0) {
        return 1ull << 63;
    }
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } swings{0, 0, 0, 0, 0};
    if (const u64 a = R<u64>(ThreadAllocatorPlace()); a != 0) {
        swings.allocator = R<u32>(a + offsetof(HeapAllocator, table_index));
    }
    if (static_cast<u32>(CallA(At::LiveObjectsOfClass, R<u64>(Global(At::WindSwingClassRecord)), reinterpret_cast<u64>(&swings))) != 0) {
        // Trico ("Condor"), its position lifted by 2.5 (Number2_5)
        const u64 hash = CallA(At::NameHash, Global(At::CondorName));
        const u32 name = static_cast<u32>(CallA(At::NameId, Global(At::CondorName), hash & 0xffffffffu, u64{6}, u64{0}));
        const u64 condor = NamedLive(name);
        NameUnref(name);
        float cx = 0.f, cy = 0.f, cz = 0.f;
        if (condor != 0) {
            cx = R<float>(condor + offsetof(SceneNode, position[0]));
            cz = R<float>(condor + offsetof(SceneNode, position[2]));
            cy = R<float>(condor + offsetof(SceneNode, position[1])) + R<float>(Global(At::Number2_5));
        }
        const float far2 = R<float>(Global(At::Number32_49)); // 5.7 m squared
        for (u32 i = 0; i < swings.count; ++i) {
            const u64 w = R<u64>(swings.data + 8ull * i);
            if (R<u32>(w + offsetof(ObjectComponent, live)) == 0) {
                continue;
            }
            if (condor != 0 && ((R<u64>(w + offsetof(ObjectComponent, live)) >> 34) & 1) != 0) {
                const u64 body = R<u64>(w + offsetof(ObjectComponent, object));
                const float dx = R<float>(body + offsetof(SceneNode, position[0])) - cx, dy = R<float>(body + offsetof(SceneNode, position[1])) - cy, dz = R<float>(body + offsetof(SceneNode, position[2])) - cz;
                const float d2 = dy * dy + dx * dx + dz * dz;
                const u32 flags = R<u32>(w + offsetof(WindSwing, flags));
                W<u32>(w + offsetof(WindSwing, flags), d2 > far2 ? (flags | 1) : (flags & ~1u));
                if (d2 > far2) {
                    wind_far.fetch_add(1, std::memory_order_relaxed);
                }
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::StepHangingObject))(w, dt);
            wind_objects.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (swings.data != 0) {
        FreeBlock(swings.data);
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI AreaFxTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    area_runs.fetch_add(1, std::memory_order_relaxed);
    if (float dt = FrameTime(); !(R<float>(Global(At::Number1EMinus05_7)) > dt)) {
        Walk(At::AreaEffectClass, At::AreaEffectStep, reinterpret_cast<u64>(&dt));
    }
    return 1ull << 63;
}

namespace {
u64 ColorWalk(u64 threshold, u64 fn, u32 which) {
    color_runs[which].fetch_add(1, std::memory_order_relaxed);
    if (float dt = FrameTime(); !(R<float>(Global(threshold)) > dt)) {
        ClassLock();
        Walk(At::ColorWalkClass, fn, reinterpret_cast<u64>(&dt));
        ClassUnlock();
    }
    return 1ull << 63;
}
} // namespace

u64 PS4_SYSV_ABI ColorPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return ColorWalk(At::ColorPrepareLimit, At::ColorPrepareStep, 0);
}

u64 PS4_SYSV_ABI ColorTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return ColorWalk(At::ColorTickLimit, At::ColorStep, 1);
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
        const u64 slot = a.data + sizeof(SamplerEntry) * k;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    if (a.data != 0) {
        FreeBlock(a.data);
    }
}
/// The water class walk's callback : a water body that is off (+ 0x30 == 0), asleep (+ 0x9c bit 0) or busy (+ 0xe0)
/// samples into a throwaway list when it has samples (+ 0xe4) and clears + 0x9d bit 0; otherwise it samples the frame's samplers. The
/// sampling is the body's vtable + 0x48 (body, list, frame time in xmm0).
u64 PS4_SYSV_ABI WaterBody(u64 w, u64 user) {
    const float dt = R<float>(ItemAt<float>(user, 2));
    const auto sample = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(w, offsetof(WaterBodyFunctions, sample)));
    if (R<u32>(w + offsetof(Binding::WaterBody, live)) != 0 && (R<u8>(w + offsetof(Binding::WaterBody, state_bits)) & 1) == 0 && R<u32>(w + offsetof(Binding::WaterBody, busy)) == 0) {
        sample(w, R<u64>(user), dt);
        return 1;
    }
    if (R<u32>(w + offsetof(Binding::WaterBody, has_samples)) != 0) {
        PairArray scratch;
        scratch.allocator = ThreadAllocatorIndex();
        sample(w, reinterpret_cast<u64>(&scratch), dt);
        ReleasePairs(scratch);
    }
    W<u8>(w + offsetof(Binding::WaterBody, sampling_bits), R<u8>(w + offsetof(Binding::WaterBody, sampling_bits)) & 0xfe);
    return 1;
}
} // namespace

u64 PS4_SYSV_ABI WaterSamplerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    water_runs.fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    if (R<float>(Global(At::Number1EMinus05_6)) > dt || R<u32>(R<u64>(Global(At::WaterSamplerClassRecord)) + offsetof(ClassRecord, live_objects)) == 0) {
        return 1ull << 63;
    }
    // the frame's water samplers (GatherWaterSamplers), those without a live target (+ 0x38 -> + 0x30) dropped from the last back
    PairArray samplers;
    samplers.allocator = ThreadAllocatorIndex();
    CallA(At::GatherWaterSamplers, reinterpret_cast<u64>(&samplers));
    if (samplers.count != 0) {
        for (s32 i = static_cast<s32>(samplers.count) - 1; i >= 0; --i) {
            const u64 target = R<u64>(R<u64>(samplers.data + sizeof(SamplerEntry) * static_cast<u32>(i)) + offsetof(WaterSampler, target));
            if (target != 0 && R<u32>(target + offsetof(ObjectComponent, live)) != 0) {
                continue;
            }
            const u32 last = samplers.count - 1;
            if (static_cast<u32>(i) < last) {
                const u64 at = samplers.data + sizeof(SamplerEntry) * static_cast<u32>(i), from = samplers.data + sizeof(SamplerEntry) * last;
                const u64 moved = R<u64>(from);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(at)).exchange(moved);
                if (moved != old) {
                    AddRef(moved);
                    Release(old);
                }
                W<u64>(at + offsetof(SamplerEntry, value), R<u64>(from + offsetof(SamplerEntry, value)));
            }
            const u64 tail = samplers.data + sizeof(SamplerEntry) * (samplers.count - 1);
            if (const u64 o = R<u64>(tail); o != 0) {
                W<u64>(tail, 0);
                Release(o);
            }
            samplers.count -= 1;
            water_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        water_samplers.fetch_add(samplers.count, std::memory_order_relaxed);
        // every water body (class WaterSamplerClassRecord) samples them, under the class lock
        struct alignas(8) {
            u64 list;
            float dt;
        } user{reinterpret_cast<u64>(&samplers), dt};
        ClassLock();
        CallA(At::Gather, R<u64>(Global(At::WaterSamplerClassRecord)), reinterpret_cast<u64>(&WaterBody), reinterpret_cast<u64>(&user));
        ClassUnlock();
        for (u32 k = 0; k < samplers.count; ++k) {
            const u64 slot = samplers.data + sizeof(SamplerEntry) * k;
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

namespace {
std::atomic<u64> elec_runs{0}, elec_links{0}, elec_nodes{0};
/// The electricity manager's recursive lock (+ 0x2a8 mutex, + 0x2b0 owner, + 0x2b8 depth); its methods take it too.
void ManagerLock(u64 m) {
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(m + offsetof(ElectricityManager, lock.holder)) != self) {
        CallA(At::MutexLock, m + offsetof(ElectricityManager, lock));
        W<u64>(m + offsetof(ElectricityManager, lock.holder), self);
    }
    W<s32>(m + offsetof(ElectricityManager, lock.depth), R<s32>(m + offsetof(ElectricityManager, lock.depth)) + 1);
}
void ManagerUnlock(u64 m) {
    W<s32>(m + offsetof(ElectricityManager, lock.depth), R<s32>(m + offsetof(ElectricityManager, lock.depth)) - 1);
    if (R<s32>(m + offsetof(ElectricityManager, lock.depth)) == 0) {
        W<u64>(m + offsetof(ElectricityManager, lock.holder), 0);
        CallA(At::MutexUnlock, m + offsetof(ElectricityManager, lock));
    }
}
/// The engine's life ratio: (end - left) / end, at most 1, negative as 0 (NaN as 1, as minss / cmpltss give it).
float Ratio(float end, float left) {
    const float x = (end - left) / end;
    const float clamped = x < 1.f ? x : 1.f;
    return x < 0.f ? 0.f : clamped;
}
/// The layer named "_effect" in the world (+ 0x40 list, count + 0x48, name + 0xc), under the world read lock; made and added when
/// missing.
u64 EffectLayer() {
    const u32 name = StaticName(At::EffectLayerName, At::EffectLayerNameReady, At::TextEffect, 7);
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    WorldReadLock(world);
    u64 layer = 0;
    for (u32 k = 0, n = R<u32>(world + offsetof(World, roots.count)); k < n; ++k) {
        const u64 l = R<u64>(R<u64>(world + offsetof(World, roots.data)) + 8ull * k);
        if (R<u32>(l + offsetof(WorldLayer, name)) == name) {
            layer = l;
            break;
        }
    }
    WorldReadUnlock(world);
    if (layer == 0) {
        StaticName(At::EffectLayerSecondName, At::EffectLayerSecondNameReady, At::TextEffect, 7);
        layer = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::NamedClass)), Global(At::EffectLayerSecondNameReady), u64{0});
        CallA(At::CameraSetUp, layer, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)), u64{0});
    }
    return layer;
}
/// One electric link: its two phases (+ 0x60 / + 0x64) advanced, its 20 sparks aged, then its chain of nodes
/// (+ 0x1208, count + 0x1210) laid from the start object (+ 0x11f0 -> + 0x28) towards the end one (+ 0x11f8 -> + 0x28, offset + 0x50)
/// every `spacing` (settings + 0xd8), each put in the effect layer and given its look; the nodes past the length taken out.
void StepLink(u64 e, float dt) {
    const u64 s = R<u64>(e + offsetof(ElectricLink, settings)); // the link's settings
    const float phase0 = dt * R<float>(s + offsetof(ElectricSettings, first_phase_speed)) + R<float>(e + offsetof(ElectricLink, phases[0]));
    W<float>(e + offsetof(ElectricLink, phases[0]), phase0);
    const float phase1 = dt * R<float>(s + offsetof(ElectricSettings, second_phase_speed)) + R<float>(e + offsetof(ElectricLink, phases[1]));
    W<float>(e + offsetof(ElectricLink, phases[1]), phase1);
    for (u64 k = 0; k != sizeof(ElectricLink::sparks); k += sizeof(LinkSpark)) {
        const u64 spark = e + offsetof(ElectricLink, sparks) + k;
        W<float>(spark + offsetof(LinkSpark, phases[0]), phase0);
        W<float>(spark + offsetof(LinkSpark, phases[1]), phase1);
        if (Ratio(R<float>(spark + offsetof(LinkSpark, time_left)), R<float>(spark + offsetof(LinkSpark, life_time))) > 0.f && R<u32>(spark + offsetof(LinkSpark, active)) != 0) {
            W<float>(spark + offsetof(LinkSpark, age), dt * R<float>(spark + offsetof(LinkSpark, age_speed)) + R<float>(spark + offsetof(LinkSpark, age)));
        }
    }
    const u64 from = R<u64>(R<u64>(e + offsetof(ElectricLink, start)) + offsetof(ObjectComponent, object)), to = R<u64>(R<u64>(e + offsetof(ElectricLink, end)) + offsetof(ObjectComponent, object));
    const float dx = (R<float>(e + offsetof(ElectricLink, end_offset[0])) + R<float>(to + offsetof(SceneNode, position[0]))) - R<float>(from + offsetof(SceneNode, position[0]));
    const float dy = (R<float>(e + offsetof(ElectricLink, end_offset[1])) + R<float>(to + offsetof(SceneNode, position[1]))) - R<float>(from + offsetof(SceneNode, position[1]));
    const float dz = (R<float>(to + offsetof(SceneNode, position[2])) + R<float>(e + offsetof(ElectricLink, end_offset[2]))) - R<float>(from + offsetof(SceneNode, position[2]));
    const float d2 = dz * dz + (dx * dx + dy * dy);
    // the length as the engine takes it: one Newton step on rsqrtss, 0 for a zero vector
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(d2)));
    const float length = d2 == R<float>(Global(At::Number0))
                             ? 0.f
                             : (r * r * d2 + R<float>(Global(At::NumberMinus3))) * (d2 * (r * R<float>(Global(At::NumberMinus0_5))));
    const u64 layer = EffectLayer();
    const float spacing = R<float>(s + offsetof(ElectricSettings, node_spacing));
    u32 used = static_cast<u32>(static_cast<s64>(length / spacing + R<float>(Global(At::Number1))));
    const u32 count = R<u32>(e + offsetof(ElectricLink, nodes.count));
    used = used < count ? used : count;
    for (u32 i = 0; i < used; ++i) {
        const u64 frac = R<u64>(e + offsetof(ElectricLink, node_lives.data)) + sizeof(NodeLife) * i;
        const float look = Ratio(R<float>(frac + offsetof(NodeLife, life_time)), R<float>(frac)) * R<float>(s + offsetof(ElectricSettings, intensity_range)) + R<float>(s + offsetof(ElectricSettings, intensity));
        const float t = static_cast<float>(i) * spacing;
        const float px = t * dx + R<float>(from + offsetof(SceneNode, position[0])), py = t * dy + R<float>(from + offsetof(SceneNode, position[1])), pz = t * dz + R<float>(from + offsetof(SceneNode, position[2]));
        const u32 pw = R<u32>(from + offsetof(SceneNode, position[3]));
        const u64 node = R<u64>(R<u64>(e + offsetof(ElectricLink, nodes.data)) + 8ull * i);
        if (Differs(px, R<float>(node + offsetof(LightNode, position[0]))) || Differs(py, R<float>(node + offsetof(LightNode, position[1]))) || Differs(pz, R<float>(node + offsetof(LightNode, position[2])))) {
            W<float>(node + offsetof(LightNode, position[0]), px);
            W<float>(node + offsetof(LightNode, position[1]), py);
            W<float>(node + offsetof(LightNode, position[2]), pz);
            W<u32>(node + offsetof(LightNode, position[3]), pw);
            W<u8>(node + offsetof(LightNode, dirty_bits), R<u8>(node + offsetof(LightNode, dirty_bits)) | 1);
        }
        CallA(At::LinkNodePosition, R<u64>(R<u64>(e + offsetof(ElectricLink, nodes.data)) + 8ull * i), layer, u64{0});
        W<u64>(R<u64>(R<u64>(e + offsetof(ElectricLink, nodes.data)) + 8ull * i) + offsetof(LightNode, colour), R<u64>(s + offsetof(ElectricSettings, colour[0])));
        W<float>(R<u64>(R<u64>(e + offsetof(ElectricLink, nodes.data)) + 8ull * i) + offsetof(LightNode, intensity), look);
        W<u32>(R<u64>(R<u64>(e + offsetof(ElectricLink, nodes.data)) + 8ull * i) + offsetof(LightNode, settings_word), R<u32>(s + offsetof(ElectricSettings, node_word)));
    }
    elec_nodes.fetch_add(used, std::memory_order_relaxed);
    for (s32 i = static_cast<s32>(R<u32>(e + offsetof(ElectricLink, nodes.count))) - 1; i >= static_cast<s32>(used); --i) {
        CallA(At::DetachEntity, R<u64>(R<u64>(e + offsetof(ElectricLink, nodes.data)) + 8ull * static_cast<u32>(i)));
    }
}
} // namespace

u64 PS4_SYSV_ABI ElectricityTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    elec_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, electricity));
    ManagerLock(m);
    // the pending list (+ 0x2f8, count + 0x300, capacity + 0x304, allocator + 0x308, lock + 0x30c): each entry handed to ElectricityPendingAdd,
    // then all released and the list shrunk to nothing
    const u64 pending = m + offsetof(ElectricityManager, pending);
    ArrayLock(pending);
    for (u32 i = 0; i < R<u32>(m + offsetof(ElectricityManager, pending.count)); ++i) {
        CallA(At::ElectricityPendingAdd, m, R<u64>(R<u64>(m + offsetof(ElectricityManager, pending.data)) + 8ull * i));
    }
    for (u32 i = 0; i < R<u32>(m + offsetof(ElectricityManager, pending.count)); ++i) {
        const u64 slot = R<u64>(m + offsetof(ElectricityManager, pending.data)) + 8ull * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    const u32 capacity = R<u32>(m + offsetof(ElectricityManager, pending.capacity));
    W<u32>(m + offsetof(ElectricityManager, pending.count), 0);
    if (capacity != 0) {
        W<u32>(m + offsetof(ElectricityManager, pending.capacity), 0);
        const u64 data = R<u64>(m + offsetof(ElectricityManager, pending.data));
        u64 fresh;
        if (data == 0) {
            const u64 a = AllocatorAt(R<u32>(m + offsetof(ElectricityManager, pending.allocator)));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, 0, 8, 1);
        } else {
            const u64 a = AllocatorOf(data);
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, 0, 8, 1);
        }
        W<u64>(m + offsetof(ElectricityManager, pending.data), fresh);
    }
    ArrayUnlock(pending);
    // the effects (+ 0x280, count + 0x288), from the last: those marked (+ 0x20) removed (ElectricityEffectRemove) and handed on (ElectricityPendingAdd); those
    // no longer alive (+ 0x30 == 0) removed afterwards
    std::vector<u64> dead;
    for (s32 i = static_cast<s32>(R<u32>(m + offsetof(ElectricityManager, effects.count))) - 1; i >= 0; --i) {
        const u64 fx = R<u64>(R<u64>(m + offsetof(ElectricityManager, effects.data)) + 8ull * static_cast<u32>(i));
        if (R<u32>(fx + offsetof(ElectricEffect, removal_wanted)) != 0) {
            CallA(At::ElectricityEffectRemove, m, fx);
            CallA(At::ElectricityPendingAdd, m, fx);
            W<u32>(fx + offsetof(ElectricEffect, removal_wanted), 0);
        } else if (R<u32>(fx + offsetof(ElectricEffect, live)) == 0) {
            dead.push_back(fx);
        }
    }
    for (const u64 fx : dead) {
        CallA(At::ElectricityEffectRemove, m, fx);
    }
    // the links (list + 0x298, node { link, next }) stepped while time runs
    if (const float dt = FrameTime(); !(R<float>(Global(At::Number1EMinus05_2)) > dt)) {
        for (u64 n = R<u64>(m + offsetof(ElectricityManager, first_link)); n != 0; n = R<u64>(n + offsetof(ListNode, next))) {
            if (const u64 e = R<u64>(n); e != 0) {
                StepLink(e, dt);
                elec_links.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    ManagerUnlock(m);
    return 1ull << 63;
}

namespace {
std::atomic<u64> light_runs{0}, light_lights{0}, light_restarts{0};
/// The engine's 1D value noise: integer hash of the 16-bit lattice point, smoothed with its neighbours, then interpolated linearly.
float Hash16(u32 k) {
    k &= 0xffff;
    const u32 u = (k << 13) ^ k;
    return static_cast<float>(static_cast<s32>(((u * u * 0x3d21u + 0xc09cdu) * u + 0x5208dd0du) & 0x7fffffffu));
}
float Noise(float x) {
    const float k1 = R<float>(Global(At::NumberMinus4_65661EMinus10)), one = R<float>(Global(At::Number1_4)), k2 = R<float>(Global(At::NumberMinus2_32831EMinus10));
    const s32 i = static_cast<s32>(x);
    const float frac = x - static_cast<float>(i);
    const u32 n = static_cast<u32>(i);
    const float hm = Hash16(n + 0xffff), h0 = Hash16(n), h1 = Hash16(n + 1), h2 = Hash16(n + 2);
    const float s0 = (h1 + hm) * k2 + (h0 * k1 + one);
    const float s1 = (h1 * k1 + one) + (h2 + h0) * k2;
    return (s1 - s0) * frac + s0;
}
u8 Channel(float v) {
    return static_cast<u8>(static_cast<s32>(v));
}
/// One flickering light (its node + 0x28; flags + 0x70: bit 0 off, bit 3 colour, bit 1 intensity, bit 2 position jitter). Its noise
/// phase (+ 0x48) restarts at a random point when it was off or its node moved, then runs at |speed| (+ 0x74), wrapping at 65536.
void StepLight(u64 l, float dt) {
    const u64 node = R<u64>(l + offsetof(FlickerLight, node));
    if (node == 0 || (R<u32>(l + offsetof(FlickerLight, flags)) & 1) != 0) {
        W<u32>(l + offsetof(FlickerLight, phase), 0xbf800000u); // -1: restart when it comes back
        return;
    }
    float phase = R<float>(l + offsetof(FlickerLight, phase));
    u32 flags = R<u32>(l + offsetof(FlickerLight, flags));
    if (0.f > phase || Differs(R<float>(l + offsetof(FlickerLight, position[0])), R<float>(node + offsetof(LightNode, position[0]))) || Differs(R<float>(l + offsetof(FlickerLight, position[1])), R<float>(node + offsetof(LightNode, position[1]))) ||
        Differs(R<float>(l + offsetof(FlickerLight, position[2])), R<float>(node + offsetof(LightNode, position[2])))) {
        std::memcpy(reinterpret_cast<void*>(l + offsetof(FlickerLight, base_position)), reinterpret_cast<const void*>(node + offsetof(LightNode, position)), 16);
        phase = static_cast<float>(static_cast<u32>(CallA(At::LibRandom)) & 0xffff); // the guest's rand()
        W<float>(l + offsetof(FlickerLight, phase), phase);
        flags = R<u32>(l + offsetof(FlickerLight, flags));
        light_restarts.fetch_add(1, std::memory_order_relaxed);
    }
    phase = std::fabs(R<float>(l + offsetof(FlickerLight, speed))) * dt + phase;
    if (R<float>(Global(At::Number65536)) < phase) {
        phase = phase + R<float>(Global(At::NumberMinus65536));
    }
    W<float>(l + offsetof(FlickerLight, phase), phase);
    if ((flags & 8) != 0) {
        const u8 b = Channel(Noise(phase + R<float>(Global(At::Number2))) * R<float>(l + offsetof(FlickerLight, colour_ranges[0])) + static_cast<float>(R<u8>(l + offsetof(FlickerLight, colour[2]))));
        const u8 g = Channel(Noise(phase + R<float>(Global(At::Number8))) * R<float>(l + offsetof(FlickerLight, colour_ranges[1])) + static_cast<float>(R<u8>(l + offsetof(FlickerLight, colour[1]))));
        const u8 r = Channel(Noise(phase + R<float>(Global(At::Number9))) * R<float>(l + offsetof(FlickerLight, colour_ranges[2])) + static_cast<float>(R<u8>(l + offsetof(FlickerLight, colour[0]))));
        const float level = Noise(R<float>(l + offsetof(FlickerLight, phase))) * R<float>(l + offsetof(FlickerLight, colour_intensity_range)) + R<float>(l + offsetof(FlickerLight, colour_intensity));
        W<u8>(node + offsetof(LightNode, colour[0]), r);
        W<u8>(node + offsetof(LightNode, colour[1]), g);
        W<u8>(node + offsetof(LightNode, colour[2]), b);
        W<float>(node + offsetof(LightNode, intensity), level);
    } else if ((flags & 2) != 0) {
        W<float>(node + offsetof(LightNode, intensity), Noise(phase) * R<float>(l + offsetof(FlickerLight, intensity_range)) + R<float>(l + offsetof(FlickerLight, intensity)));
    }
    if ((R<u8>(l + offsetof(FlickerLight, flags)) & 4) != 0) {
        const float step = R<float>(l + offsetof(FlickerLight, position_step)), at = R<float>(l + offsetof(FlickerLight, phase));
        const float x = Noise(at + step) * R<float>(l + offsetof(FlickerLight, position_range[0])) + R<float>(l + offsetof(FlickerLight, base_position[0]));
        const float y = Noise(at + (step + step)) * R<float>(l + offsetof(FlickerLight, position_range[1])) + R<float>(l + offsetof(FlickerLight, base_position[1]));
        const float z = Noise(at + step * R<float>(Global(At::Number3))) * R<float>(l + offsetof(FlickerLight, position_range[2])) + R<float>(l + offsetof(FlickerLight, base_position[2]));
        W<float>(l + offsetof(FlickerLight, position[0]), x);
        W<float>(l + offsetof(FlickerLight, position[1]), y);
        W<float>(l + offsetof(FlickerLight, position[2]), z);
        W<u32>(l + offsetof(FlickerLight, position[3]), R<u32>(l + offsetof(FlickerLight, base_position[3])));
        if (Differs(x, R<float>(node + offsetof(LightNode, position[0]))) || Differs(y, R<float>(node + offsetof(LightNode, position[1]))) || Differs(z, R<float>(node + offsetof(LightNode, position[2])))) {
            std::memcpy(reinterpret_cast<void*>(node + offsetof(LightNode, position)), reinterpret_cast<const void*>(l + offsetof(FlickerLight, position)), 16);
            W<u8>(node + offsetof(LightNode, dirty_bits), R<u8>(node + offsetof(LightNode, dirty_bits)) | 1);
        }
    }
}
} // namespace

u64 PS4_SYSV_ABI DynamicLightTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    light_runs.fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    if (R<float>(Global(At::Number1EMinus05_4)) > dt) {
        return 1ull << 63;
    }
    // the light manager's managed lists (new + 0x10 under + 0x44, dropped + 0x18, live + 0x20, link + 0x38, live array + 0x28) settled
    // under the array's lock; + 0x40 keeps the live count
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, flicker_lights));
    ArrayLock(m + offsetof(FlickerLightManager, lights));
    Settle(m, ListSet{offsetof(FlickerLightManager, fresh_lights), offsetof(FlickerLightManager, dropped_lights), offsetof(FlickerLightManager, live_lights), offsetof(FlickerLightManager, lights), offsetof(FlickerLightManager, fresh_lock), offsetof(FlickerLight, link)}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(m + offsetof(FlickerLightManager, light_count), R<u32>(m + offsetof(FlickerLightManager, lights.count)));
    ArrayUnlock(m + offsetof(FlickerLightManager, lights));
    const u32 count = R<u32>(m + offsetof(FlickerLightManager, lights.count));
    for (u32 i = 0; i < count; ++i) {
        StepLight(R<u64>(R<u64>(m + offsetof(FlickerLightManager, lights.data)) + 8ull * i), dt);
    }
    light_lights.fetch_add(count, std::memory_order_relaxed);
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "effects_dynamic_light") {
        return reinterpret_cast<u64>(&DynamicLightTick);
    }
    if (n == "effects_electricity") {
        return reinterpret_cast<u64>(&ElectricityTick);
    }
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
                          {"color", {color_runs[0].load(), color_runs[1].load()}},
                          {"electricity", {{"runs", elec_runs.load()}, {"links", elec_links.load()}, {"nodes", elec_nodes.load()}}},
                          {"light", {{"runs", light_runs.load()}, {"lights", light_lights.load()}, {"restarts", light_restarts.load()}}}};
    return out;
}

} // namespace Core::NativeEffects
