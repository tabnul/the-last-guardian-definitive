// SPDX-License-Identifier: GPL-2.0-or-later
// The per-frame sound task "soundtask" done by our code. Written from the engine's code read in
// the program (assembly and decompile read side by side; no decompiler output copied).

#include "arico/binding/game_addresses.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/ai.h"
#include "arico/binding/allocator.h"
#include "arico/binding/animation.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/events.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_object.h"
#include "arico/binding/game_state.h"
#include "arico/binding/physics_body.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/play_state.h"
#include "arico/binding/ray_probe.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/skeleton.h"
#include "arico/binding/sound_manager.h"
#include "arico/binding/sound_objects.h"
#include "arico/binding/sound_task.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/view_environment.h"
#include "arico/binding/world.h"
#include "platform/native_intrin.h"

#include <xmmintrin.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <thread>
#include <cstring>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/game_image.h"
#include "arico/systems/native_sound.h"

namespace Core::NativeSound {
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

std::atomic<u64> task_runs{0}, task_emitters{0}, task_events{0}, last_task{0}, sub_runs{0}, sub_rays{0}, sub_impacts{0};

const char* NameText(u32 id) {
    return reinterpret_cast<const char*>(R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id));
}

/// A counted engine object's reference dropped (the last one destroys it, vtable + 0x10, on a thread that may; else the deferred delete).
void Release(u64 object) {
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        CallA(At::DeferredDelete, object);
    }
}
void AddRef(u64 object) {
    if (object != 0 && R<u32>(object + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references))).fetch_add(1);
    }
}
/// A counted slot swapped to `value` atomically; the old object released.
void SetCounted(u64 slot, u64 value) {
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(value);
    if (old != value) {
        AddRef(value);
        Release(old);
    }
}
void NameUnref(u32 id) {
    if (id != 0 && std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_sub(1) == 1) {
        CallA(At::NameFree, u64{id});
    }
}
u32 Intern(const char* text, u32 length, u32 counted) {
    const u64 hash = CallA(At::NameHash, reinterpret_cast<u64>(text));
    return static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{length}, u64{counted}));
}
/// An engine array (data + 0, count + 8, capacity + 0xc, allocator index + 0x10, lock + 0x14).
struct Array {
    u64 data;
    u32 count;
    u32 capacity;
    u32 allocator;
    u32 lock;
};
u32 ThreadAllocatorIndex() {
    const u64 a = R<u64>(ThreadAllocatorPlace());
    return a != 0 ? R<u32>(a + offsetof(HeapAllocator, table_index)) : 0;
}
/// New memory for an array of `bytes`: the owner of the old block (header kind 10, index in its upper half; none = the engine faults the same
/// way) reallocates, else the array's allocator allocates. `flag` is the 5th / 4th argument both pass.
u64 ArrayMemory(u64 array_at, u64 bytes) {
    const u64 old = R<u64>(array_at);
    if (old == 0) {
        const u64 a = AllocatorAt(R<u32>(array_at + offsetof(GameArray, allocator)));
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, 8, 1);
    }
    const u64 a = AllocatorOf(old);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, old, bytes, 8, 1);
}
/// The array's count to 0 and its memory dropped to nothing (the engine's "clear and shrink").
void ArrayClearShrink(u64 array_at) {
    W<u32>(array_at + offsetof(GameArray, count), 0);
    if (R<u32>(array_at + offsetof(GameArray, capacity)) != 0) {
        W<u32>(array_at + offsetof(GameArray, capacity), 0);
        W<u64>(array_at, ArrayMemory(array_at, 0));
    }
}
/// Room for one more element of `size` bytes; returns the new element's address. Growth: count + min(count / 2 + 1, `step_cap`), at most
/// 0x1fffffff.
u64 ArrayPushSlot(u64 array_at, u32 size, u32 step_cap) {
    const u32 index = R<u32>(array_at + offsetof(GameArray, count));
    const u32 count = index + 1;
    W<u32>(array_at + offsetof(GameArray, count), count);
    if (count > R<u32>(array_at + offsetof(GameArray, capacity))) {
        u32 step = (count >> 1) + 1;
        step = step < step_cap ? step : step_cap;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(array_at + offsetof(GameArray, capacity), capacity);
        W<u64>(array_at, ArrayMemory(array_at, u64{capacity} * size));
    }
    return R<u64>(array_at) + u64{index} * size;
}
/// The engine's spin lock on an array (+ 0x14): 0 -> 1, else 100 us waits.
void ArrayLock(u64 array_at) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(array_at + offsetof(GameArray, lock)));
    for (u32 tries = 0;; ++tries) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        // the engine waits 100 us on a PS4 timer; a Windows sleep of 100 us lasts ~1 ms (cost ~10 fps in A17d's Modifier): pause, then yield
        if (tries < 64) {
            _mm_pause();
        } else {
            std::this_thread::yield();
        }
    }
}
void ArrayUnlock(u64 array_at) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(array_at + offsetof(GameArray, lock))).compare_exchange_strong(held, 0);
}
/// An object of class `global` (its class chain + 0x18) behind a name, if it is a finished resource (+ 0x16 bit 2) or this is a loading thread.
u64 NamedObjectOf(u32 name, u64 class_global) {
    const u64 wanted = R<u64>(Global(class_global));
    if (wanted == 0) {
        return 0;
    }
    const u64 object = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * name + offsetof(NameEntry, object));
    if (object == 0 || ((R<u16>(object + offsetof(SceneNode, state_bits)) & 4) == 0 && !ThreadLoads())) {
        return 0;
    }
    for (u64 c = R<u64>(object + offsetof(SceneNode, class_record)); c != 0; c = R<u64>(c)) {
        if (c == wanted) {
            return object;
        }
    }
    return 0;
}

// ---- part 1: the listener and the emitters near it ----

void ListenerAndNearby(u64 listener) {
    const u64 cfg = R<u64>(Global(At::Game));
    W<u32>(listener + offsetof(SoundListener, time_scales[0]), R<u32>(cfg + offsetof(GameState, time_scales[0])));
    W<u32>(listener + offsetof(SoundListener, time_scales[1]), R<u32>(cfg + offsetof(GameState, time_scales[1])));
    for (u32 k = 0; k < 4; ++k) {
        W<u32>(listener + offsetof(SoundListener, modes[0]) + 4 * k, R<u32>(R<u64>(cfg + offsetof(GameState, hud)) + offsetof(Hud, modes[0]) + 4 * k));
    }
    const u64 scratch = R<u64>(Global(At::SoundTaskObject)) + offsetof(Binding::SoundTask, nearby); // {object, gain, loudness} records
    const u64 camera = R<u64>(listener + offsetof(SoundListener, camera));
    if (camera == 0) {
        ArrayClearShrink(scratch);
        return;
    }
    // the world query (VisitAll with the gather callback GatherNearSoundObject) fills the objects near the camera and their weights
    alignas(16) Array objects{0, 0, 0, ThreadAllocatorIndex(), 0};
    alignas(16) Array weights{0, 0, 0, ThreadAllocatorIndex(), 0};
    struct Query {
        u64 position[2];
        u64 objects;
        u64 weights;
        u32 count;
        u32 pad;
    };
    alignas(16) Query q{{R<u64>(camera + offsetof(SceneNode, position[0])), R<u64>(camera + offsetof(SceneNode, position[2]))}, reinterpret_cast<u64>(&objects), reinterpret_cast<u64>(&weights), 0, 0};
    CallA(At::VisitAll, R<u64>(Global(At::SoundSourceClassRecord)), Global(At::GatherNearSoundObject), reinterpret_cast<u64>(&q));
    const u32 n = q.count;
    ArrayClearShrink(scratch);
    for (u32 i = 0; i < n; ++i) {
        const u64 o = R<u64>(objects.data + 8ull * i);
        if ((R<u8>(o + offsetof(HeardObject, state_bits)) & 2) == 0) {
            continue;
        }
        const float level = reinterpret_cast<float(PS4_SYSV_ABI*)(u64)>(Vcall(o, offsetof(HeardObjectFunctions, loudness)))(o);
        const float gain = level * R<float>(weights.data + 4ull * i);
        const float loudness = R<float>(o + offsetof(HeardObject, volume_factors[1])) * R<float>(o + offsetof(HeardObject, volume_factors[0])) * R<float>(o + offsetof(HeardObject, volume_factors[2]));
        const u64 at = ArrayPushSlot(scratch, sizeof(NearbySound), 0x40000);
        W<u64>(at, o);
        W<float>(at + offsetof(NearbySound, gain), gain);
        W<float>(at + offsetof(NearbySound, loudness), loudness);
        task_emitters.fetch_add(1, std::memory_order_relaxed);
    }
    // loudest first (the engine's exchange sort)
    for (u32 i = 0; R<u32>(scratch + offsetof(GameArray, count)) >= 2 && i + 1 < R<u32>(scratch + offsetof(GameArray, count)); ++i) {
        for (u32 j = i + 1; j < R<u32>(scratch + offsetof(GameArray, count)); ++j) {
            const u64 a = R<u64>(scratch) + sizeof(NearbySound) * i, b = R<u64>(scratch) + sizeof(NearbySound) * j;
            if (R<float>(a + offsetof(NearbySound, loudness)) < R<float>(b + offsetof(NearbySound, loudness))) {
                alignas(16) u8 t[16];
                std::memcpy(t, reinterpret_cast<void*>(a), 16);
                std::memcpy(reinterpret_cast<void*>(a), reinterpret_cast<void*>(b), 16);
                std::memcpy(reinterpret_cast<void*>(b), t, 16);
            }
        }
    }
    FreeBlock(weights.data);
    for (u32 i = 0; i < objects.count; ++i) {
        const u64 at = objects.data + 8ull * i;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    FreeBlock(objects.data);
}

// ---- part 2: the emitter slots (task + 0x340 active, + 0x358 to add, + 0x370 to remove; 0x80 slots of 0xb0 bytes from + 0x390) ----

void EmitterSlots(u64 task, u64 listener) {
    const u64 active = task + offsetof(Binding::SoundTask, emitters), adds = task + offsetof(Binding::SoundTask, emitters_to_add), removes = task + offsetof(Binding::SoundTask, emitters_to_remove);
    ArrayLock(active);
    ArrayLock(adds);
    ArrayLock(removes);
    for (u32 i = 0; i < R<u32>(active + offsetof(GameArray, count)); ++i) {
        const u64 slot = task + sizeof(RayProbe) * i;
        const float f = R<float>(slot + offsetof(Binding::SoundTask, emitter_probes[0].hit_fraction));
        const u64 ref = slot + offsetof(Binding::SoundTask, emitter_probes[0].result);
        const u64 emitter = R<u64>(R<u64>(active) + 8ull * i);
        u32 flags = R<u32>(emitter + offsetof(SoundEmitter, path_flags));
        if (0.0f > f || f > R<float>(Global(At::Number1_19)) || R<u64>(ref) == 0 || R<u32>(R<u64>(ref) + offsetof(ObjectComponent, live)) == 0) {
            flags |= 4;
        } else {
            flags &= ~4u;
        }
        W<u32>(emitter + offsetof(SoundEmitter, path_flags), flags);
        W<float>(slot + offsetof(Binding::SoundTask, emitter_probes[0].hit_fraction), -1.0f);
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(ref)).exchange(0);
        Release(old);
        W<u64>(slot + offsetof(Binding::SoundTask, emitter_probes[0].hit_words[0]), 0);
        W<u32>(slot + offsetof(Binding::SoundTask, emitter_probes[0].hit_triangle), 0xffffffffu);
        W<u64>(slot + offsetof(Binding::SoundTask, emitter_probes[0].asker), 0);
        if (i + 1 == 0x80) {
            break;
        }
    }
    for (u32 r = 0; r < R<u32>(removes + offsetof(GameArray, count)); ++r) {
        const u64 gone = R<u64>(R<u64>(removes) + 8ull * r);
        const u32 count = R<u32>(active + offsetof(GameArray, count));
        for (u32 i = 0; i < count; ++i) {
            if (R<u64>(R<u64>(active) + 8ull * i) != gone) {
                continue;
            }
            if (gone != 0) {
                W<u64>(R<u64>(active) + 8ull * i, 0);
                Release(gone);
            }
            std::memmove(reinterpret_cast<void*>(R<u64>(active) + 8ull * i), reinterpret_cast<void*>(R<u64>(active) + 8ull * i + 8),
                         8ull * (R<u32>(active + offsetof(GameArray, count)) - i - 1));
            W<u32>(active + offsetof(GameArray, count), R<u32>(active + offsetof(GameArray, count)) - 1);
            break;
        }
    }
    for (u32 a = 0; a < R<u32>(adds + offsetof(GameArray, count)); ++a) {
        const u64 emitter = R<u64>(R<u64>(adds) + 8ull * a);
        const u64 at = ArrayPushSlot(active, 8, 0x80000);
        W<u64>(at, emitter);
        AddRef(emitter);
    }
    for (u32 r = 0; r < R<u32>(removes + offsetof(GameArray, count)); ++r) {
        const u64 at = R<u64>(removes) + 8ull * r;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    W<u32>(removes + offsetof(GameArray, count), 0);
    for (u32 a = 0; a < R<u32>(adds + offsetof(GameArray, count)); ++a) {
        const u64 at = R<u64>(adds) + 8ull * a;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    W<u32>(adds + offsetof(GameArray, count), 0);
    // each active emitter's slot gets its position and the listener camera's (16 bytes each, + 0x120)
    const u32 count = R<u32>(active + offsetof(GameArray, count));
    const u64 camera_pos = R<u64>(listener + offsetof(SoundListener, camera)) + offsetof(SceneNode, position);
    for (u32 i = 0; i < count && i < 0x80; ++i) {
        const u64 slot = task + offsetof(Binding::SoundTask, emitter_probes) + sizeof(RayProbe) * i;
        std::memcpy(reinterpret_cast<void*>(slot), reinterpret_cast<void*>(R<u64>(R<u64>(active) + 8ull * i) + offsetof(SoundEmitter, position)), 16);
        std::memcpy(reinterpret_cast<void*>(slot + offsetof(RayProbe, end)), reinterpret_cast<void*>(camera_pos), 16);
    }
    // a job for the occlusion rays (13, 0x30 bytes: vtable DebugRecordFunctions, the slots, their count, the ray settings ListenerSettingsDefault) on the app's job list
    const u64 jobs = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(jobs + offsetof(PhysicsManager, command_lock.holder)) != self) {
        CallA(At::MutexLock, jobs + offsetof(PhysicsManager, command_lock));
        W<u64>(jobs + offsetof(PhysicsManager, command_lock.holder), self);
    }
    W<s32>(jobs + offsetof(PhysicsManager, command_lock.depth), R<s32>(jobs + offsetof(PhysicsManager, command_lock.depth)) + 1);
    const u32 used = R<u32>(jobs + offsetof(PhysicsManager, command_bytes));
    if (used + u32{sizeof(RayProbeCommand)} < R<u32>(jobs + offsetof(PhysicsManager, command_capacity))) {
        const u64 job = R<u64>(jobs + offsetof(PhysicsManager, command_data)) + used;
        W<u64>(job, Global(At::DebugRecordFunctions));
        W<u64>(job + offsetof(RayProbeCommand, kind), 0x300000000dull);
        W<u64>(job + offsetof(RayProbeCommand, probes), task + offsetof(Binding::SoundTask, emitter_probes));
        W<u32>(job + offsetof(RayProbeCommand, count), count < 0x80 ? count : 0x80);
        std::memcpy(reinterpret_cast<void*>(job + offsetof(RayProbeCommand, settings)), reinterpret_cast<void*>(Global(At::ListenerSettingsDefault)), 16);
        W<u32>(jobs + offsetof(PhysicsManager, command_bytes), used + u32{sizeof(RayProbeCommand)});
    }
    W<s32>(jobs + offsetof(PhysicsManager, command_lock.depth), R<s32>(jobs + offsetof(PhysicsManager, command_lock.depth)) - 1);
    if (R<s32>(jobs + offsetof(PhysicsManager, command_lock.depth)) == 0) {
        W<u64>(jobs + offsetof(PhysicsManager, command_lock.holder), 0);
        CallA(At::MutexUnlock, jobs + offsetof(PhysicsManager, command_lock));
    }
    ArrayUnlock(removes);
    ArrayUnlock(adds);
    ArrayUnlock(active);
}

// ---- part 3: Trico's tail (the "Condor" object's bones jt_Tail_12 / 16 / 20 / End) ----

const char* const kTailBones[4] = {"jt_Tail_12", "jt_Tail_16", "jt_Tail_20", "jt_Tail_End"};

/// A bone of `object` by name (the world's read lock held around it): skeleton objects (class AnimEntityClass) look in their skeleton (AnimOf:
/// linear list + 0x238 / + 0x240, or the 64-bucket hash + 0x260 when + 0x478 is set), others in their part list (+ 0x40 / + 0x48, name at
/// + 0x210). Not found: the object itself.
u64 FindBone(u64 object, const char* name) {
    const u32 id = Intern(name, static_cast<u32>(std::strlen(name)), 1);
    if (id == 0) {
        return object;
    }
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (CallA(At::ThreadSelf) != R<u64>(world + offsetof(World, writer_thread))) {
        CallA(At::ReaderLock, world + offsetof(World, readers));
    }
    u64 found = object;
    if (R<u64>(object + offsetof(SceneNode, class_record)) == R<u64>(Global(At::AnimEntityClass))) {
        if (const u64 skeleton = CallA(At::AnimOf, object); skeleton != 0) {
            s32 index = -1;
            if (R<u32>(skeleton + offsetof(Skeleton, has_buckets)) == 0) {
                for (u32 i = 0; i < R<u32>(skeleton + offsetof(Skeleton, bones.count)); ++i) {
                    if (R<u32>(R<u64>(R<u64>(skeleton + offsetof(Skeleton, bones.data)) + 8ull * i) + offsetof(SceneNode, part_name)) == id) {
                        index = static_cast<s16>(i);
                        break;
                    }
                }
            } else {
                for (u64 node = R<u64>(skeleton + offsetof(Skeleton, name_buckets[0]) + 8ull * (id & 0x3f)); node != 0; node = R<u64>(node + offsetof(BoneName, next))) {
                    if (R<u32>(node) == id && R<u32>(node + offsetof(BoneName, second_name)) == id) {
                        index = static_cast<s16>(R<u16>(node + offsetof(BoneName, bone)));
                        break;
                    }
                }
            }
            if (index >= 0) {
                found = R<u64>(R<u64>(skeleton + offsetof(Skeleton, bones.data)) + 8ull * index);
            }
        }
    } else {
        for (u32 i = 0; i < R<u32>(object + offsetof(SceneNode, children.count)); ++i) {
            const u64 part = R<u64>(R<u64>(object + offsetof(SceneNode, children.data)) + 8ull * i);
            if (R<u32>(part + offsetof(SceneNode, part_name)) == id) {
                found = part;
                break;
            }
        }
    }
    if (CallA(At::ThreadSelf) != R<u64>(world + offsetof(World, writer_thread))) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(World, readers))).fetch_sub(1);
    }
    NameUnref(id);
    return found;
}

/// The engine's square root by reciprocal estimate (rsqrtss and one Newton step, 0 for 0).
float EngineSqrt(float x) {
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
    const float y = (r * r * x + R<float>(Global(At::NumberMinus3_17))) * (r * R<float>(Global(At::NumberMinus0_5_17)) * x);
    return x == 0.0f ? 0.0f : y;
}

/// Queue a 13 job (occlusion rays) on the app's job list: `slots`, and either (count, 16 setting bytes) or (16 setting bytes, 0).
void PushRayJob(u64 slots, bool with_count, u32 count, u64 settings) {
    const u64 jobs = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(jobs + offsetof(PhysicsManager, command_lock.holder)) != self) {
        CallA(At::MutexLock, jobs + offsetof(PhysicsManager, command_lock));
        W<u64>(jobs + offsetof(PhysicsManager, command_lock.holder), self);
    }
    W<s32>(jobs + offsetof(PhysicsManager, command_lock.depth), R<s32>(jobs + offsetof(PhysicsManager, command_lock.depth)) + 1);
    const u32 used = R<u32>(jobs + offsetof(PhysicsManager, command_bytes));
    if (used + u32{sizeof(RayProbeCommand)} < R<u32>(jobs + offsetof(PhysicsManager, command_capacity))) {
        const u64 job = R<u64>(jobs + offsetof(PhysicsManager, command_data)) + used;
        W<u64>(job + offsetof(RayProbeCommand, kind), 0x300000000dull);
        W<u64>(job, Global(At::DebugRecordFunctions));
        W<u64>(job + offsetof(RayProbeCommand, probes), slots);
        if (with_count) {
            W<u32>(job + offsetof(RayProbeCommand, count), count);
            std::memcpy(reinterpret_cast<void*>(job + offsetof(RayProbeCommand, settings)), reinterpret_cast<void*>(Global(settings)), 16);
        } else {
            std::memcpy(reinterpret_cast<void*>(job + offsetof(RayProbeCommand, count)), reinterpret_cast<void*>(Global(settings)), 16);
            W<u32>(job + offsetof(RayProbeCommand, settings[3]), 0);
        }
        W<u32>(jobs + offsetof(PhysicsManager, command_bytes), used + u32{sizeof(RayProbeCommand)});
    }
    W<s32>(jobs + offsetof(PhysicsManager, command_lock.depth), R<s32>(jobs + offsetof(PhysicsManager, command_lock.depth)) - 1);
    if (R<s32>(jobs + offsetof(PhysicsManager, command_lock.depth)) == 0) {
        W<u64>(jobs + offsetof(PhysicsManager, command_lock.holder), 0);
        CallA(At::MutexUnlock, jobs + offsetof(PhysicsManager, command_lock));
    }
}

/// The tail: last frame's ray results for the 4 tail slots (task + 0x5c50 + 0xb0 * i, valid in [0, 1] with a live ray) give Trico's sound
/// record (the object named by TricoSoundRecordName of class SoundRecordClass) the mean distance from the bones and the hit count, passed on to the sound
/// system (app + 0x100, vtable + 0xa0, + 0xb0); then this frame's tail bone positions and the rays from them are queued.
void Tail(u64 task, u64 condor) {
    const u64 record = NamedObjectOf(R<u32>(Global(At::TricoSoundRecordName)), At::SoundRecordClass);
    if (record != 0) {
        float sum = 0.0f, hits = 0.0f;
        for (u32 i = 0; i < 4; ++i) {
            const u64 slot = task + sizeof(RayProbe) * i;
            const float f = R<float>(slot + offsetof(Binding::SoundTask, tail_probes[0].hit_fraction));
            const u64 ref = slot + offsetof(Binding::SoundTask, tail_probes[0].result);
            if (!(0.0f > f) && !(f > R<float>(Global(At::Number1_19))) && R<u64>(ref) != 0 && R<u32>(R<u64>(ref) + offsetof(ObjectComponent, live)) != 0) {
                const u64 bone = FindBone(condor, kTailBones[i]);
                const u64 at = task + offsetof(Binding::SoundTask, tail_positions) + sizeof(Float4) * i;
                const float dx = R<float>(at) - R<float>(bone + offsetof(SceneNode, position[0]));
                const float dy = R<float>(at + offsetof(Float4, y)) - R<float>(bone + offsetof(SceneNode, position[1]));
                const float dz = R<float>(at + offsetof(Float4, z)) - R<float>(bone + offsetof(SceneNode, position[2]));
                sum = EngineSqrt(dx * dx + dy * dy + dz * dz) + sum;
                hits = hits + R<float>(Global(At::Number1_19));
            }
            W<float>(slot + offsetof(Binding::SoundTask, tail_probes[0].hit_fraction), -1.0f);
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(ref)).exchange(0));
            W<u64>(slot + offsetof(Binding::SoundTask, tail_probes[0].hit_words[0]), 0);
            W<u32>(slot + offsetof(Binding::SoundTask, tail_probes[0].hit_triangle), 0xffffffffu);
            W<u64>(slot + offsetof(Binding::SoundTask, tail_probes[0].asker), 0);
        }
        float mean = 0.0f;
        if (hits > 0.0f) {
            mean = sum / hits;
        }
        W<u32>(record + offsetof(SoundState, tail_hits), static_cast<u32>(static_cast<s64>(hits)));
        W<float>(record + offsetof(SoundState, tail_distance), mean);
        const u64 sound = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, sound_manager));
        // Slot 0xa0 takes the hit count (an int in esi, stored as a float), as the game passes it.
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(sound, offsetof(SoundManagerFunctions, set_tail_hits)))(sound, static_cast<u64>(static_cast<s64>(hits)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(sound, offsetof(SoundManagerFunctions, set_tail_distance)))(sound, mean);
    }
    for (u32 i = 0; i < 4; ++i) {
        const u64 bone = FindBone(condor, kTailBones[i]);
        const u64 at = task + offsetof(Binding::SoundTask, tail_positions) + sizeof(Float4) * i, slot = task + offsetof(Binding::SoundTask, tail_probes) + sizeof(RayProbe) * i;
        std::memcpy(reinterpret_cast<void*>(at), reinterpret_cast<void*>(bone + offsetof(SceneNode, position)), 16);
        std::memcpy(reinterpret_cast<void*>(slot), reinterpret_cast<void*>(bone + offsetof(SceneNode, position)), 16);
        W<u32>(slot + offsetof(RayProbe, end[0]), R<u32>(at));
        W<float>(slot + offsetof(RayProbe, end[1]), R<float>(Global(At::NumberMinus0_4)) + R<float>(at + offsetof(Float4, y)));
        W<u64>(slot + offsetof(RayProbe, end[2]), R<u64>(at + offsetof(Float4, z)));
    }
    PushRayJob(task + offsetof(Binding::SoundTask, tail_probes), false, 0, At::TailProbeRecord);
}

// ---- part 4: Trico's wetness (the sound record's 9 channels) and the "leave the water" events ----

float MaxSS(float a, float b) {
    return a > b ? a : b; // maxss: the second operand on equal or unordered
}
/// A sound event (0x18 bytes, vtable ConditionEventFunctions, counted names + 0xc / + 0x10 / + 0x14) sent to the event system (app + 0xd0, SendEvent);
/// made with the first allocator as the thread's; an event nobody kept is deleted (vtable + 8).
void SendEvent(u32 a, u32 b, u32 c) {
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
    const u64 first = R<u64>(Global(At::Allocators));
    if (saved == 0) {
        saved = first;
        W<u64>(ThreadAllocatorPlace(tcb), first);
    }
    W<u64>(ThreadAllocatorPlace(tcb), first);
    const u64 event = CallA(At::OperatorNew, u64{sizeof(GameMessage)});
    W<u32>(event + offsetof(GameMessage, references), 0);
    W<u64>(event, Global(At::ConditionEventFunctions));
    const u32 names[3] = {a, b, c};
    for (u32 k = 0; k < 3; ++k) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * names[k] + offsetof(NameEntry, references))).fetch_add(1);
        W<u32>(event + offsetof(GameMessage, name) + 4 * k, names[k]);
    }
    CallA(At::SendEvent, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, event_manager)), event);
    if (R<u32>(event + offsetof(GameMessage, references)) == 0 || R<u32>(event + offsetof(GameMessage, references)) == 0xdeadc0deu) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(event, offsetof(ObjectFunctions, destroy_and_free)))(event);
    }
    W<u64>(ThreadAllocatorPlace(tcb), saved);
    task_events.fetch_add(1, std::memory_order_relaxed);
}
/// A fade (+ `fade`): set to 1 when its level drops from above 0 to 0 or below, to 0 when it stays up; else it runs down by dt times the fade
/// object's rate (+ 0x1c8) and stops at 0.
void Fade(u64 record, u32 fade, u64 fader, float dt, bool was_up, bool now_down, bool level_changed_by_source) {
    (void)level_changed_by_source;
    if (was_up) {
        W<float>(record + fade, now_down ? 1.0f : 0.0f);
        return;
    }
    if (0.0f < R<float>(record + fade)) {
        const float f = R<float>(record + fade) - dt * R<float>(fader + offsetof(WetFader, rate));
        W<float>(record + fade, f);
        if (f < 0.0f) {
            W<float>(record + fade, 0.0f);
        }
    }
}
/// One wetness channel: on, its level follows its source (+ 0xa4); off, it is 0. A fade object (`fader_at`) drives the fade.
void Channel(u64 record, bool on, u64 source, u32 level, u32 fade, u32 fader_at, float dt) {
    if (on) {
        if (source == 0) {
            return;
        }
        const float now = R<float>(source + offsetof(WetSource, level));
        const float before = R<float>(record + level);
        W<float>(record + level, now);
        if (const u64 fader = R<u64>(record + fader_at); fader != 0) {
            Fade(record, fade, fader, dt, 0.0f < before, now <= 0.0f, true);
        }
        return;
    }
    const float before = R<float>(record + level);
    W<float>(record + level, 0.0f);
    if (const u64 fader = R<u64>(record + fader_at); fader != 0) {
        if (0.0f < before) {
            W<float>(record + fade, 1.0f);
        } else {
            Fade(record, fade, fader, dt, false, false, false);
        }
    }
}
void Wetness() {
    const u64 record = NamedObjectOf(R<u32>(Global(At::TricoSoundRecordName)), At::SoundRecordClass);
    if (record == 0) {
        return;
    }
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    const float threshold = R<float>(Global(At::Number0_7_2)); // 0.7
    static const u32 leave = Intern("Wet.Water.leave", 15, 0), player = Intern("Player", 6, 0), condor = Intern("Condor", 6, 0);
    const bool idle = R<u32>(record + offsetof(SoundState, idle)) != 0;
    // 0, 1: the boy's two contact channels
    Channel(record, !idle && R<u32>(record + offsetof(SoundState, boy_on[0])) != 0, R<u64>(record + offsetof(SoundState, boy_sources[0])), offsetof(SoundState, boy_levels[0]), offsetof(SoundState, boy_fades[0]), offsetof(SoundState, boy_fader), dt);
    Channel(record, !idle && R<u32>(record + offsetof(SoundState, boy_on[1])) != 0, R<u64>(record + offsetof(SoundState, boy_sources[1])), offsetof(SoundState, boy_levels[1]), offsetof(SoundState, boy_fades[1]), offsetof(SoundState, boy_fader), dt);
    // 2: the boy wet at all; leaving the water with the fade low sends "Wet.Water.leave" for the player
    {
        const float before = R<float>(record + offsetof(SoundState, boy_wet));
        const float now = MaxSS(R<float>(record + offsetof(SoundState, boy_levels[0])), R<float>(record + offsetof(SoundState, boy_levels[1])));
        W<float>(record + offsetof(SoundState, boy_wet), now);
        if (const u64 fader = R<u64>(record + offsetof(SoundState, boy_fader)); fader != 0) {
            if (0.0f < before) {
                if (now <= 0.0f) {
                    if (R<float>(record + offsetof(SoundState, boy_wet_fade)) < threshold) {
                        SendEvent(leave, player, 0);
                    }
                    W<float>(record + offsetof(SoundState, boy_wet_fade), 1.0f);
                } else {
                    W<float>(record + offsetof(SoundState, boy_wet_fade), 0.0f);
                }
            } else {
                Fade(record, offsetof(SoundState, boy_wet_fade), fader, dt, false, false, false);
            }
        }
    }
    // 3: a plain level
    if (idle || R<u64>(record + offsetof(SoundState, plain_source)) == 0) {
        W<u32>(record + offsetof(SoundState, plain_level), 0);
    } else {
        W<u32>(record + offsetof(SoundState, plain_level), R<u32>(R<u64>(record + offsetof(SoundState, plain_source)) + offsetof(WetSource, level)));
    }
    // 4-7: Trico's four contact channels (fade object + 0x100)
    for (u32 k = 0; k < 4; ++k) {
        Channel(record, R<u32>(record + offsetof(SoundState, trico_on[0]) + 4 * k) != 0, R<u64>(record + offsetof(SoundState, trico_sources[0]) + 8 * k), u32{offsetof(SoundState, trico_levels)} + 4 * k, u32{offsetof(SoundState, trico_fades)} + 4 * k, offsetof(SoundState, trico_fader), dt);
    }
    // 8: Trico wet at all; leaving the water sends "Wet.Water.leave" for the Condor
    {
        const float before = R<float>(record + offsetof(SoundState, trico_wet));
        const float now = MaxSS(MaxSS(MaxSS(R<float>(record + offsetof(SoundState, trico_levels[0])), R<float>(record + offsetof(SoundState, trico_levels[1]))), R<float>(record + offsetof(SoundState, trico_levels[2]))), R<float>(record + offsetof(SoundState, trico_levels[3])));
        W<float>(record + offsetof(SoundState, trico_wet), now);
        if (const u64 fader = R<u64>(record + offsetof(SoundState, trico_fader)); fader != 0) {
            if (before <= 0.0f) {
                Fade(record, offsetof(SoundState, trico_wet_fade), fader, dt, false, false, false);
            } else if (now <= 0.0f) {
                if (R<float>(record + offsetof(SoundState, trico_wet_fade)) < threshold) {
                    SendEvent(leave, condor, 0);
                }
                W<float>(record + offsetof(SoundState, trico_wet_fade), 1.0f);
            } else {
                W<float>(record + offsetof(SoundState, trico_wet_fade), 0.0f);
            }
        }
    }
}

// ---- part 5: the camera's sound mode ("WS_trico_camera" + 0xe4) ----

void CameraMode() {
    const u32 id = Intern("WS_trico_camera", 15, 1);
    const u64 camera = NamedObjectOf(id, At::WaterSamplerClassRecord);
    NameUnref(id);
    if (camera == 0) {
        return;
    }
    const u64 sound = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, sound_manager));
    const s32 current = static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(sound, offsetof(SoundManagerFunctions, mode)))(sound));
    const s32 wanted = R<s32>(camera + offsetof(SoundCamera, sound_mode));
    if (current == wanted) {
        return;
    }
    SendEvent(R<u32>(Global(At::CameraModeEvent)), R<u32>(Global(At::CameraModeEventTarget)), R<u32>(Global(current == 0 ? At::CameraModeOff : At::CameraModeOn)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(sound, offsetof(SoundManagerFunctions, set_mode)))(sound, u64(u32(wanted)));
    if (const u64 record = NamedObjectOf(R<u32>(Global(At::TricoSoundRecordName)), At::SoundRecordClass); record != 0) {
        W<s32>(record + offsetof(SoundState, camera_mode), wanted);
    }
}

// ---- part 6: the six sound object pools (base B: incoming list B, released list B + 8, live list B + 0x10, live array B + 0x18 with its
// lock B + 0x2c, live count copy B + 0x30, incoming lock B + 0x34; each object's link: next + link, the address pointing at it + link + 8) ----

void Unlink(u64 node, u32 link) {
    const u64 next = R<u64>(node + link), back = R<u64>(node + link + offsetof(PoolLink, back));
    if (next != 0) {
        W<u64>(next + link + offsetof(PoolLink, back), back);
    }
    if (back != 0) {
        W<u64>(back, next);
    }
    W<u64>(node + link, 0);
    W<u64>(node + link + offsetof(PoolLink, back), 0);
}
void PushFront(u64 head, u64 node, u32 link) {
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + link + offsetof(PoolLink, back), node + link);
    }
    W<u64>(node + link, first);
    W<u64>(node + link + offsetof(PoolLink, back), head);
    W<u64>(head, node);
}
void IncomingLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    for (u32 tries = 0;; ++tries) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        // the engine waits 100 us on a PS4 timer; a Windows sleep of 100 us lasts ~1 ms (cost ~10 fps in A17d's Modifier): pause, then yield
        if (tries < 64) {
            _mm_pause();
        } else {
            std::this_thread::yield();
        }
    }
}
/// A pool's frame: released objects only the pool still holds are dropped, the others live again; the incoming ones join the released (only
/// the pool holds them) or the live list; live objects only the pool holds go to the released list.
void Pool(u64 task, u32 base, u32 link) {
    const u64 incoming = task + base, released = task + base + offsetof(SoundPool, released), live = task + base + offsetof(SoundPool, live), array = task + base + offsetof(SoundPool, live_objects);
    ArrayLock(array);
    for (u64 node = R<u64>(released); node != 0;) {
        const u64 next = R<u64>(node + link);
        Unlink(node, link);
        if (R<u32>(node + offsetof(CountedObject, references)) == 1) {
            Release(node);
        } else {
            PushFront(live, node, link);
            W<u64>(ArrayPushSlot(array, 8, 0x80000), node);
        }
        node = next;
    }
    IncomingLock(task + base + offsetof(SoundPool, incoming_lock));
    for (u64 node = R<u64>(incoming); node != 0;) {
        const u64 next = R<u64>(node + link);
        Unlink(node, link);
        if (R<u32>(node + offsetof(CountedObject, references)) == 1) {
            PushFront(released, node, link);
        } else {
            PushFront(live, node, link);
            W<u64>(ArrayPushSlot(array, 8, 0x80000), node);
        }
        node = next;
    }
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(task + base + offsetof(SoundPool, incoming_lock))).compare_exchange_strong(held, 0);
    u32 end = R<u32>(array + offsetof(GameArray, count));
    for (u32 i = 0; i < end; ++i) {
        const u64 node = R<u64>(R<u64>(array) + 8ull * i);
        if (R<u32>(node + offsetof(CountedObject, references)) != 1) {
            continue;
        }
        Unlink(node, link);
        PushFront(released, node, link);
        const u32 count = R<u32>(array + offsetof(GameArray, count));
        if (i < count - 1) {
            W<u64>(R<u64>(array) + 8ull * i, R<u64>(R<u64>(array) + 8ull * (count - 1)));
        }
        W<u32>(array + offsetof(GameArray, count), count - 1);
        --end;
        --i;
    }
    W<u32>(task + base + offsetof(SoundPool, live_count), R<u32>(array + offsetof(GameArray, count)));
    ArrayUnlock(array);
}
void Pools(u64 task) {
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(task + offsetof(Binding::SoundTask, lock.holder)) != self) {
        CallA(At::MutexLock, task + offsetof(Binding::SoundTask, lock));
        W<u64>(task + offsetof(Binding::SoundTask, lock.holder), self);
    }
    W<s32>(task + offsetof(Binding::SoundTask, lock.depth), R<s32>(task + offsetof(Binding::SoundTask, lock.depth)) + 1);
    // the voice array (+ 0x220): voices only it holds are dropped (the last one moved into the gap)
    const u64 voices = task + offsetof(Binding::SoundTask, voices);
    ArrayLock(voices);
    for (s32 i = R<s32>(voices + offsetof(GameArray, count)); i > 0; --i) {
        const u32 at = static_cast<u32>(i - 1);
        if (R<u32>(R<u64>(R<u64>(voices) + 8ull * at) + offsetof(SoundVoice, references)) != 1) {
            continue;
        }
        if (at < R<u32>(voices + offsetof(GameArray, count)) - 1) {
            SetCounted(R<u64>(voices) + 8ull * at, R<u64>(R<u64>(voices) + 8ull * (R<u32>(voices + offsetof(GameArray, count)) - 1)));
        }
        const u64 last = R<u64>(voices) + 8ull * (R<u32>(voices + offsetof(GameArray, count)) - 1);
        if (const u64 o = R<u64>(last); o != 0) {
            W<u64>(last, 0);
            Release(o);
        }
        W<s32>(voices + offsetof(GameArray, count), R<s32>(voices + offsetof(GameArray, count)) - 1);
    }
    ArrayUnlock(voices);
    Pool(task, offsetof(Binding::SoundTask, pools[3]), offsetof(PooledObject, link));
    Pool(task, offsetof(Binding::SoundTask, pools[4]), offsetof(PooledSound, link));
    Pool(task, offsetof(Binding::SoundTask, pools[0]), offsetof(PooledObject, link));
    Pool(task, offsetof(Binding::SoundTask, pools[5]), offsetof(PooledObject, link));
    Pool(task, offsetof(Binding::SoundTask, pools[2]), offsetof(PooledTicker, link));
    Pool(task, offsetof(Binding::SoundTask, pools[1]), offsetof(PooledSound, link));
    W<s32>(task + offsetof(Binding::SoundTask, lock.depth), R<s32>(task + offsetof(Binding::SoundTask, lock.depth)) - 1);
    if (R<s32>(task + offsetof(Binding::SoundTask, lock.depth)) == 0) {
        W<u64>(task + offsetof(Binding::SoundTask, lock.holder), 0);
        CallA(At::MutexUnlock, task + offsetof(Binding::SoundTask, lock));
    }
}

// ---- part 7: the ticks and the rest ----

void Tick(u64 head, u32 link, u32 slot, float dt) {
    for (u64 node = R<u64>(head); node != 0;) {
        const u64 next = R<u64>(node + link);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(node, slot))(node, dt);
        node = next;
    }
}
void Ticks(u64 task, u64 listener) {
    const u64 app = R<u64>(Global(At::App));
    Tick(task + offsetof(Binding::SoundTask, pools[3].live), offsetof(PooledObject, link), offsetof(PooledObjectFunctions, tick), R<float>(app + offsetof(GameApp, scaled_step)));
    Tick(task + offsetof(Binding::SoundTask, pools[4].live), offsetof(PooledSound, link), offsetof(PooledSoundFunctions, tick), R<float>(app + offsetof(GameApp, scaled_step)));
    Tick(task + offsetof(Binding::SoundTask, pools[0].live), offsetof(PooledObject, link), offsetof(PooledObjectFunctions, tick), R<float>(app + offsetof(GameApp, scaled_step)));
    for (u64 node = R<u64>(task + offsetof(Binding::SoundTask, pools[5].live)); node != 0;) {
        const u64 next = R<u64>(node + offsetof(PooledObject, link.next));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(node, offsetof(PooledObjectFunctions, tick)))(node, R<float>(app + offsetof(GameApp, scaled_step)));
        if (R<u32>(node + offsetof(PooledObject, stage)) >= 6) {
            CallA(At::DetachEntity, node);
        }
        node = next;
    }
    // each active emitter's distance to the listener camera (+ 0x280)
    if (listener != 0) {
        if (const u64 camera = R<u64>(listener + offsetof(SoundListener, camera)); camera != 0) {
            for (u32 i = 0; i < R<u32>(task + offsetof(Binding::SoundTask, emitters.count)); ++i) {
                const u64 e = R<u64>(R<u64>(task + offsetof(Binding::SoundTask, emitters.data)) + 8ull * i);
                const float dx = R<float>(camera + offsetof(SceneNode, position[0])) - R<float>(e + offsetof(SoundEmitter, position[0]));
                const float dy = R<float>(camera + offsetof(SceneNode, position[1])) - R<float>(e + offsetof(SoundEmitter, position[1]));
                const float dz = R<float>(camera + offsetof(SceneNode, position[2])) - R<float>(e + offsetof(SoundEmitter, position[2]));
                W<float>(e + offsetof(SoundEmitter, camera_distance), EngineSqrt(dx * dx + dy * dy + dz * dz));
            }
        }
    }
    Tick(task + offsetof(Binding::SoundTask, pools[2].live), offsetof(PooledTicker, link), offsetof(PooledTickerFunctions, tick), R<float>(app + offsetof(GameApp, scaled_step)));
    // placed sounds: distance to the camera (+ 0x84, its maximum + 0x98) for modes 0, 1, 5, 6, then their tick; only with a camera and a source
    for (u64 node = R<u64>(task + offsetof(Binding::SoundTask, pools[1].live)); node != 0;) {
        const u64 next = R<u64>(node + offsetof(PooledSound, link.next));
        const u64 now_listener = R<u64>(R<u64>(app + offsetof(GameApp, sound_manager)) + offsetof(SoundManager, listener));
        const u64 camera = now_listener != 0 ? R<u64>(now_listener + offsetof(SoundListener, camera)) : 0;
        const u64 source = R<u64>(node + offsetof(PooledSound, source));
        if (camera != 0 && source != 0) {
            const u32 mode = R<u32>(node + offsetof(PooledSound, mode));
            if (mode < 7 && ((0x63u >> mode) & 1) != 0) {
                const float dx = R<float>(camera + offsetof(SceneNode, position[0])) - R<float>(source + offsetof(SceneNode, position[0]));
                const float dy = R<float>(camera + offsetof(SceneNode, position[1])) - R<float>(source + offsetof(SceneNode, position[1]));
                const float dz = R<float>(camera + offsetof(SceneNode, position[2])) - R<float>(source + offsetof(SceneNode, position[2]));
                const float d = EngineSqrt(dx * dx + dy * dy + dz * dz);
                W<float>(node + offsetof(PooledSound, value), d);
                if (d > R<float>(node + offsetof(PooledSound, greatest_value))) {
                    W<float>(node + offsetof(PooledSound, greatest_value), d);
                }
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(node, offsetof(PooledSoundFunctions, tick)))(node, R<float>(app + offsetof(GameApp, scaled_step)));
        }
        node = next;
    }
    // a pending mute change (+ 0x98, on = + 0x9c) goes to every voice (+ 0x4f8 bit 7)
    if (R<u32>(task + offsetof(Binding::SoundTask, mute_change_pending)) != 0) {
        ArrayLock(task + offsetof(Binding::SoundTask, voices));
        for (s32 i = R<s32>(task + offsetof(Binding::SoundTask, voices.count)) - 1; i >= 0; --i) {
            const u64 v = R<u64>(R<u64>(task + offsetof(Binding::SoundTask, voices.data)) + 8ull * i);
            W<u32>(v + offsetof(SoundVoice, flags), R<u32>(task + offsetof(Binding::SoundTask, mute_wanted)) != 0 ? (R<u32>(v + offsetof(SoundVoice, flags)) | 0x80) : (R<u32>(v + offsetof(SoundVoice, flags)) & ~0x80u));
        }
        ArrayUnlock(task + offsetof(Binding::SoundTask, voices));
        W<u32>(task + offsetof(Binding::SoundTask, mute_change_pending), 0);
    }
    if (const u64 record = NamedObjectOf(R<u32>(Global(At::TricoSoundRecordName)), At::SoundRecordClass); record != 0) {
        if (const u64 player = R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, ai_world)) + offsetof(AiWorld, player)); player != 0) {
            W<u32>(record + offsetof(SoundState, player_word), R<u32>(player + offsetof(PlayerSoundPart, sound_word)));
        }
        const u64 sound = R<u64>(app + offsetof(GameApp, sound_manager));
        W<u32>(record + offsetof(SoundState, manager_word), static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(sound, offsetof(SoundManagerFunctions, state_word)))(sound)));
    }
    // timed entries (+ 0x5f28: array + 0x28 / + 0x30, lock + 0x5f20): each counts down (+ 0x24) and is erased at its end
    if (const u64 timed = R<u64>(task + offsetof(Binding::SoundTask, timed_sounds)); timed != 0) {
        IncomingLock(task + offsetof(Binding::SoundTask, timed_lock));
        const u64 list = R<u64>(task + offsetof(Binding::SoundTask, timed_sounds)) + offsetof(TimedSounds, entries);
        for (s32 i = R<s32>(R<u64>(task + offsetof(Binding::SoundTask, timed_sounds)) + offsetof(TimedSounds, entries.count)) - 1; i >= 0; --i) {
            const u64 e = R<u64>(R<u64>(list) + 8ull * i);
            const s32 left = R<s32>(e + offsetof(TimedSound, frames_left));
            W<s32>(e + offsetof(TimedSound, frames_left), left - 1);
            if (left < 2) {
                CallA(At::SoundListRemoveAt, list, u64(u32(i)));
            }
        }
        u32 held = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(task + offsetof(Binding::SoundTask, timed_lock))).compare_exchange_strong(held, 0);
    }
}

} // namespace

u64 PS4_SYSV_ABI SoundTask(u64 task, u64, u64, u64, u64, u64, u64, u64) {
    // the frame's sound task (rdi = the sound task object)
    last_task.store(task, std::memory_order_relaxed);
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(At::App));
    const u64 listener = R<u64>(R<u64>(app + offsetof(GameApp, sound_manager)) + offsetof(SoundManager, listener));
    if (listener != 0) {
        ListenerAndNearby(listener);
    }
    if (const u64 now = R<u64>(R<u64>(app + offsetof(GameApp, sound_manager)) + offsetof(SoundManager, listener)); now != 0 && (R<u32>(task + offsetof(Binding::SoundTask, emitters.count)) != 0 || R<u32>(task + offsetof(Binding::SoundTask, emitters_to_add.count)) != 0)) {
        EmitterSlots(task, now);
    }
    const u32 id = Intern("Condor", 6, 1);
    const u64 condor = NamedObjectOf(id, At::NamedClass);
    NameUnref(id);
    if (condor != 0) {
        Tail(task, condor);
    }
    Wetness();
    CameraMode();
    Pools(task);
    Ticks(task, listener);
    return 1ull << 63;
}

// ---- SndTickSub (on the sub-sound object sound config + 0x78) ----

namespace {
/// The world write lock as the engine takes it (WorldWriteLock) and lets it go: the world's writer count (+ 0x240; at 0 its owner + 0x248 and its
/// lock word + 0x23c cleared), then the class table's recursive lock.
void WorldWriteEnd() {
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(World, write_depth))).fetch_sub(1) == 1) {
        W<u64>(world + offsetof(World, writer_thread), 0);
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + offsetof(World, readers))).store(0);
    }
    const u64 table = R<u64>(Global(At::ObjectManager));
    W<s32>(table + offsetof(ClassRegistry, lock.depth), R<s32>(table + offsetof(ClassRegistry, lock.depth)) - 1);
    if (R<s32>(table + offsetof(ClassRegistry, lock.depth)) == 0) {
        W<u64>(table + offsetof(ClassRegistry, lock.holder), 0);
        CallA(At::MutexUnlock, table + offsetof(ClassRegistry, lock));
    }
}
/// An object behind a name (+ 0x16 bit 2 or a loading thread) without a class test.
u64 NamedAny(u32 name) {
    const u64 object = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * name + offsetof(NameEntry, object));
    if (object == 0 || ((R<u8>(object + offsetof(SceneNode, state_bits)) & 4) == 0 && !ThreadLoads())) {
        return 0;
    }
    return object;
}
/// The material (class SoundMaterialClass) of what a ray hit (hit + 0x28, its name + 0xc).
u64 MaterialOf(u64 hit) {
    if (hit == 0 || R<u64>(hit + offsetof(ObjectComponent, object)) == 0) {
        return 0;
    }
    return NamedObjectOf(R<u32>(R<u64>(hit + offsetof(ObjectComponent, object)) + offsetof(SceneNode, name)), At::SoundMaterialClass);
}
/// An emitter's two occlusion values: the first (+ 0x88, also + 0x8c once when + 0x84 is set) and the second (+ 0x94, + 0x98 / + 0x90).
void SetOcclusion(u64 e, u32 first, u32 second) {
    if (R<u8>(e + offsetof(AttachedEmitter, passage[0].is_first)) != 0) {
        W<u32>(e + offsetof(AttachedEmitter, passage[0].current), first);
        W<u8>(e + offsetof(AttachedEmitter, passage[0].is_first), 0);
    }
    W<u32>(e + offsetof(AttachedEmitter, passage[0].target), first);
    if (R<u8>(e + offsetof(AttachedEmitter, passage[1].is_first)) != 0) {
        W<u32>(e + offsetof(AttachedEmitter, passage[1].current), second);
        W<u8>(e + offsetof(AttachedEmitter, passage[1].is_first), 0);
    }
    W<u32>(e + offsetof(AttachedEmitter, passage[1].target), second);
}
void OcclusionFromHit(u64 e, u64 hit) {
    if (const u64 m = MaterialOf(hit); m != 0) {
        SetOcclusion(e, R<u32>(m + offsetof(SoundMaterial, passage[0])), R<u32>(m + offsetof(SoundMaterial, passage[1])));
    } else {
        SetOcclusion(e, 0, 0x42c80000u); // 0, 100
    }
}
/// Hand the emitter `e` to `owner` (vtable + 0x28) under the world write lock: + 0x184 marks the move, EmitterDetach detaches it first.
template <class Owner>
void Reattach(u64 e, Owner owner_now) {
    W<u32>(e + offsetof(AttachedEmitter, being_moved), 1);
    CallA(At::EmitterDetach, e);
    const u64 owner = owner_now(); // read after the detach, as the engine does
    CallA(At::WorldWriteLock, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(owner, offsetof(SceneNodeFunctions, attach)))(owner, e);
    WorldWriteEnd();
}
float SubSqrt(float x) {
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
    const float y = (r * r * x + R<float>(Global(At::NumberMinus3_18))) * (r * R<float>(Global(At::NumberMinus0_5_18)) * x);
    return x == R<float>(Global(At::Number0_13)) ? 0.0f : y;
}
/// The query's stored copy in the sub object (+ 0x280) back to empty.
void ResetStoredQuery(u64 sub) {
    W<float>(sub + offsetof(Binding::SoundTask, attached_probe.hit_fraction), -1.0f);
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(sub + offsetof(Binding::SoundTask, attached_probe.result))).exchange(0));
}
void EndStoredQuery(u64 sub, u64 query) {
    W<u64>(sub + offsetof(Binding::SoundTask, attached_probe.hit_words[0]), 0);
    W<u32>(sub + offsetof(Binding::SoundTask, attached_probe.hit_triangle), 0xffffffffu);
    W<u64>(sub + offsetof(Binding::SoundTask, attached_probe.asker), 0);
    if (const u64 hit = R<u64>(query + offsetof(ProbeCell, probe.result)); hit != 0) {
        W<u64>(query + offsetof(ProbeCell, probe.result), 0);
        Release(hit);
    }
}

/// One emitter of the sub set: a ray from its source to the listener camera decides its occlusion (from the hit's material); an emitter that
/// follows another object (+ 0xd4 bit 16 / 17) is re-homed to the nearest occluded emitter of the main set or back to its object.
void SubEmitter(u64 sub, u32 index, u64 camera) {
    const u64 active = sub + offsetof(Binding::SoundTask, attached);
    auto e_at = [&] { return R<u64>(R<u64>(active) + 8ull * index); };
    u64 e = e_at();
    if (R<u32>(e + offsetof(AttachedEmitter, live)) == 0) {
        return;
    }
    u32 flags = R<u32>(e + offsetof(AttachedEmitter, flags));
    if ((flags & 0x20000) == 0) {
        CallA(At::SubEmitterAttach, e, R<u64>(e + offsetof(AttachedEmitter, object)));
        e = e_at();
        flags = R<u32>(e + offsetof(AttachedEmitter, flags));
    }
    alignas(16) u8 from[16];
    if ((flags & 0x30000) == 0x30000) {
        const u64 o = NamedAny(R<u32>(e + offsetof(AttachedEmitter, followed_name)));
        if (o == 0) {
            return;
        }
        std::memcpy(from, reinterpret_cast<void*>(o + offsetof(SceneNode, position)), 16);
    } else if (R<u32>(e + offsetof(AttachedEmitter, has_own_position)) != 0) {
        std::memcpy(from, reinterpret_cast<void*>(e + offsetof(AttachedEmitter, own_position)), 16);
    } else {
        std::memcpy(from, reinterpret_cast<void*>(R<u64>(e + offsetof(AttachedEmitter, object)) + offsetof(SceneNode, position)), 16);
    }
    std::memcpy(reinterpret_cast<void*>(sub + offsetof(Binding::SoundTask, attached_probe)), from, 16);
    std::memcpy(reinterpret_cast<void*>(sub + offsetof(Binding::SoundTask, attached_probe.end)), reinterpret_cast<void*>(camera + offsetof(SceneNode, position)), 16);
    // the ray (a query of the engine's kind, run at once by the job system: vtable + 0x80 under its read lock + 0x360)
    alignas(16) static thread_local u8 query_memory[0x1000];
    const u64 q = reinterpret_cast<u64>(query_memory);
    std::memset(query_memory, 0, sizeof(query_memory));
    CallA(At::SpearEntryStart, q);
    std::memcpy(reinterpret_cast<void*>(q + offsetof(ProbeCell, probe)), reinterpret_cast<void*>(sub + offsetof(Binding::SoundTask, attached_probe)), 16);
    std::memcpy(reinterpret_cast<void*>(q + offsetof(ProbeCell, probe.end)), reinterpret_cast<void*>(sub + offsetof(Binding::SoundTask, attached_probe.end)), 16);
    W<u64>(q, 0x80000000ull);
    const u64 jobs = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
    CallA(At::ReaderLock, jobs + offsetof(PhysicsManager, read_lock));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(jobs, offsetof(PhysicsManagerFunctions, cast)))(jobs, q);
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(jobs + offsetof(PhysicsManager, read_lock))).fetch_sub(1);
    sub_rays.fetch_add(1, std::memory_order_relaxed);
    const float fraction = R<float>(q + offsetof(ProbeCell, probe.hit_fraction));
    const u64 hit = R<u64>(q + offsetof(ProbeCell, probe.result));
    e = e_at();
    flags = R<u32>(e + offsetof(AttachedEmitter, flags));
    const bool clear = !(0.0f > fraction) && !(fraction > R<float>(Global(At::Number1_20))) && hit != 0 && R<u32>(hit + offsetof(ObjectComponent, live)) != 0;
    if (!clear) {
        if ((flags & 0x20000) == 0) {
            SetOcclusion(e, 0, 0x42c80000u);
        } else if ((flags & 0x10000) != 0) {
            const u64 o = NamedAny(R<u32>(e + offsetof(AttachedEmitter, followed_name)));
            if (o != 0) {
                SetOcclusion(e, 0, 0x42c80000u);
                Reattach(e_at(), [&] { return o; });
                W<u32>(e_at() + offsetof(AttachedEmitter, emitter_distance), 0);
                W<u32>(e_at() + offsetof(AttachedEmitter, being_moved), 0);
            }
        }
    } else if ((flags & 0x40000) != 0 || (flags & 0x18000) == 0) {
        OcclusionFromHit(e, hit);
    } else if ((flags & 0x30000) != 0x20000) {
        const u64 m = MaterialOf(hit);
        const float openness = m != 0 ? R<float>(m + offsetof(SoundMaterial, passage[0])) : 0.0f;
        const u64 o = NamedAny(R<u32>(e + offsetof(AttachedEmitter, followed_name)));
        if (o != 0) {
            const float ox = R<float>(o + offsetof(SceneNode, position[0])), oy = R<float>(o + offsetof(SceneNode, position[1])), oz = R<float>(o + offsetof(SceneNode, position[2]));
            float limit = R<float>(Global(At::Number99999_9));
            if (!(openness >= R<float>(Global(At::Number0_91)))) {
                const float dx = R<float>(camera + offsetof(SceneNode, position[0])) - ox, dy = R<float>(camera + offsetof(SceneNode, position[1])) - oy, dz = R<float>(camera + offsetof(SceneNode, position[2])) - oz;
                limit = SubSqrt(dy * dy + (dx * dx + dz * dz));
            }
            // the nearest occluded emitter of the main set (+ 0x340, + 0x25c bits 2-3 == 4) closer than the limit takes it
            for (u32 k = 0; k < R<u32>(sub + offsetof(Binding::SoundTask, emitters.count)); ++k) {
                const u64 other = R<u64>(R<u64>(sub + offsetof(Binding::SoundTask, emitters.data)) + 8ull * k);
                if ((R<u32>(other + offsetof(SoundEmitter, path_flags)) & 0xc) != 4) {
                    continue;
                }
                const float dx = R<float>(other + offsetof(SoundEmitter, position[0])) - ox, dy = R<float>(other + offsetof(SoundEmitter, position[1])) - oy, dz = R<float>(other + offsetof(SoundEmitter, position[2])) - oz;
                const float d = SubSqrt(dx * dx + dy * dy + dz * dz);
                if (limit > d) {
                    W<float>(e_at() + offsetof(AttachedEmitter, emitter_distance), d);
                    Reattach(e_at(), [&] { return R<u64>(R<u64>(sub + offsetof(Binding::SoundTask, emitters.data)) + 8ull * k); });
                    W<u32>(R<u64>(R<u64>(sub + offsetof(Binding::SoundTask, attached.data)) + 8ull * index) + offsetof(AttachedEmitter, being_moved), 0);
                    limit = d;
                }
            }
            e = e_at();
            W<u32>(e + offsetof(AttachedEmitter, flags), R<u32>(e + offsetof(AttachedEmitter, flags)) | 0x20000);
            OcclusionFromHit(e, hit);
        }
    }
    ResetStoredQuery(sub);
    EndStoredQuery(sub, q);
}

/// The physics contacts queue (+ 0x238): a hit hard enough (the largest |contact normal . velocity| above 0.001) lets every sound component
/// (class SoundComponentClass) of the first body react: kind 5 rings (+ 0x114 = 0.5), kind 2 plays "Impulse.Sound.enter" with "<sound>|<strength>|<other>".
void Impacts(u64 sub) {
    const u64 queue = R<u64>(sub + offsetof(Binding::SoundTask, contact_queue));
    if (queue == 0) {
        return;
    }
    alignas(16) u64 slot[2] = {};
    auto first_of = [](u64 body, u64 class_global, u32 from, u32* next) -> u64 {
        const u64 list = R<u64>(body + offsetof(ObjectComponent, object));
        CallA(At::ReaderLock, list + offsetof(SceneNode, component_lock));
        const u64 wanted = R<u64>(Global(class_global));
        u64 found = 0;
        for (u32 i = from; i < R<u32>(list + offsetof(SceneNode, components.count)); ++i) {
            const u64 c = R<u64>(R<u64>(list + offsetof(SceneNode, components.data)) + 8ull * i);
            if (c == 0) {
                continue;
            }
            bool is = false;
            for (u64 k = R<u64>(c + offsetof(CountedObject, class_record)); k != 0; k = R<u64>(k)) {
                if (k == wanted) {
                    is = true;
                    break;
                }
            }
            if (is) {
                found = c;
                if (next != nullptr) {
                    *next = i + 1;
                }
                break;
            }
        }
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(list + offsetof(SceneNode, component_lock))).fetch_sub(1);
        return found;
    };
    while (static_cast<u32>(CallA(At::PopEvent, queue, reinterpret_cast<u64>(slot))) != 0) {
        const u64 contact = slot[0];
        const u64 a = R<u64>(contact + offsetof(ContactEvent, components[0])), b = R<u64>(contact + offsetof(ContactEvent, components[1]));
        AddRef(a);
        AddRef(b);
        alignas(16) ContactRecord copy;
        std::memcpy(&copy, reinterpret_cast<void*>(contact + offsetof(ContactEvent, contact)), sizeof(copy));
        if (R<u64>(a + offsetof(ObjectComponent, object)) != 0 && R<u64>(b + offsetof(ObjectComponent, object)) != 0) {
            const u64 body_a = first_of(a, At::ChainBodyClass, 0, nullptr);
            const u64 body_b = first_of(b, At::ChainBodyClass, 0, nullptr);
            const u32 n = copy.point_count < 4 ? copy.point_count : 4; // the copied record holds at most this many
            if (body_a != 0 && body_b != 0 && n != 0) {
                const float vx = R<float>(body_a + offsetof(RigidBody, linear_velocity[0])), vy = R<float>(body_a + offsetof(RigidBody, linear_velocity[1])), vz = R<float>(body_a + offsetof(RigidBody, linear_velocity[2]));
                float strength = 0.0f;
                for (u32 i = 0; i < n; ++i) {
                    const float nx = copy.points[i].normal[0], ny = copy.points[i].normal[1], nz = copy.points[i].normal[2];
                    const float dot = std::fabs(vy * ny + vx * nx + vz * nz);
                    strength = dot > strength ? dot : strength;
                }
                if (strength > R<float>(Global(At::Number0_001_2))) {
                    sub_impacts.fetch_add(1, std::memory_order_relaxed);
                    u32 next = 0;
                    for (u64 comp = first_of(a, At::SoundComponentClass, 0, &next); comp != 0; comp = first_of(a, At::SoundComponentClass, next, &next)) {
                        if ((R<u64>(comp + offsetof(PooledSound, flags)) & 0x10) != 0 || !(R<float>(comp + offsetof(PooledSound, rest_time)) <= 0.0f)) {
                            continue;
                        }
                        const u32 kind = static_cast<u32>(R<u64>(comp + offsetof(PooledSound, flags)) >> 32);
                        if (kind == 5) {
                            W<u32>(comp + offsetof(PooledSound, impact_level), 0x3f000000u);
                        } else if (kind == 2) {
                            W<float>(comp + offsetof(PooledSound, value), strength);
                            if (strength > R<float>(comp + offsetof(PooledSound, greatest_value))) {
                                W<float>(comp + offsetof(PooledSound, greatest_value), strength);
                            }
                            const u32 enter = Intern("Impulse.Sound.enter", 19, 0);
                            char text[0x1000];
                            std::snprintf(text, sizeof(text), "%s|%.3f|%s", NameText(R<u32>(comp + offsetof(PooledSound, sound_name))), static_cast<double>(strength),
                                          NameText(R<u32>(R<u64>(body_b + offsetof(RigidBody, node)) + offsetof(SceneNode, name))));
                            const u32 detail = text[0] != 0 ? Intern(text, static_cast<u32>(std::strlen(text)), 0) : 0;
                            SendEvent(enter, R<u32>(R<u64>(body_a + offsetof(RigidBody, node)) + offsetof(SceneNode, name)), detail);
                            NameUnref(detail);
                            NameUnref(enter);
                        }
                    }
                }
            }
        }
        Release(b);
        Release(a);
    }
    if (slot[0] != 0) {
        const u64 last = slot[0];
        slot[0] = 0;
        Release(last);
    }
}
} // namespace

u64 PS4_SYSV_ABI SoundTickSub(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:SndTickSub (on the sub-sound object, sound config + 0x78)
    sub_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 sub = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, sound_task));
    const u64 listener = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, sound_manager)) + offsetof(SoundManager, listener));
    if (listener != 0 && (R<u32>(sub + offsetof(Binding::SoundTask, attached.count)) != 0 || R<u32>(sub + offsetof(Binding::SoundTask, attached_to_add.count)) != 0 || R<u32>(sub + offsetof(Binding::SoundTask, attached_to_remove.count)) != 0)) {
        const u64 active = sub + offsetof(Binding::SoundTask, attached), adds = sub + offsetof(Binding::SoundTask, attached_to_add), removes = sub + offsetof(Binding::SoundTask, attached_to_remove);
        ArrayLock(active);
        ArrayLock(adds);
        ArrayLock(removes);
        ArrayLock(sub + offsetof(Binding::SoundTask, emitters));
        for (u32 r = 0; r < R<u32>(removes + offsetof(GameArray, count)); ++r) {
            const u64 gone = R<u64>(R<u64>(removes) + 8ull * r);
            for (u32 i = 0; i < R<u32>(active + offsetof(GameArray, count)); ++i) {
                if (R<u64>(R<u64>(active) + 8ull * i) != gone) {
                    continue;
                }
                if (gone != 0) {
                    W<u64>(R<u64>(active) + 8ull * i, 0);
                    Release(gone);
                }
                std::memmove(reinterpret_cast<void*>(R<u64>(active) + 8ull * i), reinterpret_cast<void*>(R<u64>(active) + 8ull * i + 8),
                             8ull * (R<u32>(active + offsetof(GameArray, count)) - i - 1));
                W<u32>(active + offsetof(GameArray, count), R<u32>(active + offsetof(GameArray, count)) - 1);
                break;
            }
        }
        for (u32 k = 0; k < R<u32>(adds + offsetof(GameArray, count)); ++k) {
            const u64 o = R<u64>(R<u64>(adds) + 8ull * k);
            W<u64>(ArrayPushSlot(active, 8, 0x80000), o);
            AddRef(o);
        }
        // both lists emptied and their memory dropped
        for (const u64 list : {removes, adds}) {
            for (u32 k = 0; k < R<u32>(list + offsetof(GameArray, count)); ++k) {
                const u64 at = R<u64>(list) + 8ull * k;
                if (const u64 o = R<u64>(at); o != 0) {
                    W<u64>(at, 0);
                    Release(o);
                }
            }
            ArrayClearShrink(list);
        }
        const u64 camera = R<u64>(listener + offsetof(SoundListener, camera));
        for (u32 i = 0; i < R<u32>(active + offsetof(GameArray, count)); ++i) {
            SubEmitter(sub, i, camera);
        }
        ArrayUnlock(sub + offsetof(Binding::SoundTask, emitters));
        ArrayUnlock(removes);
        ArrayUnlock(adds);
        ArrayUnlock(active);
    }
    Impacts(sub);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SoundDebugTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:SndDebugTick (on the sub-sound object): with the sound debug view on (app + 0x1f4), every live sound
    // object draws itself (voices + 0x208 from the last, pools 1-3 and 6 by their flags, pool 5 always)
    const u64 sub = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, sound_task));
    if (R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, debug_view)) == 0) {
        return 1ull << 63;
    }
    auto call = [](u64 o, u32 slot) { reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o); };
    TLG_C_PATH("a17c_sound_debug_view", "sound debug view on");
    ArrayLock(sub + offsetof(Binding::SoundTask, debug_drawn));
    for (s32 i = R<s32>(sub + offsetof(Binding::SoundTask, debug_drawn.count)) - 1; i >= 0; --i) {
        const u64 v = R<u64>(R<u64>(sub + offsetof(Binding::SoundTask, debug_drawn.data)) + 8ull * i);
        if (R<u32>(v + offsetof(ObjectComponent, live)) != 0) {
            call(v, offsetof(DebugDrawnFunctions, debug_draw));
        }
    }
    ArrayUnlock(sub + offsetof(Binding::SoundTask, debug_drawn));
    for (u64 o = R<u64>(sub + offsetof(Binding::SoundTask, pools[3].live)); o != 0;) {
        const u64 next = R<u64>(o + offsetof(PooledObject, link.next));
        if ((R<u8>(o + offsetof(PooledObject, active_bits)) & 1) != 0) {
            call(o, offsetof(PooledObjectFunctions, debug_draw));
        }
        o = next;
    }
    for (u64 o = R<u64>(sub + offsetof(Binding::SoundTask, pools[4].live)); o != 0;) {
        const u64 next = R<u64>(o + offsetof(PooledSound, link.next));
        if (R<u32>(o + offsetof(PooledSound, live)) != 0) {
            call(o, offsetof(PooledSoundFunctions, debug_draw));
        }
        o = next;
    }
    for (u64 o = R<u64>(sub + offsetof(Binding::SoundTask, pools[0].live)); o != 0;) {
        const u64 next = R<u64>(o + offsetof(PooledObject, link.next));
        if ((R<u8>(o + offsetof(PooledObject, active_bits)) & 1) != 0) {
            call(o, offsetof(PooledObjectFunctions, debug_draw));
        }
        o = next;
    }
    for (u64 o = R<u64>(sub + offsetof(Binding::SoundTask, pools[2].live)); o != 0;) {
        const u64 next = R<u64>(o + offsetof(PooledTicker, link.next));
        call(o, offsetof(PooledTickerFunctions, debug_draw));
        o = next;
    }
    for (u64 o = R<u64>(sub + offsetof(Binding::SoundTask, pools[1].live)); o != 0;) {
        const u64 next = R<u64>(o + offsetof(PooledSound, link.next));
        if (R<u32>(o + offsetof(PooledSound, live)) != 0) {
            call(o, offsetof(PooledSoundFunctions, debug_draw));
        }
        o = next;
    }
    return 1ull << 63;
}

// ---- the sound manager's frame steps (manager = app + 0x100) ----
namespace {

std::atomic<u64> mgr_runs{0}, mgr_placements{0}, mgr_voices_started{0}, mgr_voices_ended{0}, mgr_bank_loads{0};

/// ucomiss + je: equal or unordered values count as unchanged.
bool Differs(float a, float b) {
    return a < b || a > b;
}
/// The engine's clamp idiom (two compares picking pointers): x at or above `hi_at` -> hi, then x below `lo_at` (or unordered) -> lo.
float Clamp(float x, float hi_at, float hi, float lo_at, float lo) {
    const float upper = x >= hi_at ? hi : x;
    return x >= lo_at ? upper : lo;
}
void NameRefRaw(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_add(1);
}
/// A manager record (base vtable: refs + 8 = 0, handle + 0xc = -1) put first on the list at `head` (next + 0x18, back link + 0x10), then its
/// own vtable.
u64 NewRecord(u64 size, u64 head, u64 vtable) {
    const u64 o = CallA(At::OperatorNew, size);
    W<u32>(o + offsetof(ManagerRecord, dropped), 0);
    W<u64>(o, Global(At::RecordFunctions));
    W<s32>(o + offsetof(ManagerRecord, handle), -1);
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + offsetof(ManagerRecord, back), o + offsetof(ManagerRecord, next));
    }
    W<u64>(o + offsetof(ManagerRecord, next), first);
    W<u64>(o + offsetof(ManagerRecord, back), head);
    W<u64>(head, o);
    W<u64>(o, Global(vtable));
    return o;
}
/// A record marked and handed to its own delete (vtable + 8).
void Drop(u64 o) {
    W<u32>(o + offsetof(ManagerRecord, dropped), 1);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, offsetof(ObjectFunctions, destroy_and_free)))(o);
}
/// The marked records of the four lists deleted; bank records (+ 0x2a0) only once no voice uses them (+ 0x84).
void Sweep(u64 mgr) {
    auto sweep = [](u64 head, bool bank) {
        for (u64 o = R<u64>(head); o != 0;) {
            const u64 next = R<u64>(o + offsetof(ManagerRecord, next));
            if (R<u32>(o + offsetof(ManagerRecord, dropped)) != 0 && (!bank || R<u32>(o + offsetof(VoiceBankRecord, users)) == 0)) {
                Drop(o);
            }
            o = next;
        }
    };
    sweep(mgr + offsetof(SoundManager, voice_records), false);
    sweep(mgr + offsetof(SoundManager, placement_records), false);
    sweep(mgr + offsetof(SoundManager, voice_bank_records), true);
    sweep(mgr + offsetof(SoundManager, bank_records), false);
}
/// Memory for a bank's data: the thread's allocator (first use: allocator 0), aligned 0x20; with none, the C library with the engine's header
/// (kind 12).
u64 BankMemory(u32 size) {
    if (size == 0) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    u64 a = R<u64>(ThreadAllocatorPlace(tcb));
    if (a == 0) {
        a = AllocatorAt(0);
        W<u64>(ThreadAllocatorPlace(tcb), a);
    }
    if (a != 0) {
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, size, 0x20, 1);
    }
    const u64 block = CallA(At::Malloc, u64{size + u32{sizeof(HeapBlockHeader)}});
    if (block == 0) {
        return 0;
    }
    W<u8>(block, 0xc);
    W<u16>(block + offsetof(HeapBlockHeader, allocator_index), 0);
    W<u8>(block + offsetof(HeapBlockHeader, freed), 0);
    W<u32>(block + offsetof(HeapBlockHeader, wanted_bytes), size);
    W<u32>(block + offsetof(HeapBlockHeader, block_bytes), size + u32{sizeof(HeapBlockHeader)});
    return block + sizeof(HeapBlockHeader);
}
void StopBanks() {
    CallA(At::SoundStopAllBanks, u64{0});
    CallA(At::SoundStopAllBanks, u64{1});
}
/// A bank's loaded data given back (SoundBankTakeBlock hands out the block) and the record marked unloaded.
void UnloadBank(u64 r) {
    if (R<u32>(r + offsetof(BankRecord, is_started)) != 0) {
        StopBanks();
        W<u32>(r + offsetof(BankRecord, is_started), 0);
    }
    u64 block = 0;
    if (static_cast<s32>(CallA(At::SoundBankTakeBlock, reinterpret_cast<u64>(&block), u64{0})) >= 0 && block != 0) {
        FreeBlock(block);
    }
    W<u32>(r + offsetof(BankRecord, is_loaded), 0);
}
/// The world's two bank slots (+ 0x2e8 the one going, + 0x2e0 the one coming, each + 0x258 its bank, bank + 0x50 its record): the old one
/// unloaded, the new one loaded (record + 0x20), then started by its two names (+ 0x40 / + 0x44; none: the defaults) or stopped (bank + 0x48).
void Banks(u64 world) {
    const u64 going_at = R<u64>(world + offsetof(World, old_settings_resource)), coming_at = R<u64>(world + offsetof(World, settings_resource));
    const u64 going = going_at != 0 ? R<u64>(going_at + offsetof(ViewEnvironment, sound_bank)) : 0;
    const u64 coming = coming_at != 0 ? R<u64>(coming_at + offsetof(ViewEnvironment, sound_bank)) : 0;
    if (going != 0 && going != coming) {
        if (const u64 r = R<u64>(going + offsetof(SoundBankItem, record)); r != 0 && R<u32>(r + offsetof(BankRecord, is_loaded)) != 0) {
            UnloadBank(r);
        }
    }
    const u64 r = coming != 0 ? R<u64>(coming + offsetof(SoundBankItem, record)) : 0;
    if (r == 0) {
        return;
    }
    u32 started;
    if (R<u32>(r + offsetof(BankRecord, is_loaded)) != 0) {
        started = R<u32>(r + offsetof(BankRecord, is_started));
    } else {
        if (R<s32>(r + offsetof(BankRecord, base.handle)) >= 0) {
            u64 size = 0;
            if (static_cast<s32>(CallA(At::SoundBankStateSize, u64{R<u32>(r + offsetof(BankRecord, base.handle))}, reinterpret_cast<u64>(&size))) >= 0) {
                const u64 data = BankMemory(static_cast<u32>(size));
                if (static_cast<s32>(CallA(At::SoundBankStateCopy, u64{R<u32>(r + offsetof(BankRecord, base.handle))}, data, size)) >= 0) {
                    W<u32>(r + offsetof(BankRecord, is_loaded), 1);
                    if (mgr_bank_loads.fetch_add(1, std::memory_order_relaxed) != 0) {
                        TLG_C_PATH("a17c_bank_swap", "second world bank load {:#x}", r); // the first load comes at start
                    }
                } else {
                    FreeBlock(data);
                }
            }
        }
        started = R<u32>(r + offsetof(BankRecord, is_started));
    }
    if (R<u32>(coming + offsetof(SoundBankItem, start_wanted)) != 0) {
        if (started == 0 && R<u32>(r + offsetof(BankRecord, is_loaded)) != 0 && R<u32>(r + offsetof(BankRecord, is_started)) == 0) {
            const u32 first = R<u32>(coming + offsetof(SoundBankItem, first_name));
            if (first != 0 && R<u32>(coming + offsetof(SoundBankItem, second_name)) != 0) {
                CallA(At::SoundLoadBankNamed, reinterpret_cast<u64>(NameText(first)));
                CallA(At::SoundLoadBankNamed, reinterpret_cast<u64>(NameText(R<u32>(coming + offsetof(SoundBankItem, second_name)))));
            } else {
                CallA(At::SoundBanksUpdate, u64{0});
                CallA(At::SoundBanksUpdate, u64{1});
            }
            W<u32>(r + offsetof(BankRecord, is_started), 1);
        }
    } else if (started != 0 && R<u32>(r + offsetof(BankRecord, is_started)) != 0) {
        StopBanks();
        W<u32>(r + offsetof(BankRecord, is_started), 0);
    }
}
/// New sound sources: list + 0x98 (next + 0x28; source + 0x38: data + 0x28, size + 0x30) opened by SoundOpenSource into a record (+ 0x50); list
/// + 0xd0 (next + 0x28) made into bank records (0x88 bytes, by MakeBankRecord, + 0x48).
void NewSources(u64 mgr) {
    for (u64 item = R<u64>(mgr + offsetof(SoundManager, banks)); item != 0; item = R<u64>(item + offsetof(SoundBankItem, next))) {
        const u64 source = R<u64>(item + offsetof(SoundBankItem, file));
        if (source == 0 || R<u64>(item + offsetof(SoundBankItem, record)) != 0) {
            continue;
        }
        const u64 o = NewRecord(sizeof(BankRecord), mgr + offsetof(SoundManager, bank_records), At::BankRecordFunctions);
        W<u64>(o + offsetof(BankRecord, is_loaded), 0);
        const u64 data = R<u64>(source + offsetof(SoundFile, data));
        if (data != 0 && R<u32>(source + offsetof(SoundFile, size)) != 0) {
            const s32 handle = static_cast<s32>(CallA(At::SoundOpenSource, data, u64{0}, u64{0}, u64{0}));
            W<s32>(o + offsetof(BankRecord, base.handle), handle);
            if (handle >= 0) {
                W<u64>(item + offsetof(SoundBankItem, record), o);
                continue;
            }
        }
        Drop(o);
    }
}
void NewBankRecords(u64 mgr) {
    for (u64 item = R<u64>(mgr + offsetof(SoundManager, voice_banks)); item != 0; item = R<u64>(item + offsetof(VoiceBankItem, next))) {
        const u64 source = R<u64>(item + offsetof(VoiceBankItem, file));
        if (source == 0 || R<u64>(item + offsetof(VoiceBankItem, record)) != 0) {
            continue;
        }
        const u64 o = NewRecord(sizeof(VoiceBankRecord), R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, sound_manager)) + offsetof(SoundManager, voice_bank_records), At::VoiceBankRecordFunctions);
        W<u32>(o + offsetof(VoiceBankRecord, users), 0);
        if (static_cast<u32>(CallA(At::MakeBankRecord, o, R<u64>(source + offsetof(SoundFile, data)), u64{R<u32>(source + offsetof(SoundFile, size))}, item + offsetof(VoiceBankItem, bank))) != 0) {
            W<u64>(item + offsetof(VoiceBankItem, record), o);
        } else {
            Drop(o);
        }
    }
}
/// A placement's matrix turned (item + 0x58 == 1): the engine's turn (MatrixFromAxisTurn, pi, axis PlacementTurnAxis) taken into the base frame
/// (PlacementBaseFrame), then applied to the object's rows. The engine's operation order kept.
void Turn(float* rows) {
    alignas(16) float base[16];
    std::memcpy(base, reinterpret_cast<const void*>(Global(At::PlacementBaseFrame)), sizeof(base));
    alignas(16) float turn[16];
    alignas(16) float axis[4];
    std::memcpy(axis, reinterpret_cast<const void*>(Global(At::PlacementTurnAxis)), sizeof(axis));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(At::MatrixFromAxisTurn))(reinterpret_cast<u64>(turn), reinterpret_cast<u64>(axis),
                                                                               R<float>(Global(At::Number3_14159)));
    const __m128 t0 = _mm_load_ps(turn), t1 = _mm_load_ps(turn + 4), t2 = _mm_load_ps(turn + 8), t3 = _mm_load_ps(turn + 12);
    __m128 m[4];
    for (int r = 0; r < 4; ++r) {
        const float* g = base + 4 * r;
        const __m128 a = _mm_add_ps(_mm_mul_ps(t0, _mm_set1_ps(g[0])), _mm_mul_ps(t1, _mm_set1_ps(g[1])));
        const __m128 b = _mm_add_ps(_mm_mul_ps(t2, _mm_set1_ps(g[2])), _mm_mul_ps(t3, _mm_set1_ps(g[3])));
        m[r] = _mm_add_ps(a, b);
    }
    for (int r = 0; r < 4; ++r) {
        const float* x = rows + 4 * r;
        const __m128 a = _mm_add_ps(_mm_mul_ps(m[0], _mm_set1_ps(x[0])), _mm_mul_ps(m[1], _mm_set1_ps(x[1])));
        const __m128 b = _mm_add_ps(_mm_mul_ps(m[2], _mm_set1_ps(x[2])), _mm_mul_ps(m[3], _mm_set1_ps(x[3])));
        _mm_storeu_ps(rows + 4 * r, _mm_add_ps(a, b));
    }
}
/// Sound placements (list + 0x28, next + 0x38; object + 0x28): the object's matrix (+ 0xb0), position (+ 0x120) and its physics body's
/// velocity (component of class ChainBodyClass, + 0x130) copied into the placement's record (+ 0x48, made on first use: 0x90 bytes).
void Placements(u64 mgr) {
    for (u64 item = R<u64>(mgr + offsetof(SoundManager, placements)); item != 0; item = R<u64>(item + offsetof(PlacementItem, next))) {
        alignas(16) float rows[16];
        std::memcpy(rows, reinterpret_cast<const void*>(Global(At::PlacementBaseFrame)), sizeof(rows));
        alignas(16) u8 position[16] = {}, velocity[16] = {};
        float level = 0.f;
        if (const u64 o = R<u64>(item + offsetof(PlacementItem, object)); o != 0) {
            AddRef(o);
            if ((R<u8>(o + offsetof(SceneNode, state_flags)) & 1) != 0) {
                const u64 wanted = R<u64>(Global(At::ChainBodyClass));
                CallA(At::ReaderLock, o + offsetof(SceneNode, component_lock));
                u64 body = 0;
                for (u32 i = 0; i < R<u32>(o + offsetof(SceneNode, components.count)) && body == 0; ++i) {
                    const u64 c = R<u64>(R<u64>(o + offsetof(SceneNode, components.data)) + 8ull * i);
                    for (u64 k = c != 0 ? R<u64>(c + offsetof(CountedObject, class_record)) : 0; k != 0; k = R<u64>(k)) {
                        if (k == wanted) {
                            body = c;
                            break;
                        }
                    }
                }
                std::atomic_ref<s32>(*reinterpret_cast<s32*>(o + offsetof(SceneNode, component_lock))).fetch_sub(1);
                if (body != 0) {
                    AddRef(body);
                    std::memcpy(velocity, reinterpret_cast<const void*>(body + offsetof(RigidBody, linear_velocity)), 16);
                }
                std::memcpy(rows, reinterpret_cast<const void*>(o + offsetof(SceneNode, world_to_local)), sizeof(rows));
                if (R<u32>(item + offsetof(PlacementItem, turned)) == 1) {
                    TLG_C_PATH("a17c_turned_placement", "placement item {:#x} turned", item);
                    Turn(rows);
                }
                std::memcpy(position, reinterpret_cast<const void*>(o + offsetof(SceneNode, position)), 16);
                level = R<float>(item + offsetof(PlacementItem, level));
                Release(body);
            }
            Release(o);
        }
        u64 record = R<u64>(item + offsetof(PlacementItem, record));
        if (record == 0) {
            record = NewRecord(sizeof(PlacementRecord), mgr + offsetof(SoundManager, placement_records), At::PlacementRecordFunctions);
            W<u64>(item + offsetof(PlacementItem, record), record);
        }
        std::memcpy(reinterpret_cast<void*>(record + offsetof(PlacementRecord, rows)), rows, sizeof(rows));
        std::memcpy(reinterpret_cast<void*>(record + offsetof(PlacementRecord, position)), position, 16);
        std::memcpy(reinterpret_cast<void*>(record + offsetof(PlacementRecord, velocity)), velocity, 16);
        W<u32>(record + offsetof(PlacementRecord, item_word), R<u32>(item + offsetof(PlacementItem, item_word)));
        W<float>(record + offsetof(PlacementRecord, level), level);
        mgr_placements.fetch_add(1, std::memory_order_relaxed);
    }
}
void Param(u64 mgr, u32 at, u64 name, auto value) {
    if (Differs(R<float>(mgr + at), value())) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::SetParam))(Global(name), value());
        W<float>(mgr + at, value());
    }
}
/// The listener (+ 0x160, else the world's camera + 0x2d8) after the sndx listener update (SoundUpdateListener on + 0x190; failed: that state
/// cleared): the scene name (+ 0x2fc; under water + 0x13c: the water scene UnderwaterSceneName), the sound mode 1-7 (+ 0x300) and eight parameters.
u64 Listener(u64 mgr) {
    u64 l = R<u64>(mgr + offsetof(SoundManager, listener));
    if (l == 0) {
        l = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) + offsetof(World, sound_listener));
    }
    if (static_cast<s32>(CallA(At::SoundUpdateListener, mgr + offsetof(SoundManager, listener_state))) < 0) {
        std::memset(reinterpret_cast<void*>(mgr + offsetof(SoundManager, listener_state)), 0, sizeof(ListenerState));
        return l;
    }
    if (l == 0 || R<u32>(mgr + offsetof(SoundManager, listener_state.usable)) == 0) {
        return l;
    }
    u32 scene;
    if (R<u32>(mgr + offsetof(SoundManager, under_water)) != 0) {
        scene = R<u32>(Global(At::UnderwaterSceneName));
        TLG_C_PATH("a17c_water_scene", "under water: scene {}", scene);
        if (scene != 0) {
            NameRefRaw(scene);
        }
    } else {
        // the engine's copy of the name: a reference on entry 0 too
        scene = R<u32>(l + offsetof(SoundListener, scene_name));
        NameRefRaw(scene);
        if (scene != 0) {
            NameRefRaw(scene);
            NameUnref(scene);
        }
    }
    if (R<u32>(mgr + offsetof(SoundManager, sent_scene)) != scene) {
        CallA(At::SetState, Global(At::TextScene), reinterpret_cast<u64>(NameText(scene)));
        if (R<u32>(mgr + offsetof(SoundManager, sent_scene)) != scene) {
            NameRefRaw(scene);
            if (const u32 old = R<u32>(mgr + offsetof(SoundManager, sent_scene)); old != 0) {
                NameUnref(old);
                W<u32>(mgr + offsetof(SoundManager, sent_scene), 0);
            }
            W<u32>(mgr + offsetof(SoundManager, sent_scene), scene);
        }
    }
    if (const u32 mode = R<u32>(l + offsetof(SoundListener, modes[0])); R<u32>(mgr + offsetof(SoundManager, sent_mode)) != mode) {
        static constexpr u64 modes[6] = {At::TextMode2, At::TextMode3, At::TextMode4, At::TextMode5, At::TextMode6, At::TextMode7}; // mode2 .. mode7
        CallA(At::SetState, Global(At::TextSoundMode), Global(mode - 2 <= 5 ? modes[mode - 2] : At::TextMode1));
        W<u32>(mgr + offsetof(SoundManager, sent_mode), mode);
    }
    const float one = R<float>(Global(At::Number1_31));
    Param(mgr, offsetof(SoundManager, sent_parameters[0]), At::TextSpell, [&] { return R<float>(l + offsetof(SoundListener, first_parameter)); });
    Param(mgr, offsetof(SoundManager, sent_parameters[1]), At::TextLift, [&] { return R<float>(l + offsetof(SoundListener, lift)); });                          // "lift"
    Param(mgr, offsetof(SoundManager, sent_parameters[2]), At::TextUnderwater, [&] { return R<u32>(mgr + offsetof(SoundManager, under_water)) != 0 ? one : 0.f; });       // "underwater"
    Param(mgr, offsetof(SoundManager, sent_parameters[3]), At::TextSlow, [&] { return one > R<float>(l + offsetof(SoundListener, time_scales[0])) ? one : 0.f; });       // "slow"
    Param(mgr, offsetof(SoundManager, sent_parameters[4]), At::TextWind, [&] { return R<float>(l + offsetof(SoundListener, wind)); });                          // "wind"
    Param(mgr, offsetof(SoundManager, sent_parameters[5]), At::TextWindAgainst, [&] { return R<float>(l + offsetof(SoundListener, wind_against)); });                          // "wind_against"
    Param(mgr, offsetof(SoundManager, sent_parameters[6]), At::TextPannerAngle, [&] { return R<float>(mgr + offsetof(SoundManager, panner_angle)); });                       // "panner_angle"
    Param(mgr, offsetof(SoundManager, sent_parameters[7]), At::TextPannerDistance, [&] { return R<float>(mgr + offsetof(SoundManager, panner_distance)); });                       // "panner_distance"
    NameUnref(scene);
    return l;
}
/// The one-shot voices (+ 0xf8, 0x20 bytes each: owner + 0, sound name + 8, gain + 0xc, voice record + 0x10), last first: started on the
/// owner's bank (by name SoundPlayNamed, else SoundPlayIndex), gain set (SoundSetVoiceVolume), removed once ended (state SoundVoiceState bits 0x180) or ownerless.
void Voices(u64 mgr, float one) {
    for (s32 i = R<s32>(mgr + offsetof(SoundManager, one_shot_voices.count)) - 1; i >= 0; --i) {
        const u64 e = R<u64>(mgr + offsetof(SoundManager, one_shot_voices.data)) + sizeof(OneShotVoice) * static_cast<u32>(i);
        if (const u64 owner = R<u64>(e); owner != 0) {
            const u64 bank = R<u64>(owner + offsetof(VoiceBankItem, record));
            if (bank == 0 || R<s32>(bank + offsetof(VoiceBankRecord, base.handle)) < 0) {
                continue;
            }
            u64 v = R<u64>(e + offsetof(OneShotVoice, voice));
            if (v == 0) {
                v = NewRecord(sizeof(VoiceRecord), mgr + offsetof(SoundManager, voice_records), At::VoiceRecordFunctions);
                W<u64>(v + offsetof(VoiceRecord, bank), bank);
                W<u64>(v + offsetof(VoiceRecord, play_id), 0xffffffffull);
                W<u32>(v + offsetof(VoiceRecord, flags), 0);
                W<u32>(bank + offsetof(VoiceBankRecord, users), R<u32>(bank + offsetof(VoiceBankRecord, users)) + 1);
                W<u32>(v + offsetof(VoiceRecord, play_word), 0xfffffffeu);
                W<u64>(e + offsetof(OneShotVoice, voice), v);
            }
            s32 handle = R<s32>(v + offsetof(VoiceRecord, base.handle));
            if (handle < 0) {
                const u32 name = R<u32>(e + offsetof(OneShotVoice, sound_name));
                const u64 bank_handle = R<u32>(bank + offsetof(VoiceBankRecord, base.handle));
                handle = static_cast<s32>(name != 0 ? CallA(At::SoundPlayNamed, bank_handle, reinterpret_cast<u64>(NameText(name)), u64{1})
                                                    : CallA(At::SoundPlayIndex, bank_handle, u64{0}, u64{1}));
                if (handle < 0) {
                    continue;
                }
                W<s32>(v + offsetof(VoiceRecord, base.handle), handle);
                W<u32>(v + offsetof(VoiceRecord, play_state), 2);
                W<u32>(v + offsetof(VoiceRecord, play_id), 0xffffffffu);
                W<u32>(v + offsetof(VoiceRecord, play_word), 0xfffffffeu);
                mgr_voices_started.fetch_add(1, std::memory_order_relaxed);
                TLG_C_PATH("a17c_one_shot_voice", "one-shot voice {:#x}", v);
            }
            W<u8>(v + offsetof(VoiceRecord, flags), R<u8>(v + offsetof(VoiceRecord, flags)) & 0xfe);
            const float g = R<float>(e + offsetof(OneShotVoice, gain));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::SoundSetVoiceVolume))(static_cast<u32>(handle), 0.f > g ? 0.f : (g >= one ? 1.f : g));
            if ((CallA(At::SoundVoiceState, u64{static_cast<u32>(handle)}) & 0x180) == 0) {
                continue;
            }
        }
        if (const u64 v = R<u64>(e + offsetof(OneShotVoice, voice)); v != 0) {
            Drop(v);
        }
        const u32 n = R<u32>(mgr + offsetof(SoundManager, one_shot_voices.count));
        if (n - 1 > static_cast<u32>(i)) {
            const u64 data = R<u64>(mgr + offsetof(SoundManager, one_shot_voices.data));
            CallA(At::OneShotVoiceMove, data + sizeof(OneShotVoice) * static_cast<u32>(i), data + sizeof(OneShotVoice) * (n - 1));
        }
        CallA(At::OneShotVoicesDropEnd, R<u64>(mgr + offsetof(SoundManager, one_shot_voices.data)), u64{R<u32>(mgr + offsetof(SoundManager, one_shot_voices.count)) - 1});
        W<u32>(mgr + offsetof(SoundManager, one_shot_voices.count), R<u32>(mgr + offsetof(SoundManager, one_shot_voices.count)) - 1);
        mgr_voices_ended.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

u64 PS4_SYSV_ABI SoundManagerPre(u64, u64, u64, u64, u64, u64, u64, u64) {
    const u64 app = R<u64>(Global(At::App));
    const u64 mgr = R<u64>(app + offsetof(GameApp, sound_manager));
    if (mgr == 0 || NativeGuest::Vcall(mgr, offsetof(SoundManagerFunctions, before_tick)) != Global(At::SoundManagerPreMethod)) {
        return 0;
    }
    mgr_runs.fetch_add(1, std::memory_order_relaxed);
    CallA(At::SoundManagerHousekeeping, mgr); // the manager's own housekeeping (its lock + 8, list + 0x58); takes the manager although the decompile shows none
    Sweep(mgr);
    const float dt = R<float>(app + offsetof(GameApp, scaled_step));
    NewSources(mgr);
    Banks(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    NewBankRecords(mgr);
    Placements(mgr);
    const u64 listener = Listener(mgr);
    // the fades: + 0x134 toward its side (+ 0x131 / + 0x130 up, else down), 0 .. 0.1; + 0x2ec down while the listener is slow (+ 0x5c under
    // 0.99), else up, 0 .. 1 (no listener: 1); + 0x2f0 twice as fast, down while vtable + 0x70 says so, 0.3 .. 1
    const float step = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, raw_frame_time));
    const float one = R<float>(Global(At::Number1_31));
    {
        const float x = R<float>(mgr + offsetof(SoundManager, short_fade));
        const float t = R<u8>(mgr + offsetof(SoundManager, raise_requests[1])) != 0 || R<u8>(mgr + offsetof(SoundManager, raise_requests[0])) != 0 ? x + step : x - step;
        W<float>(mgr + offsetof(SoundManager, short_fade), Clamp(t, R<float>(Global(At::Number0_1_6)), 0.1f, 0.f, 0.f));
    }
    if (listener != 0) {
        const float signed_step = R<float>(Global(At::Number0_99)) > R<float>(listener + offsetof(SoundListener, time_scales[0])) ? -step : step;
        W<float>(mgr + offsetof(SoundManager, slow_fade), Clamp(signed_step + R<float>(mgr + offsetof(SoundManager, slow_fade)), one, 1.f, 0.f, 0.f));
    } else {
        W<float>(mgr + offsetof(SoundManager, slow_fade), 1.f);
    }
    {
        float twice = step + step;
        if (static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(mgr, offsetof(SoundManagerFunctions, runs_backwards)))(mgr)) != 0) {
            twice = -twice;
        }
        W<float>(mgr + offsetof(SoundManager, fast_fade), Clamp(twice + R<float>(mgr + offsetof(SoundManager, fast_fade)), one, 1.f, R<float>(Global(At::Number0_3_4)), 0.3f));
    }
    // the manager's tickers (+ 0x60, next + 0x38): their own step, then the manager's hook (+ 0x2e0) or its default (SoundManagerStep)
    for (u64 t = R<u64>(mgr + offsetof(SoundManager, tickers)); t != 0; t = R<u64>(t + offsetof(SoundTicker, next))) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(t, offsetof(SoundTickerFunctions, tick)))(t, R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step)));
        if (const u64 hook = R<u64>(mgr + offsetof(SoundManager, ticker_hook)); hook != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(hook)(t, dt);
        } else {
            CallA(At::SoundManagerStep, mgr, t);
        }
    }
    if (const u8 on = R<u8>(mgr + offsetof(SoundManager, raise_requests[1])) != 0 || R<u8>(mgr + offsetof(SoundManager, raise_requests[0])) != 0; R<u8>(mgr + offsetof(SoundManager, raise_on)) != on) {
        W<u8>(mgr + offsetof(SoundManager, raise_on), on);
    }
    Voices(mgr, one);
    const float master = R<float>(mgr + offsetof(SoundManager, master_volume));
    reinterpret_cast<void(PS4_SYSV_ABI*)(float)>(Global(At::SoundSetMasterVolume))(0.f > master ? 0.f : (master >= one ? 1.f : master));
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SoundManagerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    const u64 app = R<u64>(Global(At::App));
    const u64 mgr = R<u64>(app + offsetof(GameApp, sound_manager));
    if (mgr == 0 || NativeGuest::Vcall(mgr, offsetof(SoundManagerFunctions, tick)) != Global(At::SoundManagerTickMethod)) {
        return 0;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(float)>(Global(At::SoundDriverUpdate))(R<float>(app + offsetof(GameApp, raw_frame_time)));
    return 1ull << 63;
}

nlohmann::json TaskReport() {
    nlohmann::json out = {{"runs", task_runs.load()}, {"emitters", task_emitters.load()}, {"events", task_events.load()},
                          {"sub", {{"runs", sub_runs.load()}, {"rays", sub_rays.load()}, {"impacts", sub_impacts.load()}}}};
    if (const u64 app = R<u64>(Global(At::App)); app != 0 && R<u64>(app + offsetof(GameApp, sound_manager)) != 0) {
        const u64 vt = R<u64>(R<u64>(app + offsetof(GameApp, sound_manager)));
        out["manager_vtable"] = fmt::format("{:x}", Binding::GameAddressOf(vt));
        out["manager_pre"] = fmt::format("{:x}", Binding::GameAddressOf(NativeGuest::TableSlot(vt, offsetof(SoundManagerFunctions, before_tick))));
        out["manager_tick"] = fmt::format("{:x}", Binding::GameAddressOf(NativeGuest::TableSlot(vt, offsetof(SoundManagerFunctions, tick))));
        // the manager's state
        const u64 mgr = R<u64>(app + offsetof(GameApp, sound_manager));
        auto count = [](u64 head) {
            u32 n = 0;
            for (u64 o = R<u64>(head); o != 0 && n < 100000; o = R<u64>(o + offsetof(ManagerRecord, next))) {
                ++n;
            }
            return n;
        };
        out["manager"] = {{"runs", mgr_runs.load()}, {"placements", mgr_placements.load()}, {"voices_started", mgr_voices_started.load()},
                          {"voices_ended", mgr_voices_ended.load()}, {"bank_loads", mgr_bank_loads.load()}, {"voices_live", R<u32>(mgr + offsetof(SoundManager, one_shot_voices.count))},
                          {"records", {count(mgr + offsetof(SoundManager, bank_records)), count(mgr + offsetof(SoundManager, voice_bank_records)), count(mgr + offsetof(SoundManager, voice_records)), count(mgr + offsetof(SoundManager, placement_records))}},
                          {"scene", R<u32>(mgr + offsetof(SoundManager, sent_scene)) != 0 ? NameText(R<u32>(mgr + offsetof(SoundManager, sent_scene))) : ""}, {"mode", R<u32>(mgr + offsetof(SoundManager, sent_mode))},
                          {"params", {R<float>(mgr + offsetof(SoundManager, sent_parameters[0])), R<float>(mgr + offsetof(SoundManager, sent_parameters[1])), R<float>(mgr + offsetof(SoundManager, sent_parameters[2])), R<float>(mgr + offsetof(SoundManager, sent_parameters[3])),
                                      R<float>(mgr + offsetof(SoundManager, sent_parameters[4])), R<float>(mgr + offsetof(SoundManager, sent_parameters[5])), R<float>(mgr + offsetof(SoundManager, sent_parameters[6])), R<float>(mgr + offsetof(SoundManager, sent_parameters[7]))}},
                          {"fades", {R<float>(mgr + offsetof(SoundManager, short_fade)), R<float>(mgr + offsetof(SoundManager, slow_fade)), R<float>(mgr + offsetof(SoundManager, fast_fade))}}};
    }
    // what the task keeps
    if (const u64 task = last_task.load(); task != 0) {
        nlohmann::json pools = nlohmann::json::array();
        for (const u32 base : {u32{offsetof(Binding::SoundTask, pools[3])}, u32{offsetof(Binding::SoundTask, pools[4])}, u32{offsetof(Binding::SoundTask, pools[0])}, u32{offsetof(Binding::SoundTask, pools[5])}, u32{offsetof(Binding::SoundTask, pools[2])}, u32{offsetof(Binding::SoundTask, pools[1])}}) {
            pools.push_back(R<u32>(task + base + offsetof(SoundPool, live_count)));
        }
        out["pools_live"] = pools;
        out["voices"] = R<u32>(task + offsetof(Binding::SoundTask, voices.count));
        out["active_emitters"] = R<u32>(task + offsetof(Binding::SoundTask, emitters.count));
        out["nearby"] = R<u32>(R<u64>(Global(At::SoundTaskObject)) + offsetof(Binding::SoundTask, nearby.count));
        // (no thread check here: the report runs on the debug server's thread)
        const u64 named = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * R<u32>(Global(At::TricoSoundRecordName)) + offsetof(NameEntry, object));
        u64 record = 0;
        for (u64 c = named != 0 ? R<u64>(named + offsetof(SceneNode, class_record)) : 0; c != 0 && R<u64>(Global(At::SoundRecordClass)) != 0; c = R<u64>(c)) {
            if (c == R<u64>(Global(At::SoundRecordClass))) {
                record = named;
                break;
            }
        }
        if (record != 0) {
            out["tail_hits"] = R<u32>(record + offsetof(SoundState, tail_hits));
            out["tail_mean"] = R<float>(record + offsetof(SoundState, tail_distance));
            out["camera_mode"] = R<s32>(record + offsetof(SoundState, camera_mode));
            out["wet_boy"] = R<float>(record + offsetof(SoundState, boy_wet));
            out["wet_trico"] = R<float>(record + offsetof(SoundState, trico_wet));
        }
    }
    return out;
}

} // namespace Core::NativeSound
