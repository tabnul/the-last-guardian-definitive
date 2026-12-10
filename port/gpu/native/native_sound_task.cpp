// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17c: the per-frame sound task "soundtask" (ghidra 0x01ad77e0) done by our code. Written from the engine's code read in
// Ghidra (asm and decompile read side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_SOUND=1 (or TLG_SOUND_OFF=task).

#include "native/native_intrin.h"

#include <xmmintrin.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_c_path.h"
#include "native/native_draw.h"
#include "native/native_sound.h"

namespace Core::NativeSound {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
template <class... A>
u64 CallA(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}
/// TLG_LEGACY_ENGINE_CALL_ARGS=1: the game calls of this file without the arguments the game function reads (the state before 2026-12-10, argument audit).
bool OldCallArgs() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_CALL_ARGS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool TaskOff() {
    static const bool off = [] {
        const char* legacy = std::getenv("TLG_LEGACY_ENGINE_SOUND");
        const char* parts = std::getenv("TLG_SOUND_OFF");
        return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, "task") != nullptr);
    }();
    return off;
}

constexpr u64 App = 0x069a1b40, AllocatorTable = 0x069ac2c0, NameTable = 0x02716230, DeferredDelete = 0x01cd54c0, NameFree = 0x01e45a60,
              NameHash = 0x01e45080, NameIntern = 0x01e45240, LibcFree = 0x024bdc08, PthreadSelf = 0x024bdbd8, MutexLock = 0x024bdbf8,
              MutexUnlock = 0x024bdbb8, PopEvent = 0x013c8d70;

std::atomic<u64> task_runs{0}, task_emitters{0}, task_events{0}, last_task{0}, sub_runs{0}, sub_rays{0}, sub_impacts{0};

const char* NameText(u32 id) {
    return reinterpret_cast<const char*>(R<u64>(Global(NameTable) + 0x20ull * id));
}
u64 Allocator(u32 index) {
    return R<u64>(Global(AllocatorTable) + 8ull * index);
}
u64 Vcall(u64 object, u32 slot) {
    return R<u64>(R<u64>(object) + slot);
}

/// A counted engine object's reference dropped (the last one destroys it, vtable + 0x10, on a thread that may; else the deferred delete).
void Release(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, 0x10))(object);
    } else {
        CallA(DeferredDelete, object);
    }
}
void AddRef(u64 object) {
    if (object != 0 && R<u32>(object + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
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
    if (id != 0 && std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTable) + 0x20ull * id + 0x10)).fetch_sub(1) == 1) {
        CallA(NameFree, u64{id});
    }
}
u32 Intern(const char* text, u32 length, u32 counted) {
    const u64 hash = CallA(NameHash, reinterpret_cast<u64>(text));
    return static_cast<u32>(CallA(NameIntern, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{length}, u64{counted}));
}
/// An engine allocator block freed: blocks with the engine header (kind 10) go back to their allocator, others to the C library.
void FreeBlock(u64 data) {
    if (data == 0) {
        return;
    }
    const u32 header = R<u32>(data - 0x10);
    const u64 owner = (header & 0xff) == 10 ? Allocator(header >> 16) : 0;
    if (owner != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(owner, 0x30))(owner, data, 1);
    } else {
        W<u8>(data - 0x10, static_cast<u8>(header) | 0x80);
        CallA(LibcFree, data - 0x10);
    }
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
    const u64 a = R<u64>(GuestTcb() - 0x40);
    return a != 0 ? R<u32>(a + 0x18) : 0;
}
/// New memory for an array of `bytes`: the owner of the old block (header kind 10, index in its upper half; none = the engine faults the same
/// way) reallocates, else the array's allocator allocates. `flag` is the 5th / 4th argument both pass.
u64 ArrayMemory(u64 array_at, u64 bytes) {
    const u64 old = R<u64>(array_at);
    if (old == 0) {
        const u64 a = Allocator(R<u32>(array_at + 0x10));
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, 8, 1);
    }
    const u32 header = R<u32>(old - 0x10);
    const u64 a = (header & 0xff) == 10 ? Allocator(header >> 16) : 0;
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, old, bytes, 8, 1);
}
/// The array's count to 0 and its memory dropped to nothing (the engine's "clear and shrink").
void ArrayClearShrink(u64 array_at) {
    W<u32>(array_at + 8, 0);
    if (R<u32>(array_at + 0xc) != 0) {
        W<u32>(array_at + 0xc, 0);
        W<u64>(array_at, ArrayMemory(array_at, 0));
    }
}
/// Room for one more element of `size` bytes; returns the new element's address. Growth: count + min(count / 2 + 1, `step_cap`), at most
/// 0x1fffffff.
u64 ArrayPushSlot(u64 array_at, u32 size, u32 step_cap) {
    const u32 index = R<u32>(array_at + 8);
    const u32 count = index + 1;
    W<u32>(array_at + 8, count);
    if (count > R<u32>(array_at + 0xc)) {
        u32 step = (count >> 1) + 1;
        step = step < step_cap ? step : step_cap;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(array_at + 0xc, capacity);
        W<u64>(array_at, ArrayMemory(array_at, u64{capacity} * size));
    }
    return R<u64>(array_at) + u64{index} * size;
}
/// The engine's spin lock on an array (+ 0x14): 0 -> 1, else 100 us waits.
void ArrayLock(u64 array_at) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(array_at + 0x14));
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
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(array_at + 0x14)).compare_exchange_strong(held, 0);
}
/// An object of class `global` (its class chain + 0x18) behind a name, if it is a finished resource (+ 0x16 bit 2) or this is a loading thread.
u64 NamedObjectOf(u32 name, u64 class_global) {
    const u64 wanted = R<u64>(Global(class_global));
    if (wanted == 0) {
        return 0;
    }
    const u64 object = R<u64>(Global(NameTable) + 0x20ull * name + 0x18);
    if (object == 0 || ((R<u16>(object + 0x16) & 4) == 0 && (R<u8>(GuestTcb() - 0x38) & 1) == 0)) {
        return 0;
    }
    for (u64 c = R<u64>(object + 0x18); c != 0; c = R<u64>(c)) {
        if (c == wanted) {
            return object;
        }
    }
    return 0;
}

// ---- part 1: the listener and the emitters near it ----

void ListenerAndNearby(u64 listener) {
    const u64 cfg = R<u64>(Global(0x06832568));
    W<u32>(listener + 0x5c, R<u32>(cfg + 0x140));
    W<u32>(listener + 0x60, R<u32>(cfg + 0x144));
    for (u32 k = 0; k < 4; ++k) {
        W<u32>(listener + 0x64 + 4 * k, R<u32>(R<u64>(cfg + 0x100) + 0x4c + 4 * k));
    }
    const u64 scratch = R<u64>(Global(0x06890aa8)) + 0x5c00; // {object, gain, loudness} records
    const u64 camera = R<u64>(listener + 0x28);
    if (camera == 0) {
        ArrayClearShrink(scratch);
        return;
    }
    // the world query (0x01d89d30 with the gather callback 0x01af8b00) fills the objects near the camera and their weights
    alignas(16) Array objects{0, 0, 0, ThreadAllocatorIndex(), 0};
    alignas(16) Array weights{0, 0, 0, ThreadAllocatorIndex(), 0};
    struct Query {
        u64 position[2];
        u64 objects;
        u64 weights;
        u32 count;
        u32 pad;
    };
    alignas(16) Query q{{R<u64>(camera + 0x120), R<u64>(camera + 0x128)}, reinterpret_cast<u64>(&objects), reinterpret_cast<u64>(&weights), 0, 0};
    CallA(0x01d89d30, R<u64>(Global(0x06890c68)), Global(0x01af8b00), reinterpret_cast<u64>(&q));
    const u32 n = q.count;
    ArrayClearShrink(scratch);
    for (u32 i = 0; i < n; ++i) {
        const u64 o = R<u64>(objects.data + 8ull * i);
        if ((R<u8>(o + 0x580) & 2) == 0) {
            continue;
        }
        const float level = reinterpret_cast<float(PS4_SYSV_ABI*)(u64)>(Vcall(o, 0x150))(o);
        const float gain = level * R<float>(weights.data + 4ull * i);
        const float loudness = R<float>(o + 0x134) * R<float>(o + 0x130) * R<float>(o + 0x138);
        const u64 at = ArrayPushSlot(scratch, 0x10, 0x40000);
        W<u64>(at, o);
        W<float>(at + 8, gain);
        W<float>(at + 0xc, loudness);
        task_emitters.fetch_add(1, std::memory_order_relaxed);
    }
    // loudest first (the engine's exchange sort)
    for (u32 i = 0; R<u32>(scratch + 8) >= 2 && i + 1 < R<u32>(scratch + 8); ++i) {
        for (u32 j = i + 1; j < R<u32>(scratch + 8); ++j) {
            const u64 a = R<u64>(scratch) + 0x10ull * i, b = R<u64>(scratch) + 0x10ull * j;
            if (R<float>(a + 0xc) < R<float>(b + 0xc)) {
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
    const u64 active = task + 0x340, adds = task + 0x358, removes = task + 0x370;
    ArrayLock(active);
    ArrayLock(adds);
    ArrayLock(removes);
    for (u32 i = 0; i < R<u32>(active + 8); ++i) {
        const u64 slot = task + 0xb0ull * i;
        const float f = R<float>(slot + 0x3c0);
        const u64 ref = slot + 0x428;
        const u64 emitter = R<u64>(R<u64>(active) + 8ull * i);
        u32 flags = R<u32>(emitter + 0x25c);
        if (0.0f > f || f > R<float>(Global(0x024f0528)) || R<u64>(ref) == 0 || R<u32>(R<u64>(ref) + 0x30) == 0) {
            flags |= 4;
        } else {
            flags &= ~4u;
        }
        W<u32>(emitter + 0x25c, flags);
        W<float>(slot + 0x3c0, -1.0f);
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(ref)).exchange(0);
        Release(old);
        W<u64>(slot + 0x410, 0);
        W<u32>(slot + 0x3c4, 0xffffffffu);
        W<u64>(slot + 0x430, 0);
        if (i + 1 == 0x80) {
            break;
        }
    }
    for (u32 r = 0; r < R<u32>(removes + 8); ++r) {
        const u64 gone = R<u64>(R<u64>(removes) + 8ull * r);
        const u32 count = R<u32>(active + 8);
        for (u32 i = 0; i < count; ++i) {
            if (R<u64>(R<u64>(active) + 8ull * i) != gone) {
                continue;
            }
            if (gone != 0) {
                W<u64>(R<u64>(active) + 8ull * i, 0);
                Release(gone);
            }
            std::memmove(reinterpret_cast<void*>(R<u64>(active) + 8ull * i), reinterpret_cast<void*>(R<u64>(active) + 8ull * i + 8),
                         8ull * (R<u32>(active + 8) - i - 1));
            W<u32>(active + 8, R<u32>(active + 8) - 1);
            break;
        }
    }
    for (u32 a = 0; a < R<u32>(adds + 8); ++a) {
        const u64 emitter = R<u64>(R<u64>(adds) + 8ull * a);
        const u64 at = ArrayPushSlot(active, 8, 0x80000);
        W<u64>(at, emitter);
        AddRef(emitter);
    }
    for (u32 r = 0; r < R<u32>(removes + 8); ++r) {
        const u64 at = R<u64>(removes) + 8ull * r;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    W<u32>(removes + 8, 0);
    for (u32 a = 0; a < R<u32>(adds + 8); ++a) {
        const u64 at = R<u64>(adds) + 8ull * a;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    W<u32>(adds + 8, 0);
    // each active emitter's slot gets its position and the listener camera's (16 bytes each, + 0x120)
    const u32 count = R<u32>(active + 8);
    const u64 camera_pos = R<u64>(listener + 0x28) + 0x120;
    for (u32 i = 0; i < count && i < 0x80; ++i) {
        const u64 slot = task + 0x390 + 0xb0ull * i;
        std::memcpy(reinterpret_cast<void*>(slot), reinterpret_cast<void*>(R<u64>(R<u64>(active) + 8ull * i) + 0x120), 16);
        std::memcpy(reinterpret_cast<void*>(slot + 0x10), reinterpret_cast<void*>(camera_pos), 16);
    }
    // a job for the occlusion rays (13, 0x30 bytes: vtable 0x026d0f88, the slots, their count, the ray settings 0x0251e080) on the app's job list
    const u64 jobs = R<u64>(R<u64>(Global(App)) + 0xb0);
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(jobs + 0x350) != self) {
        CallA(MutexLock, jobs + 0x348);
        W<u64>(jobs + 0x350, self);
    }
    W<s32>(jobs + 0x358, R<s32>(jobs + 0x358) + 1);
    const u32 used = R<u32>(jobs + 0x390);
    if (used + 0x30 < R<u32>(jobs + 0x394)) {
        const u64 job = R<u64>(jobs + 0x388) + used;
        W<u64>(job, Global(0x026d0f88));
        W<u64>(job + 8, 0x300000000dull);
        W<u64>(job + 0x10, task + 0x390);
        W<u32>(job + 0x18, count < 0x80 ? count : 0x80);
        std::memcpy(reinterpret_cast<void*>(job + 0x1c), reinterpret_cast<void*>(Global(0x0251e080)), 16);
        W<u32>(jobs + 0x390, used + 0x30);
    }
    W<s32>(jobs + 0x358, R<s32>(jobs + 0x358) - 1);
    if (R<s32>(jobs + 0x358) == 0) {
        W<u64>(jobs + 0x350, 0);
        CallA(MutexUnlock, jobs + 0x348);
    }
    ArrayUnlock(removes);
    ArrayUnlock(adds);
    ArrayUnlock(active);
}


// ---- part 3: Trico's tail (the "Condor" object's bones jt_Tail_12 / 16 / 20 / End) ----

const char* const kTailBones[4] = {"jt_Tail_12", "jt_Tail_16", "jt_Tail_20", "jt_Tail_End"};

/// A bone of `object` by name (the world's read lock held around it): skeleton objects (class 0x069ae2e0) look in their skeleton (0x01d73040:
/// linear list + 0x238 / + 0x240, or the 64-bucket hash + 0x260 when + 0x478 is set), others in their part list (+ 0x40 / + 0x48, name at
/// + 0x210). Not found: the object itself.
u64 FindBone(u64 object, const char* name) {
    const u32 id = Intern(name, static_cast<u32>(std::strlen(name)), 1);
    if (id == 0) {
        return object;
    }
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    if (CallA(PthreadSelf) != R<u64>(world + 0x248)) {
        CallA(0x0120d030, world + 0x23c);
    }
    u64 found = object;
    if (R<u64>(object + 0x18) == R<u64>(Global(0x069ae2e0))) {
        if (const u64 skeleton = CallA(0x01d73040, object); skeleton != 0) {
            s32 index = -1;
            if (R<u32>(skeleton + 0x478) == 0) {
                for (u32 i = 0; i < R<u32>(skeleton + 0x240); ++i) {
                    if (R<u32>(R<u64>(R<u64>(skeleton + 0x238) + 8ull * i) + 0x210) == id) {
                        index = static_cast<s16>(i);
                        break;
                    }
                }
            } else {
                for (u64 node = R<u64>(skeleton + 0x260 + 8ull * (id & 0x3f)); node != 0; node = R<u64>(node + 0x10)) {
                    if (R<u32>(node) == id && R<u32>(node + 4) == id) {
                        index = static_cast<s16>(R<u16>(node + 8));
                        break;
                    }
                }
            }
            if (index >= 0) {
                found = R<u64>(R<u64>(skeleton + 0x238) + 8ull * index);
            }
        }
    } else {
        for (u32 i = 0; i < R<u32>(object + 0x48); ++i) {
            const u64 part = R<u64>(R<u64>(object + 0x40) + 8ull * i);
            if (R<u32>(part + 0x210) == id) {
                found = part;
                break;
            }
        }
    }
    if (CallA(PthreadSelf) != R<u64>(world + 0x248)) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + 0x23c)).fetch_sub(1);
    }
    NameUnref(id);
    return found;
}

/// The engine's square root by reciprocal estimate (rsqrtss and one Newton step, 0 for 0).
float EngineSqrt(float x) {
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
    const float y = (r * r * x + R<float>(Global(0x024f052c))) * (r * R<float>(Global(0x024f0530)) * x);
    return x == 0.0f ? 0.0f : y;
}

/// Queue a 13 job (occlusion rays) on the app's job list: `slots`, and either (count, 16 setting bytes) or (16 setting bytes, 0).
void PushRayJob(u64 slots, bool with_count, u32 count, u64 settings) {
    const u64 jobs = R<u64>(R<u64>(Global(App)) + 0xb0);
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(jobs + 0x350) != self) {
        CallA(MutexLock, jobs + 0x348);
        W<u64>(jobs + 0x350, self);
    }
    W<s32>(jobs + 0x358, R<s32>(jobs + 0x358) + 1);
    const u32 used = R<u32>(jobs + 0x390);
    if (used + 0x30 < R<u32>(jobs + 0x394)) {
        const u64 job = R<u64>(jobs + 0x388) + used;
        W<u64>(job + 8, 0x300000000dull);
        W<u64>(job, Global(0x026d0f88));
        W<u64>(job + 0x10, slots);
        if (with_count) {
            W<u32>(job + 0x18, count);
            std::memcpy(reinterpret_cast<void*>(job + 0x1c), reinterpret_cast<void*>(Global(settings)), 16);
        } else {
            std::memcpy(reinterpret_cast<void*>(job + 0x18), reinterpret_cast<void*>(Global(settings)), 16);
            W<u32>(job + 0x28, 0);
        }
        W<u32>(jobs + 0x390, used + 0x30);
    }
    W<s32>(jobs + 0x358, R<s32>(jobs + 0x358) - 1);
    if (R<s32>(jobs + 0x358) == 0) {
        W<u64>(jobs + 0x350, 0);
        CallA(MutexUnlock, jobs + 0x348);
    }
}

/// The tail: last frame's ray results for the 4 tail slots (task + 0x5c50 + 0xb0 * i, valid in [0, 1] with a live ray) give Trico's sound
/// record (the object named by 0x06890ab8 of class 0x06886668) the mean distance from the bones and the hit count, passed on to the sound
/// system (app + 0x100, vtable + 0xa0, + 0xb0); then this frame's tail bone positions and the rays from them are queued.
void Tail(u64 task, u64 condor) {
    const u64 record = NamedObjectOf(R<u32>(Global(0x06890ab8)), 0x06886668);
    if (record != 0) {
        float sum = 0.0f, hits = 0.0f;
        for (u32 i = 0; i < 4; ++i) {
            const u64 slot = task + 0xb0ull * i;
            const float f = R<float>(slot + 0x5c50);
            const u64 ref = slot + 0x5cb8;
            if (!(0.0f > f) && !(f > R<float>(Global(0x024f0528))) && R<u64>(ref) != 0 && R<u32>(R<u64>(ref) + 0x30) != 0) {
                const u64 bone = FindBone(condor, kTailBones[i]);
                const u64 at = task + 0x5ee0 + 0x10ull * i;
                const float dx = R<float>(at) - R<float>(bone + 0x120);
                const float dy = R<float>(at + 4) - R<float>(bone + 0x124);
                const float dz = R<float>(at + 8) - R<float>(bone + 0x128);
                sum = EngineSqrt(dx * dx + dy * dy + dz * dz) + sum;
                hits = hits + R<float>(Global(0x024f0528));
            }
            W<float>(slot + 0x5c50, -1.0f);
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(ref)).exchange(0));
            W<u64>(slot + 0x5ca0, 0);
            W<u32>(slot + 0x5c54, 0xffffffffu);
            W<u64>(slot + 0x5cc0, 0);
        }
        float mean = 0.0f;
        if (hits > 0.0f) {
            mean = sum / hits;
        }
        W<u32>(record + 0x11c, static_cast<u32>(static_cast<s64>(hits)));
        W<float>(record + 0x120, mean);
        const u64 sound = R<u64>(R<u64>(Global(App)) + 0x100);
        // Slot 0xa0 takes the hit count (an int in esi: 0x01e3c600 stores it as a float), as the game passes it (0x01ad9225 vcvttss2si rsi).
        // LEGACY(TLG_LEGACY_ENGINE_CALL_ARGS): =1 passes only the object (the callee then stores whatever esi holds).
        if (OldCallArgs()) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(sound, 0xa0))(sound);
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(sound, 0xa0))(sound, static_cast<u64>(static_cast<s64>(hits)));
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(sound, 0xb0))(sound, mean);
    }
    for (u32 i = 0; i < 4; ++i) {
        const u64 bone = FindBone(condor, kTailBones[i]);
        const u64 at = task + 0x5ee0 + 0x10ull * i, slot = task + 0x5c20 + 0xb0ull * i;
        std::memcpy(reinterpret_cast<void*>(at), reinterpret_cast<void*>(bone + 0x120), 16);
        std::memcpy(reinterpret_cast<void*>(slot), reinterpret_cast<void*>(bone + 0x120), 16);
        W<u32>(slot + 0x10, R<u32>(at));
        W<float>(slot + 0x14, R<float>(Global(0x024f0534)) + R<float>(at + 4));
        W<u64>(slot + 0x18, R<u64>(at + 8));
    }
    PushRayJob(task + 0x5c20, false, 0, 0x0251e090);
}

// ---- part 4: Trico's wetness (the sound record's 9 channels) and the "leave the water" events ----

float MaxSS(float a, float b) {
    return a > b ? a : b; // maxss: the second operand on equal or unordered
}
/// A sound event (0x18 bytes, vtable 0x026cfa80, counted names + 0xc / + 0x10 / + 0x14) sent to the event system (app + 0xd0, 0x01d2c2b0);
/// made with the first allocator as the thread's; an event nobody kept is deleted (vtable + 8).
void SendEvent(u32 a, u32 b, u32 c) {
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(tcb - 0x40);
    const u64 first = R<u64>(Global(AllocatorTable));
    if (saved == 0) {
        saved = first;
        W<u64>(tcb - 0x40, first);
    }
    W<u64>(tcb - 0x40, first);
    const u64 event = CallA(0x024bd918, u64{0x18});
    W<u32>(event + 8, 0);
    W<u64>(event, Global(0x026cfa80));
    const u32 names[3] = {a, b, c};
    for (u32 k = 0; k < 3; ++k) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTable) + 0x20ull * names[k] + 0x10)).fetch_add(1);
        W<u32>(event + 0xc + 4 * k, names[k]);
    }
    CallA(0x01d2c2b0, R<u64>(R<u64>(Global(App)) + 0xd0), event);
    if (R<u32>(event + 8) == 0 || R<u32>(event + 8) == 0xdeadc0deu) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(event, 8))(event);
    }
    W<u64>(tcb - 0x40, saved);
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
        const float f = R<float>(record + fade) - dt * R<float>(fader + 0x1c8);
        W<float>(record + fade, f);
        if (f < 0.0f) {
            W<float>(record + fade, 0.0f);
        }
    }
}
/// One wetness channel: on (`on`), its level follows its source (+ 0xa4); off, it is 0. A fade object (`fader_at`) drives the fade.
void Channel(u64 record, bool on, u64 source, u32 level, u32 fade, u32 fader_at, float dt) {
    if (on) {
        if (source == 0) {
            return;
        }
        const float now = R<float>(source + 0xa4);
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
    const u64 record = NamedObjectOf(R<u32>(Global(0x06890ab8)), 0x06886668);
    if (record == 0) {
        return;
    }
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    const float threshold = R<float>(Global(0x024f0538)); // 0.7
    static const u32 leave = Intern("Wet.Water.leave", 15, 0), player = Intern("Player", 6, 0), condor = Intern("Condor", 6, 0);
    const bool idle = R<u32>(record + 0x64) != 0;
    // 0, 1: the boy's two contact channels
    Channel(record, !idle && R<u32>(record + 0x68) != 0, R<u64>(record + 0x90), 0x78, 0xa8, 0xa0, dt);
    Channel(record, !idle && R<u32>(record + 0x6c) != 0, R<u64>(record + 0x98), 0x7c, 0xac, 0xa0, dt);
    // 2: the boy wet at all; leaving the water with the fade low sends "Wet.Water.leave" for the player
    {
        const float before = R<float>(record + 0x80);
        const float now = MaxSS(R<float>(record + 0x78), R<float>(record + 0x7c));
        W<float>(record + 0x80, now);
        if (const u64 fader = R<u64>(record + 0xa0); fader != 0) {
            if (0.0f < before) {
                if (now <= 0.0f) {
                    if (R<float>(record + 0xb0) < threshold) {
                        SendEvent(leave, player, 0);
                    }
                    W<float>(record + 0xb0, 1.0f);
                } else {
                    W<float>(record + 0xb0, 0.0f);
                }
            } else {
                Fade(record, 0xb0, fader, dt, false, false, false);
            }
        }
    }
    // 3: a plain level
    if (idle || R<u64>(record + 0x88) == 0) {
        W<u32>(record + 0x74, 0);
    } else {
        W<u32>(record + 0x74, R<u32>(R<u64>(record + 0x88) + 0xa4));
    }
    // 4-7: Trico's four contact channels (fade object + 0x100)
    for (u32 k = 0; k < 4; ++k) {
        Channel(record, R<u32>(record + 0xb8 + 4 * k) != 0, R<u64>(record + 0xe0 + 8 * k), 0xcc + 4 * k, 0x108 + 4 * k, 0x100, dt);
    }
    // 8: Trico wet at all; leaving the water sends "Wet.Water.leave" for the Condor
    {
        const float before = R<float>(record + 0xdc);
        const float now = MaxSS(MaxSS(MaxSS(R<float>(record + 0xcc), R<float>(record + 0xd0)), R<float>(record + 0xd4)), R<float>(record + 0xd8));
        W<float>(record + 0xdc, now);
        if (const u64 fader = R<u64>(record + 0x100); fader != 0) {
            if (before <= 0.0f) {
                Fade(record, 0x118, fader, dt, false, false, false);
            } else if (now <= 0.0f) {
                if (R<float>(record + 0x118) < threshold) {
                    SendEvent(leave, condor, 0);
                }
                W<float>(record + 0x118, 1.0f);
            } else {
                W<float>(record + 0x118, 0.0f);
            }
        }
    }
}

// ---- part 5: the camera's sound mode ("WS_trico_camera" + 0xe4) ----

void CameraMode() {
    const u32 id = Intern("WS_trico_camera", 15, 1);
    const u64 camera = NamedObjectOf(id, 0x06885dc8);
    NameUnref(id);
    if (camera == 0) {
        return;
    }
    const u64 sound = R<u64>(R<u64>(Global(App)) + 0x100);
    const s32 current = static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(sound, 0x60))(sound));
    const s32 wanted = R<s32>(camera + 0xe4);
    if (current == wanted) {
        return;
    }
    SendEvent(R<u32>(Global(0x06890abc)), R<u32>(Global(0x06890ac0)), R<u32>(Global(current == 0 ? 0x06890ac8 : 0x06890ac4)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(sound, 0x58))(sound, u64(u32(wanted)));
    if (const u64 record = NamedObjectOf(R<u32>(Global(0x06890ab8)), 0x06886668); record != 0) {
        W<s32>(record + 0x158, wanted);
    }
}

// ---- part 6: the six sound object pools (base B: incoming list B, released list B + 8, live list B + 0x10, live array B + 0x18 with its
// lock B + 0x2c, live count copy B + 0x30, incoming lock B + 0x34; each object's link: next + link, the address pointing at it + link + 8) ----

void Unlink(u64 node, u32 link) {
    const u64 next = R<u64>(node + link), back = R<u64>(node + link + 8);
    if (next != 0) {
        W<u64>(next + link + 8, back);
    }
    if (back != 0) {
        W<u64>(back, next);
    }
    W<u64>(node + link, 0);
    W<u64>(node + link + 8, 0);
}
void PushFront(u64 head, u64 node, u32 link) {
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + link + 8, node + link);
    }
    W<u64>(node + link, first);
    W<u64>(node + link + 8, head);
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
    const u64 incoming = task + base, released = task + base + 8, live = task + base + 0x10, array = task + base + 0x18;
    ArrayLock(array);
    for (u64 node = R<u64>(released); node != 0;) {
        const u64 next = R<u64>(node + link);
        Unlink(node, link);
        if (R<u32>(node + 8) == 1) {
            Release(node);
        } else {
            PushFront(live, node, link);
            W<u64>(ArrayPushSlot(array, 8, 0x80000), node);
        }
        node = next;
    }
    IncomingLock(task + base + 0x34);
    for (u64 node = R<u64>(incoming); node != 0;) {
        const u64 next = R<u64>(node + link);
        Unlink(node, link);
        if (R<u32>(node + 8) == 1) {
            PushFront(released, node, link);
        } else {
            PushFront(live, node, link);
            W<u64>(ArrayPushSlot(array, 8, 0x80000), node);
        }
        node = next;
    }
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(task + base + 0x34)).compare_exchange_strong(held, 0);
    u32 end = R<u32>(array + 8);
    for (u32 i = 0; i < end; ++i) {
        const u64 node = R<u64>(R<u64>(array) + 8ull * i);
        if (R<u32>(node + 8) != 1) {
            continue;
        }
        Unlink(node, link);
        PushFront(released, node, link);
        const u32 count = R<u32>(array + 8);
        if (i < count - 1) {
            W<u64>(R<u64>(array) + 8ull * i, R<u64>(R<u64>(array) + 8ull * (count - 1)));
        }
        W<u32>(array + 8, count - 1);
        --end;
        --i;
    }
    W<u32>(task + base + 0x30, R<u32>(array + 8));
    ArrayUnlock(array);
}
void Pools(u64 task) {
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(task + 0xa8) != self) {
        CallA(MutexLock, task + 0xa0);
        W<u64>(task + 0xa8, self);
    }
    W<s32>(task + 0xb0, R<s32>(task + 0xb0) + 1);
    // the voice array (+ 0x220): voices only it holds are dropped (the last one moved into the gap)
    const u64 voices = task + 0x220;
    ArrayLock(voices);
    for (s32 i = R<s32>(voices + 8); i > 0; --i) {
        const u32 at = static_cast<u32>(i - 1);
        if (R<u32>(R<u64>(R<u64>(voices) + 8ull * at) + 8) != 1) {
            continue;
        }
        if (at < R<u32>(voices + 8) - 1) {
            SetCounted(R<u64>(voices) + 8ull * at, R<u64>(R<u64>(voices) + 8ull * (R<u32>(voices + 8) - 1)));
        }
        const u64 last = R<u64>(voices) + 8ull * (R<u32>(voices + 8) - 1);
        if (const u64 o = R<u64>(last); o != 0) {
            W<u64>(last, 0);
            Release(o);
        }
        W<s32>(voices + 8, R<s32>(voices + 8) - 1);
    }
    ArrayUnlock(voices);
    Pool(task, 0x160, 0x238);
    Pool(task, 0x198, 0x38);
    Pool(task, 0xb8, 0x238);
    Pool(task, 0x1d0, 0x238);
    Pool(task, 0x128, 0x28);
    Pool(task, 0xf0, 0x38);
    W<s32>(task + 0xb0, R<s32>(task + 0xb0) - 1);
    if (R<s32>(task + 0xb0) == 0) {
        W<u64>(task + 0xa8, 0);
        CallA(MutexUnlock, task + 0xa0);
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
    const u64 app = R<u64>(Global(App));
    Tick(task + 0x170, 0x238, 0x50, R<float>(app + 0x19c));
    Tick(task + 0x1a8, 0x38, 0x48, R<float>(app + 0x19c));
    Tick(task + 0xc8, 0x238, 0x50, R<float>(app + 0x19c));
    for (u64 node = R<u64>(task + 0x1e0); node != 0;) {
        const u64 next = R<u64>(node + 0x238);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(node, 0x50))(node, R<float>(app + 0x19c));
        if (R<u32>(node + 0x26c) >= 6) {
            CallA(0x01d1d1b0, node);
        }
        node = next;
    }
    // each active emitter's distance to the listener camera (+ 0x280)
    if (listener != 0) {
        if (const u64 camera = R<u64>(listener + 0x28); camera != 0) {
            for (u32 i = 0; i < R<u32>(task + 0x348); ++i) {
                const u64 e = R<u64>(R<u64>(task + 0x340) + 8ull * i);
                const float dx = R<float>(camera + 0x120) - R<float>(e + 0x120);
                const float dy = R<float>(camera + 0x124) - R<float>(e + 0x124);
                const float dz = R<float>(camera + 0x128) - R<float>(e + 0x128);
                W<float>(e + 0x280, EngineSqrt(dx * dx + dy * dy + dz * dz));
            }
        }
    }
    Tick(task + 0x138, 0x28, 0x28, R<float>(app + 0x19c));
    // placed sounds: distance to the camera (+ 0x84, its maximum + 0x98) for modes 0, 1, 5, 6, then their tick; only with a camera and a source
    for (u64 node = R<u64>(task + 0x100); node != 0;) {
        const u64 next = R<u64>(node + 0x38);
        const u64 now_listener = R<u64>(R<u64>(app + 0x100) + 0x160);
        const u64 camera = now_listener != 0 ? R<u64>(now_listener + 0x28) : 0;
        const u64 source = R<u64>(node + 0x28);
        if (camera != 0 && source != 0) {
            const u32 mode = R<u32>(node + 0x54);
            if (mode < 7 && ((0x63u >> mode) & 1) != 0) {
                const float dx = R<float>(camera + 0x120) - R<float>(source + 0x120);
                const float dy = R<float>(camera + 0x124) - R<float>(source + 0x124);
                const float dz = R<float>(camera + 0x128) - R<float>(source + 0x128);
                const float d = EngineSqrt(dx * dx + dy * dy + dz * dz);
                W<float>(node + 0x84, d);
                if (d > R<float>(node + 0x98)) {
                    W<float>(node + 0x98, d);
                }
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(node, 0x48))(node, R<float>(app + 0x19c));
        }
        node = next;
    }
    // a pending mute change (+ 0x98, on = + 0x9c) goes to every voice (+ 0x4f8 bit 7)
    if (R<u32>(task + 0x98) != 0) {
        ArrayLock(task + 0x220);
        for (s32 i = R<s32>(task + 0x228) - 1; i >= 0; --i) {
            const u64 v = R<u64>(R<u64>(task + 0x220) + 8ull * i);
            W<u32>(v + 0x4f8, R<u32>(task + 0x9c) != 0 ? (R<u32>(v + 0x4f8) | 0x80) : (R<u32>(v + 0x4f8) & ~0x80u));
        }
        ArrayUnlock(task + 0x220);
        W<u32>(task + 0x98, 0);
    }
    if (const u64 record = NamedObjectOf(R<u32>(Global(0x06890ab8)), 0x06886668); record != 0) {
        if (const u64 player = R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0x38) + 0x8c8); player != 0) {
            W<u32>(record + 0x124, R<u32>(player + 0x59c));
        }
        const u64 sound = R<u64>(app + 0x100);
        W<u32>(record + 0x15c, static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(sound, 0xf8))(sound)));
    }
    // timed entries (+ 0x5f28: array + 0x28 / + 0x30, lock + 0x5f20): each counts down (+ 0x24) and is erased at its end
    if (const u64 timed = R<u64>(task + 0x5f28); timed != 0) {
        IncomingLock(task + 0x5f20);
        const u64 list = R<u64>(task + 0x5f28) + 0x28;
        for (s32 i = R<s32>(R<u64>(task + 0x5f28) + 0x30) - 1; i >= 0; --i) {
            const u64 e = R<u64>(R<u64>(list) + 8ull * i);
            const s32 left = R<s32>(e + 0x24);
            W<s32>(e + 0x24, left - 1);
            if (left < 2) {
                CallA(0x018c66e0, list, u64(u32(i)));
            }
        }
        u32 held = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(task + 0x5f20)).compare_exchange_strong(held, 0);
    }
}

} // namespace

u64 PS4_SYSV_ABI SoundTask(u64 task, u64, u64, u64, u64, u64, u64, u64) {
    // the frame's sound task (ghidra 0x01ad77e0, rdi = the sound task object)
    last_task.store(task, std::memory_order_relaxed);
    if (TaskOff()) {
        return 0;
    }
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(App));
    const u64 listener = R<u64>(R<u64>(app + 0x100) + 0x160);
    if (listener != 0) {
        ListenerAndNearby(listener);
    }
    if (const u64 now = R<u64>(R<u64>(app + 0x100) + 0x160); now != 0 && (R<u32>(task + 0x348) != 0 || R<u32>(task + 0x360) != 0)) {
        EmitterSlots(task, now);
    }
    const u32 id = Intern("Condor", 6, 1);
    const u64 condor = NamedObjectOf(id, 0x069a1f80);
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

// ---- SndTickSub (ghidra 0x01af4120, on the sub-sound object sound config + 0x78) ----

namespace {
/// The world write lock as the engine takes it (0x01e6f300) and lets it go: the world's writer count (+ 0x240; at 0 its owner + 0x248 and its
/// lock word + 0x23c cleared), then the class table's recursive lock.
void WorldWriteEnd() {
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + 0x240)).fetch_sub(1) == 1) {
        W<u64>(world + 0x248, 0);
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + 0x23c)).store(0);
    }
    const u64 table = R<u64>(Global(0x069ae948));
    W<s32>(table + 0x201038, R<s32>(table + 0x201038) - 1);
    if (R<s32>(table + 0x201038) == 0) {
        W<u64>(table + 0x201030, 0);
        CallA(MutexUnlock, table + 0x201028);
    }
}
/// An object behind a name (+ 0x16 bit 2 or a loading thread) without a class test.
u64 NamedAny(u32 name) {
    const u64 object = R<u64>(Global(NameTable) + 0x20ull * name + 0x18);
    if (object == 0 || ((R<u8>(object + 0x16) & 4) == 0 && (R<u8>(GuestTcb() - 0x38) & 1) == 0)) {
        return 0;
    }
    return object;
}
/// The material (class 0x0689cc28) of what a ray hit (hit + 0x28, its name + 0xc).
u64 MaterialOf(u64 hit) {
    if (hit == 0 || R<u64>(hit + 0x28) == 0) {
        return 0;
    }
    return NamedObjectOf(R<u32>(R<u64>(hit + 0x28) + 0xc), 0x0689cc28);
}
/// An emitter's two occlusion values: the first (+ 0x88, also + 0x8c once when + 0x84 is set) and the second (+ 0x94, + 0x98 / + 0x90).
void SetOcclusion(u64 e, u32 first, u32 second) {
    if (R<u8>(e + 0x84) != 0) {
        W<u32>(e + 0x8c, first);
        W<u8>(e + 0x84, 0);
    }
    W<u32>(e + 0x88, first);
    if (R<u8>(e + 0x90) != 0) {
        W<u32>(e + 0x98, second);
        W<u8>(e + 0x90, 0);
    }
    W<u32>(e + 0x94, second);
}
void OcclusionFromHit(u64 e, u64 hit) {
    if (const u64 m = MaterialOf(hit); m != 0) {
        SetOcclusion(e, R<u32>(m + 0x588), R<u32>(m + 0x58c));
    } else {
        SetOcclusion(e, 0, 0x42c80000u); // 0, 100
    }
}
/// Hand the emitter `e` to `owner` (vtable + 0x28) under the world write lock: + 0x184 marks the move, 0x01d1f3c0 detaches it first.
template <class Owner>
void Reattach(u64 e, Owner owner_now) {
    W<u32>(e + 0x184, 1);
    CallA(0x01d1f3c0, e);
    const u64 owner = owner_now(); // read after the detach, as the engine does
    CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(owner, 0x28))(owner, e);
    WorldWriteEnd();
}
float SubSqrt(float x) {
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
    const float y = (r * r * x + R<float>(Global(0x024f0558))) * (r * R<float>(Global(0x024f055c)) * x);
    return x == R<float>(Global(0x024f0564)) ? 0.0f : y;
}
/// The query's stored copy in the sub object (+ 0x280) back to empty.
void ResetStoredQuery(u64 sub) {
    W<float>(sub + 0x2c0, -1.0f);
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(sub + 0x328)).exchange(0));
}
void EndStoredQuery(u64 sub, u64 query) {
    W<u64>(sub + 0x310, 0);
    W<u32>(sub + 0x2c4, 0xffffffffu);
    W<u64>(sub + 0x330, 0);
    if (const u64 hit = R<u64>(query + 0xa8); hit != 0) {
        W<u64>(query + 0xa8, 0);
        Release(hit);
    }
}

/// One emitter of the sub set: a ray from its source to the listener camera decides its occlusion (from the hit's material); an emitter that
/// follows another object (+ 0xd4 bit 16 / 17) is re-homed to the nearest occluded emitter of the main set or back to its object.
void SubEmitter(u64 sub, u32 index, u64 camera) {
    const u64 active = sub + 0x240;
    auto e_at = [&] { return R<u64>(R<u64>(active) + 8ull * index); };
    u64 e = e_at();
    if (R<u32>(e + 0x30) == 0) {
        return;
    }
    u32 flags = R<u32>(e + 0xd4);
    if ((flags & 0x20000) == 0) {
        CallA(0x01e389c0, e, R<u64>(e + 0x28));
        e = e_at();
        flags = R<u32>(e + 0xd4);
    }
    alignas(16) u8 from[16];
    if ((flags & 0x30000) == 0x30000) {
        const u64 o = NamedAny(R<u32>(e + 0x170));
        if (o == 0) {
            return;
        }
        std::memcpy(from, reinterpret_cast<void*>(o + 0x120), 16);
    } else if (R<u32>(e + 0x150) != 0) {
        std::memcpy(from, reinterpret_cast<void*>(e + 0x160), 16);
    } else {
        std::memcpy(from, reinterpret_cast<void*>(R<u64>(e + 0x28) + 0x120), 16);
    }
    std::memcpy(reinterpret_cast<void*>(sub + 0x290), from, 16);
    std::memcpy(reinterpret_cast<void*>(sub + 0x2a0), reinterpret_cast<void*>(camera + 0x120), 16);
    // the ray (a query of the engine's kind, run at once by the job system: vtable + 0x80 under its read lock + 0x360)
    alignas(16) static thread_local u8 query_memory[0x1000];
    const u64 q = reinterpret_cast<u64>(query_memory);
    std::memset(query_memory, 0, sizeof(query_memory));
    CallA(0x01282f20, q);
    std::memcpy(reinterpret_cast<void*>(q + 0x10), reinterpret_cast<void*>(sub + 0x290), 16);
    std::memcpy(reinterpret_cast<void*>(q + 0x20), reinterpret_cast<void*>(sub + 0x2a0), 16);
    W<u64>(q, 0x80000000ull);
    const u64 jobs = R<u64>(R<u64>(Global(App)) + 0xb0);
    CallA(0x0120d030, jobs + 0x360);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(jobs, 0x80))(jobs, q);
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(jobs + 0x360)).fetch_sub(1);
    sub_rays.fetch_add(1, std::memory_order_relaxed);
    const float fraction = R<float>(q + 0x40);
    const u64 hit = R<u64>(q + 0xa8);
    e = e_at();
    flags = R<u32>(e + 0xd4);
    const bool clear = !(0.0f > fraction) && !(fraction > R<float>(Global(0x024f054c))) && hit != 0 && R<u32>(hit + 0x30) != 0;
    if (!clear) {
        if ((flags & 0x20000) == 0) {
            SetOcclusion(e, 0, 0x42c80000u);
        } else if ((flags & 0x10000) != 0) {
            const u64 o = NamedAny(R<u32>(e + 0x170));
            if (o != 0) {
                SetOcclusion(e, 0, 0x42c80000u);
                Reattach(e_at(), [&] { return o; });
                W<u32>(e_at() + 0x124, 0);
                W<u32>(e_at() + 0x184, 0);
            }
        }
    } else if ((flags & 0x40000) != 0 || (flags & 0x18000) == 0) {
        OcclusionFromHit(e, hit);
    } else if ((flags & 0x30000) != 0x20000) {
        const u64 m = MaterialOf(hit);
        const float openness = m != 0 ? R<float>(m + 0x588) : 0.0f;
        const u64 o = NamedAny(R<u32>(e + 0x170));
        if (o != 0) {
            const float ox = R<float>(o + 0x120), oy = R<float>(o + 0x124), oz = R<float>(o + 0x128);
            float limit = R<float>(Global(0x024f0550));
            if (!(openness >= R<float>(Global(0x024f0554)))) {
                const float dx = R<float>(camera + 0x120) - ox, dy = R<float>(camera + 0x124) - oy, dz = R<float>(camera + 0x128) - oz;
                limit = SubSqrt(dy * dy + (dx * dx + dz * dz));
            }
            // the nearest occluded emitter of the main set (+ 0x340, + 0x25c bits 2-3 == 4) closer than the limit takes it
            for (u32 k = 0; k < R<u32>(sub + 0x348); ++k) {
                const u64 other = R<u64>(R<u64>(sub + 0x340) + 8ull * k);
                if ((R<u32>(other + 0x25c) & 0xc) != 4) {
                    continue;
                }
                const float dx = R<float>(other + 0x120) - ox, dy = R<float>(other + 0x124) - oy, dz = R<float>(other + 0x128) - oz;
                const float d = SubSqrt(dx * dx + dy * dy + dz * dz);
                if (limit > d) {
                    W<float>(e_at() + 0x124, d);
                    Reattach(e_at(), [&] { return R<u64>(R<u64>(sub + 0x340) + 8ull * k); });
                    W<u32>(R<u64>(R<u64>(sub + 0x240) + 8ull * index) + 0x184, 0);
                    limit = d;
                }
            }
            e = e_at();
            W<u32>(e + 0xd4, R<u32>(e + 0xd4) | 0x20000);
            OcclusionFromHit(e, hit);
        }
    }
    ResetStoredQuery(sub);
    EndStoredQuery(sub, q);
}

/// The physics contacts queue (+ 0x238): a hit hard enough (the largest |contact normal . velocity| above 0.001) lets every sound component
/// (class 0x0689cfe0) of the first body react: kind 5 rings (+ 0x114 = 0.5), kind 2 plays "Impulse.Sound.enter" with "<sound>|<strength>|<other>".
void Impacts(u64 sub) {
    const u64 queue = R<u64>(sub + 0x238);
    if (queue == 0) {
        return;
    }
    alignas(16) u64 slot[2] = {};
    auto first_of = [](u64 body, u64 class_global, u32 from, u32* next) -> u64 {
        const u64 list = R<u64>(body + 0x28);
        CallA(0x0120d030, list + 0x30);
        const u64 wanted = R<u64>(Global(class_global));
        u64 found = 0;
        for (u32 i = from; i < R<u32>(list + 0x60); ++i) {
            const u64 c = R<u64>(R<u64>(list + 0x58) + 8ull * i);
            if (c == 0) {
                continue;
            }
            bool is = false;
            for (u64 k = R<u64>(c + 0x18); k != 0; k = R<u64>(k)) {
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
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(list + 0x30)).fetch_sub(1);
        return found;
    };
    while (static_cast<u32>(CallA(PopEvent, queue, reinterpret_cast<u64>(slot))) != 0) {
        const u64 contact = slot[0];
        const u64 a = R<u64>(contact + 0x20), b = R<u64>(contact + 0x28);
        AddRef(a);
        AddRef(b);
        alignas(16) u8 copy[0x90];
        std::memcpy(copy, reinterpret_cast<void*>(contact + 0x30), sizeof(copy));
        if (R<u64>(a + 0x28) != 0 && R<u64>(b + 0x28) != 0) {
            const u64 body_a = first_of(a, 0x069af960, 0, nullptr);
            const u64 body_b = first_of(b, 0x069af960, 0, nullptr);
            u32 n = 0;
            std::memcpy(&n, copy + 0x7c, 4);
            n = n < 4 ? n : 4; // the copied record holds at most this many
            if (body_a != 0 && body_b != 0 && n != 0) {
                const float vx = R<float>(body_a + 0x130), vy = R<float>(body_a + 0x134), vz = R<float>(body_a + 0x138);
                float strength = 0.0f;
                for (u32 i = 0; i < n; ++i) {
                    float nx, ny, nz;
                    std::memcpy(&nx, copy + 0x18 + 0x1c * i, 4);
                    std::memcpy(&ny, copy + 0x1c + 0x1c * i, 4);
                    std::memcpy(&nz, copy + 0x20 + 0x1c * i, 4);
                    const float dot = std::fabs(vy * ny + vx * nx + vz * nz);
                    strength = dot > strength ? dot : strength;
                }
                if (strength > R<float>(Global(0x024f0560))) {
                    sub_impacts.fetch_add(1, std::memory_order_relaxed);
                    u32 next = 0;
                    for (u64 comp = first_of(a, 0x0689cfe0, 0, &next); comp != 0; comp = first_of(a, 0x0689cfe0, next, &next)) {
                        if ((R<u64>(comp + 0x50) & 0x10) != 0 || !(R<float>(comp + 0x11c) <= 0.0f)) {
                            continue;
                        }
                        const u32 kind = static_cast<u32>(R<u64>(comp + 0x50) >> 32);
                        if (kind == 5) {
                            W<u32>(comp + 0x114, 0x3f000000u);
                        } else if (kind == 2) {
                            W<float>(comp + 0x84, strength);
                            if (strength > R<float>(comp + 0x98)) {
                                W<float>(comp + 0x98, strength);
                            }
                            const u32 enter = Intern("Impulse.Sound.enter", 19, 0);
                            char text[0x1000];
                            std::snprintf(text, sizeof(text), "%s|%.3f|%s", NameText(R<u32>(comp + 0x5c)), static_cast<double>(strength),
                                          NameText(R<u32>(R<u64>(body_b + 0x28) + 0xc)));
                            const u32 detail = text[0] != 0 ? Intern(text, static_cast<u32>(std::strlen(text)), 0) : 0;
                            SendEvent(enter, R<u32>(R<u64>(body_a + 0x28) + 0xc), detail);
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
    // Task:SndTickSub (ghidra 0x01252b20 -> 0x01af4120 on the sub-sound object, sound config + 0x78)
    if (TaskOff()) {
        return 0;
    }
    sub_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 sub = R<u64>(R<u64>(Global(0x06832568)) + 0x78);
    const u64 listener = R<u64>(R<u64>(R<u64>(Global(App)) + 0x100) + 0x160);
    if (listener != 0 && (R<u32>(sub + 0x248) != 0 || R<u32>(sub + 0x260) != 0 || R<u32>(sub + 0x278) != 0)) {
        const u64 active = sub + 0x240, adds = sub + 0x258, removes = sub + 0x270;
        ArrayLock(active);
        ArrayLock(adds);
        ArrayLock(removes);
        ArrayLock(sub + 0x340);
        for (u32 r = 0; r < R<u32>(removes + 8); ++r) {
            const u64 gone = R<u64>(R<u64>(removes) + 8ull * r);
            for (u32 i = 0; i < R<u32>(active + 8); ++i) {
                if (R<u64>(R<u64>(active) + 8ull * i) != gone) {
                    continue;
                }
                if (gone != 0) {
                    W<u64>(R<u64>(active) + 8ull * i, 0);
                    Release(gone);
                }
                std::memmove(reinterpret_cast<void*>(R<u64>(active) + 8ull * i), reinterpret_cast<void*>(R<u64>(active) + 8ull * i + 8),
                             8ull * (R<u32>(active + 8) - i - 1));
                W<u32>(active + 8, R<u32>(active + 8) - 1);
                break;
            }
        }
        for (u32 k = 0; k < R<u32>(adds + 8); ++k) {
            const u64 o = R<u64>(R<u64>(adds) + 8ull * k);
            W<u64>(ArrayPushSlot(active, 8, 0x80000), o);
            AddRef(o);
        }
        // both lists emptied and their memory dropped
        for (const u64 list : {removes, adds}) {
            for (u32 k = 0; k < R<u32>(list + 8); ++k) {
                const u64 at = R<u64>(list) + 8ull * k;
                if (const u64 o = R<u64>(at); o != 0) {
                    W<u64>(at, 0);
                    Release(o);
                }
            }
            ArrayClearShrink(list);
        }
        const u64 camera = R<u64>(listener + 0x28);
        for (u32 i = 0; i < R<u32>(active + 8); ++i) {
            SubEmitter(sub, i, camera);
        }
        ArrayUnlock(sub + 0x340);
        ArrayUnlock(removes);
        ArrayUnlock(adds);
        ArrayUnlock(active);
    }
    Impacts(sub);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SoundDebugTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:SndDebugTick (ghidra 0x01252950 -> 0x01af3dc0 on the sub-sound object): with the sound debug view on (app + 0x1f4), every live sound
    // object draws itself (voices + 0x208 from the last, pools 1-3 and 6 by their flags, pool 5 always)
    if (TaskOff()) {
        return 0;
    }
    const u64 sub = R<u64>(R<u64>(Global(0x06832568)) + 0x78);
    if (R<u32>(R<u64>(Global(App)) + 0x1f4) == 0) {
        return 1ull << 63;
    }
    auto call = [](u64 o, u32 slot) { reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o); };
    TLG_C_PATH("a17c_sound_debug_view", "sound debug view on");
    ArrayLock(sub + 0x208);
    for (s32 i = R<s32>(sub + 0x210) - 1; i >= 0; --i) {
        const u64 v = R<u64>(R<u64>(sub + 0x208) + 8ull * i);
        if (R<u32>(v + 0x30) != 0) {
            call(v, 0x50);
        }
    }
    ArrayUnlock(sub + 0x208);
    for (u64 o = R<u64>(sub + 0x170); o != 0;) {
        const u64 next = R<u64>(o + 0x238);
        if ((R<u8>(o + 0x24) & 1) != 0) {
            call(o, 0x58);
        }
        o = next;
    }
    for (u64 o = R<u64>(sub + 0x1a8); o != 0;) {
        const u64 next = R<u64>(o + 0x38);
        if (R<u32>(o + 0x30) != 0) {
            call(o, 0x50);
        }
        o = next;
    }
    for (u64 o = R<u64>(sub + 0xc8); o != 0;) {
        const u64 next = R<u64>(o + 0x238);
        if ((R<u8>(o + 0x24) & 1) != 0) {
            call(o, 0x58);
        }
        o = next;
    }
    for (u64 o = R<u64>(sub + 0x138); o != 0;) {
        const u64 next = R<u64>(o + 0x28);
        call(o, 0x30);
        o = next;
    }
    for (u64 o = R<u64>(sub + 0x100); o != 0;) {
        const u64 next = R<u64>(o + 0x38);
        if (R<u32>(o + 0x30) != 0) {
            call(o, 0x50);
        }
        o = next;
    }
    return 1ull << 63;
}

// ---- the sound manager's frame steps (manager = app + 0x100) ----
namespace {

constexpr u64 OperatorNew = 0x024bd918, LibcMalloc = 0x024bdc18, RecordVt = 0x026f40f8, SetState = 0x011ec790, SetParam = 0x011ec670;
std::atomic<u64> mgr_runs{0}, mgr_placements{0}, mgr_voices_started{0}, mgr_voices_ended{0}, mgr_bank_loads{0};

bool MgrOff() {
    static const bool off = [] {
        const char* parts = std::getenv("TLG_SOUND_OFF");
        return TaskOff() || (parts != nullptr && std::strstr(parts, "mgr") != nullptr);
    }();
    return off;
}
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
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTable) + 0x20ull * id + 0x10)).fetch_add(1);
}
/// A manager record (base vtable: refs + 8 = 0, handle + 0xc = -1) put first on the list at `head` (next + 0x18, back link + 0x10), then its
/// own vtable.
u64 NewRecord(u64 size, u64 head, u64 vtable) {
    const u64 o = CallA(OperatorNew, size);
    W<u32>(o + 8, 0);
    W<u64>(o, Global(RecordVt));
    W<s32>(o + 0xc, -1);
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + 0x10, o + 0x18);
    }
    W<u64>(o + 0x18, first);
    W<u64>(o + 0x10, head);
    W<u64>(head, o);
    W<u64>(o, Global(vtable));
    return o;
}
/// A record marked and handed to its own delete (vtable + 8).
void Drop(u64 o) {
    W<u32>(o + 8, 1);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, 8))(o);
}
/// The marked records of the four lists deleted (ghidra 0x01f9fde0); bank records (+ 0x2a0) only once no voice uses them (+ 0x84).
void Sweep(u64 mgr) {
    auto sweep = [](u64 head, bool bank) {
        for (u64 o = R<u64>(head); o != 0;) {
            const u64 next = R<u64>(o + 0x18);
            if (R<u32>(o + 8) != 0 && (!bank || R<u32>(o + 0x84) == 0)) {
                Drop(o);
            }
            o = next;
        }
    };
    sweep(mgr + 0x2a8, false);
    sweep(mgr + 0x2b0, false);
    sweep(mgr + 0x2a0, true);
    sweep(mgr + 0x298, false);
}
/// Memory for a bank's data: the thread's allocator (first use: allocator 0), aligned 0x20; with none, the C library with the engine's header
/// (kind 12).
u64 BankMemory(u32 size) {
    if (size == 0) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    u64 a = R<u64>(tcb - 0x40);
    if (a == 0) {
        a = Allocator(0);
        W<u64>(tcb - 0x40, a);
    }
    if (a != 0) {
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, size, 0x20, 1);
    }
    const u64 block = CallA(LibcMalloc, u64{size + 0x10});
    if (block == 0) {
        return 0;
    }
    W<u8>(block, 0xc);
    W<u16>(block + 2, 0);
    W<u8>(block + 1, 0);
    W<u32>(block + 4, size);
    W<u32>(block + 8, size + 0x10);
    return block + 0x10;
}
void StopBanks() {
    CallA(0x011a5270, u64{0});
    CallA(0x011a5270, u64{1});
}
/// A bank's loaded data given back (0x011a4d10 hands out the block) and the record marked unloaded.
void UnloadBank(u64 r) {
    if (R<u32>(r + 0x24) != 0) {
        StopBanks();
        W<u32>(r + 0x24, 0);
    }
    u64 block = 0;
    if (static_cast<s32>(CallA(0x011a4d10, reinterpret_cast<u64>(&block), u64{0})) >= 0 && block != 0) {
        FreeBlock(block);
    }
    W<u32>(r + 0x20, 0);
}
/// The world's two bank slots (+ 0x2e8 the one going, + 0x2e0 the one coming, each + 0x258 its bank, bank + 0x50 its record): the old one
/// unloaded, the new one loaded (record + 0x20), then started by its two names (+ 0x40 / + 0x44; none: the defaults) or stopped (bank + 0x48).
void Banks(u64 world) {
    const u64 going_at = R<u64>(world + 0x2e8), coming_at = R<u64>(world + 0x2e0);
    const u64 going = going_at != 0 ? R<u64>(going_at + 0x258) : 0;
    const u64 coming = coming_at != 0 ? R<u64>(coming_at + 0x258) : 0;
    if (going != 0 && going != coming) {
        if (const u64 r = R<u64>(going + 0x50); r != 0 && R<u32>(r + 0x20) != 0) {
            UnloadBank(r);
        }
    }
    const u64 r = coming != 0 ? R<u64>(coming + 0x50) : 0;
    if (r == 0) {
        return;
    }
    u32 started;
    if (R<u32>(r + 0x20) != 0) {
        started = R<u32>(r + 0x24);
    } else {
        if (R<s32>(r + 0xc) >= 0) {
            u64 size = 0;
            if (static_cast<s32>(CallA(0x011a4b30, u64{R<u32>(r + 0xc)}, reinterpret_cast<u64>(&size))) >= 0) {
                const u64 data = BankMemory(static_cast<u32>(size));
                if (static_cast<s32>(CallA(0x011a4bf0, u64{R<u32>(r + 0xc)}, data, size)) >= 0) {
                    W<u32>(r + 0x20, 1);
                    if (mgr_bank_loads.fetch_add(1, std::memory_order_relaxed) != 0) {
                        TLG_C_PATH("a17c_bank_swap", "second world bank load {:#x}", r); // the first load comes at start
                    }
                } else {
                    FreeBlock(data);
                }
            }
        }
        started = R<u32>(r + 0x24);
    }
    if (R<u32>(coming + 0x48) != 0) {
        if (started == 0 && R<u32>(r + 0x20) != 0 && R<u32>(r + 0x24) == 0) {
            const u32 first = R<u32>(coming + 0x40);
            if (first != 0 && R<u32>(coming + 0x44) != 0) {
                CallA(0x011a5100, reinterpret_cast<u64>(NameText(first)));
                CallA(0x011a5100, reinterpret_cast<u64>(NameText(R<u32>(coming + 0x44))));
            } else {
                CallA(0x011a4e20, u64{0});
                CallA(0x011a4e20, u64{1});
            }
            W<u32>(r + 0x24, 1);
        }
    } else if (started != 0 && R<u32>(r + 0x24) != 0) {
        StopBanks();
        W<u32>(r + 0x24, 0);
    }
}
/// New sound sources: list + 0x98 (next + 0x28; source + 0x38: data + 0x28, size + 0x30) opened by 0x011da320 into a record (+ 0x50); list
/// + 0xd0 (next + 0x28) made into bank records (0x88 bytes, by 0x01fa6470, + 0x48).
void NewSources(u64 mgr) {
    for (u64 item = R<u64>(mgr + 0x98); item != 0; item = R<u64>(item + 0x28)) {
        const u64 source = R<u64>(item + 0x38);
        if (source == 0 || R<u64>(item + 0x50) != 0) {
            continue;
        }
        const u64 o = NewRecord(0x28, mgr + 0x298, 0x026f40b8);
        W<u64>(o + 0x20, 0);
        const u64 data = R<u64>(source + 0x28);
        if (data != 0 && R<u32>(source + 0x30) != 0) {
            const s32 handle = static_cast<s32>(CallA(0x011da320, data, u64{0}, u64{0}, u64{0}));
            W<s32>(o + 0xc, handle);
            if (handle >= 0) {
                W<u64>(item + 0x50, o);
                continue;
            }
        }
        Drop(o);
    }
}
void NewBankRecords(u64 mgr) {
    for (u64 item = R<u64>(mgr + 0xd0); item != 0; item = R<u64>(item + 0x28)) {
        const u64 source = R<u64>(item + 0x38);
        if (source == 0 || R<u64>(item + 0x48) != 0) {
            continue;
        }
        const u64 o = NewRecord(0x88, R<u64>(R<u64>(Global(App)) + 0x100) + 0x2a0, 0x026f3fd0);
        W<u32>(o + 0x84, 0);
        if (static_cast<u32>(CallA(0x01fa6470, o, R<u64>(source + 0x28), u64{R<u32>(source + 0x30)}, item + 0x40)) != 0) {
            W<u64>(item + 0x48, o);
        } else {
            Drop(o);
        }
    }
}
/// A placement's matrix turned (item + 0x58 == 1): the engine's turn (0x01f9fed0, pi, axis 0x0252a580) taken into the base frame
/// (0x06af6c70), then applied to the object's rows. The engine's operation order kept.
void Turn(float* rows) {
    alignas(16) float base[16];
    std::memcpy(base, reinterpret_cast<const void*>(Global(0x06af6c70)), sizeof(base));
    alignas(16) float turn[16];
    alignas(16) float axis[4];
    std::memcpy(axis, reinterpret_cast<const void*>(Global(0x0252a580)), sizeof(axis));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x01f9fed0))(reinterpret_cast<u64>(turn), reinterpret_cast<u64>(axis),
                                                                               R<float>(Global(0x024f1fbc)));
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
/// velocity (component of class 0x069af960, + 0x130) copied into the placement's record (+ 0x48, made on first use: 0x90 bytes).
void Placements(u64 mgr) {
    for (u64 item = R<u64>(mgr + 0x28); item != 0; item = R<u64>(item + 0x38)) {
        alignas(16) float rows[16];
        std::memcpy(rows, reinterpret_cast<const void*>(Global(0x06af6c70)), sizeof(rows));
        alignas(16) u8 position[16] = {}, velocity[16] = {};
        float level = 0.f;
        if (const u64 o = R<u64>(item + 0x28); o != 0) {
            AddRef(o);
            if ((R<u8>(o + 0x24) & 1) != 0) {
                const u64 wanted = R<u64>(Global(0x069af960));
                CallA(0x0120d030, o + 0x30);
                u64 body = 0;
                for (u32 i = 0; i < R<u32>(o + 0x60) && body == 0; ++i) {
                    const u64 c = R<u64>(R<u64>(o + 0x58) + 8ull * i);
                    for (u64 k = c != 0 ? R<u64>(c + 0x18) : 0; k != 0; k = R<u64>(k)) {
                        if (k == wanted) {
                            body = c;
                            break;
                        }
                    }
                }
                std::atomic_ref<s32>(*reinterpret_cast<s32*>(o + 0x30)).fetch_sub(1);
                if (body != 0) {
                    AddRef(body);
                    std::memcpy(velocity, reinterpret_cast<const void*>(body + 0x130), 16);
                }
                std::memcpy(rows, reinterpret_cast<const void*>(o + 0xb0), sizeof(rows));
                if (R<u32>(item + 0x58) == 1) {
                    TLG_C_PATH("a17c_turned_placement", "placement item {:#x} turned", item);
                    Turn(rows);
                }
                std::memcpy(position, reinterpret_cast<const void*>(o + 0x120), 16);
                level = R<float>(item + 0x54);
                Release(body);
            }
            Release(o);
        }
        u64 record = R<u64>(item + 0x48);
        if (record == 0) {
            record = NewRecord(0x90, mgr + 0x2b0, 0x026f40d8);
            W<u64>(item + 0x48, record);
        }
        std::memcpy(reinterpret_cast<void*>(record + 0x20), rows, sizeof(rows));
        std::memcpy(reinterpret_cast<void*>(record + 0x60), position, 16);
        std::memcpy(reinterpret_cast<void*>(record + 0x70), velocity, 16);
        W<u32>(record + 0x80, R<u32>(item + 0x50));
        W<float>(record + 0x84, level);
        mgr_placements.fetch_add(1, std::memory_order_relaxed);
    }
}
void Param(u64 mgr, u32 at, u64 name, auto value) {
    if (Differs(R<float>(mgr + at), value())) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(SetParam))(Global(name), value());
        W<float>(mgr + at, value());
    }
}
/// The listener (+ 0x160, else the world's camera + 0x2d8) after the sndx listener update (0x011e2eb0 on + 0x190; failed: that state
/// cleared): the scene name (+ 0x2fc; under water + 0x13c: the water scene 0x06af6cb0), the sound mode 1-7 (+ 0x300) and eight parameters.
u64 Listener(u64 mgr) {
    u64 l = R<u64>(mgr + 0x160);
    if (l == 0) {
        l = R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2d8);
    }
    if (static_cast<s32>(CallA(0x011e2eb0, mgr + 0x190)) < 0) {
        std::memset(reinterpret_cast<void*>(mgr + 0x190), 0, 0x108);
        return l;
    }
    if (l == 0 || R<u32>(mgr + 0x1bc) == 0) {
        return l;
    }
    u32 scene;
    if (R<u32>(mgr + 0x13c) != 0) {
        scene = R<u32>(Global(0x06af6cb0));
        TLG_C_PATH("a17c_water_scene", "under water: scene {}", scene);
        if (scene != 0) {
            NameRefRaw(scene);
        }
    } else {
        // the engine's copy of the name: a reference on entry 0 too
        scene = R<u32>(l + 0x7c);
        NameRefRaw(scene);
        if (scene != 0) {
            NameRefRaw(scene);
            NameUnref(scene);
        }
    }
    if (R<u32>(mgr + 0x2fc) != scene) {
        CallA(SetState, Global(0x025a1d24), reinterpret_cast<u64>(NameText(scene)));
        if (R<u32>(mgr + 0x2fc) != scene) {
            NameRefRaw(scene);
            if (const u32 old = R<u32>(mgr + 0x2fc); old != 0) {
                NameUnref(old);
                W<u32>(mgr + 0x2fc, 0);
            }
            W<u32>(mgr + 0x2fc, scene);
        }
    }
    if (const u32 mode = R<u32>(l + 0x64); R<u32>(mgr + 0x300) != mode) {
        static constexpr u64 modes[6] = {0x025a1d35, 0x025a1d3b, 0x025a1d41, 0x025a1d47, 0x025a1d4d, 0x025a1d53}; // mode2 .. mode7
        CallA(SetState, Global(0x025a1d2a), Global(mode - 2 <= 5 ? modes[mode - 2] : 0x025a1d59));
        W<u32>(mgr + 0x300, mode);
    }
    const float one = R<float>(Global(0x024f1fc0));
    Param(mgr, 0x304, 0x025a1ecf, [&] { return R<float>(l + 0x80); });
    Param(mgr, 0x308, 0x025a1d5f, [&] { return R<float>(l + 0x84); });                          // "lift"
    Param(mgr, 0x30c, 0x025a1edd, [&] { return R<u32>(mgr + 0x13c) != 0 ? one : 0.f; });       // "underwater"
    Param(mgr, 0x310, 0x025a1d64, [&] { return one > R<float>(l + 0x5c) ? one : 0.f; });       // "slow"
    Param(mgr, 0x314, 0x025a1ee8, [&] { return R<float>(l + 0x88); });                          // "wind"
    Param(mgr, 0x318, 0x025a1ef7, [&] { return R<float>(l + 0x8c); });                          // "wind_against"
    Param(mgr, 0x31c, 0x025a1f2c, [&] { return R<float>(mgr + 0x2f4); });                       // "panner_angle"
    Param(mgr, 0x320, 0x025a1f39, [&] { return R<float>(mgr + 0x2f8); });                       // "panner_distance"
    NameUnref(scene);
    return l;
}
/// The one-shot voices (+ 0xf8, 0x20 bytes each: owner + 0, sound name + 8, gain + 0xc, voice record + 0x10), last first: started on the
/// owner's bank (by name 0x011ba7a0, else 0x011b9960), gain set (0x011bb2f0), removed once ended (state 0x011bc9b0 bits 0x180) or ownerless.
void Voices(u64 mgr, float one) {
    for (s32 i = R<s32>(mgr + 0x100) - 1; i >= 0; --i) {
        const u64 e = R<u64>(mgr + 0xf8) + 0x20ull * static_cast<u32>(i);
        if (const u64 owner = R<u64>(e); owner != 0) {
            const u64 bank = R<u64>(owner + 0x48);
            if (bank == 0 || R<s32>(bank + 0xc) < 0) {
                continue;
            }
            u64 v = R<u64>(e + 0x10);
            if (v == 0) {
                v = NewRecord(0x40, mgr + 0x2a8, 0x026f3fb0);
                W<u64>(v + 0x20, bank);
                W<u64>(v + 0x28, 0xffffffffull);
                W<u32>(v + 0x30, 0);
                W<u32>(bank + 0x84, R<u32>(bank + 0x84) + 1);
                W<u32>(v + 0x34, 0xfffffffeu);
                W<u64>(e + 0x10, v);
            }
            s32 handle = R<s32>(v + 0xc);
            if (handle < 0) {
                const u32 name = R<u32>(e + 8);
                const u64 bank_handle = R<u32>(bank + 0xc);
                handle = static_cast<s32>(name != 0 ? CallA(0x011ba7a0, bank_handle, reinterpret_cast<u64>(NameText(name)), u64{1})
                                                    : CallA(0x011b9960, bank_handle, u64{0}, u64{1}));
                if (handle < 0) {
                    continue;
                }
                W<s32>(v + 0xc, handle);
                W<u32>(v + 0x2c, 2);
                W<u32>(v + 0x28, 0xffffffffu);
                W<u32>(v + 0x34, 0xfffffffeu);
                mgr_voices_started.fetch_add(1, std::memory_order_relaxed);
                TLG_C_PATH("a17c_one_shot_voice", "one-shot voice {:#x}", v);
            }
            W<u8>(v + 0x30, R<u8>(v + 0x30) & 0xfe);
            const float g = R<float>(e + 0xc);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(0x011bb2f0))(static_cast<u32>(handle), 0.f > g ? 0.f : (g >= one ? 1.f : g));
            if ((CallA(0x011bc9b0, u64{static_cast<u32>(handle)}) & 0x180) == 0) {
                continue;
            }
        }
        if (const u64 v = R<u64>(e + 0x10); v != 0) {
            Drop(v);
        }
        const u32 n = R<u32>(mgr + 0x100);
        if (n - 1 > static_cast<u32>(i)) {
            const u64 data = R<u64>(mgr + 0xf8);
            CallA(0x01e410b0, data + 0x20ull * static_cast<u32>(i), data + 0x20ull * (n - 1));
        }
        CallA(0x01e411e0, R<u64>(mgr + 0xf8), u64{R<u32>(mgr + 0x100) - 1});
        W<u32>(mgr + 0x100, R<u32>(mgr + 0x100) - 1);
        mgr_voices_ended.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

u64 PS4_SYSV_ABI SoundManagerPre(u64, u64, u64, u64, u64, u64, u64, u64) {
    const u64 app = R<u64>(Global(App));
    const u64 mgr = R<u64>(app + 0x100);
    if (MgrOff() || mgr == 0 || R<u64>(R<u64>(mgr) + 0x20) != Global(0x01f9e4b0)) {
        return 0;
    }
    mgr_runs.fetch_add(1, std::memory_order_relaxed);
    CallA(0x01e3ae90, mgr); // the manager's own housekeeping (its lock + 8, list + 0x58); takes the manager although the decompile shows none
    Sweep(mgr);
    const float dt = R<float>(app + 0x19c);
    NewSources(mgr);
    Banks(R<u64>(R<u64>(Global(App)) + 0x108));
    NewBankRecords(mgr);
    Placements(mgr);
    const u64 listener = Listener(mgr);
    // the fades: + 0x134 toward its side (+ 0x131 / + 0x130 up, else down), 0 .. 0.1; + 0x2ec down while the listener is slow (+ 0x5c under
    // 0.99), else up, 0 .. 1 (no listener: 1); + 0x2f0 twice as fast, down while vtable + 0x70 says so, 0.3 .. 1
    const float step = R<float>(R<u64>(Global(App)) + 0x190);
    const float one = R<float>(Global(0x024f1fc0));
    {
        const float x = R<float>(mgr + 0x134);
        const float t = R<u8>(mgr + 0x131) != 0 || R<u8>(mgr + 0x130) != 0 ? x + step : x - step;
        W<float>(mgr + 0x134, Clamp(t, R<float>(Global(0x024f1fc4)), 0.1f, 0.f, 0.f));
    }
    if (listener != 0) {
        const float signed_step = R<float>(Global(0x024f1fc8)) > R<float>(listener + 0x5c) ? -step : step;
        W<float>(mgr + 0x2ec, Clamp(signed_step + R<float>(mgr + 0x2ec), one, 1.f, 0.f, 0.f));
    } else {
        W<float>(mgr + 0x2ec, 1.f);
    }
    {
        float twice = step + step;
        if (static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(mgr, 0x70))(mgr)) != 0) {
            twice = -twice;
        }
        W<float>(mgr + 0x2f0, Clamp(twice + R<float>(mgr + 0x2f0), one, 1.f, R<float>(Global(0x024f1fcc)), 0.3f));
    }
    // the manager's tickers (+ 0x60, next + 0x38): their own step, then the manager's hook (+ 0x2e0) or its default (0x01fa0240)
    for (u64 t = R<u64>(mgr + 0x60); t != 0; t = R<u64>(t + 0x38)) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(t, 0x48))(t, R<float>(R<u64>(Global(App)) + 0x19c));
        if (const u64 hook = R<u64>(mgr + 0x2e0); hook != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(hook)(t, dt);
        } else {
            CallA(0x01fa0240, mgr, t);
        }
    }
    if (const u8 on = R<u8>(mgr + 0x131) != 0 || R<u8>(mgr + 0x130) != 0; R<u8>(mgr + 0x138) != on) {
        W<u8>(mgr + 0x138, on);
    }
    Voices(mgr, one);
    const float master = R<float>(mgr + 0x12c);
    reinterpret_cast<void(PS4_SYSV_ABI*)(float)>(Global(0x011b97c0))(0.f > master ? 0.f : (master >= one ? 1.f : master));
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SoundManagerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    const u64 app = R<u64>(Global(App));
    const u64 mgr = R<u64>(app + 0x100);
    if (MgrOff() || mgr == 0 || R<u64>(R<u64>(mgr) + 0x28) != Global(0x01fa4ca0)) {
        return 0;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(float)>(Global(0x011e2db0))(R<float>(app + 0x190));
    return 1ull << 63;
}

nlohmann::json TaskReport() {
    nlohmann::json out = {{"runs", task_runs.load()}, {"emitters", task_emitters.load()}, {"events", task_events.load()},
                          {"sub", {{"runs", sub_runs.load()}, {"rays", sub_rays.load()}, {"impacts", sub_impacts.load()}}}};
    if (const u64 app = R<u64>(Global(App)); app != 0 && R<u64>(app + 0x100) != 0) {
        const u64 vt = R<u64>(R<u64>(app + 0x100));
        out["manager_vtable"] = fmt::format("{:x}", vt - NativeDraw::ImageBase() + 0x1000000);
        out["manager_pre"] = fmt::format("{:x}", R<u64>(vt + 0x20) - NativeDraw::ImageBase() + 0x1000000);
        out["manager_tick"] = fmt::format("{:x}", R<u64>(vt + 0x28) - NativeDraw::ImageBase() + 0x1000000);
        // the manager's state (same fields with the engine's step: TLG_SOUND_OFF=mgr)
        const u64 mgr = R<u64>(app + 0x100);
        auto count = [](u64 head) {
            u32 n = 0;
            for (u64 o = R<u64>(head); o != 0 && n < 100000; o = R<u64>(o + 0x18)) {
                ++n;
            }
            return n;
        };
        out["manager"] = {{"runs", mgr_runs.load()}, {"placements", mgr_placements.load()}, {"voices_started", mgr_voices_started.load()},
                          {"voices_ended", mgr_voices_ended.load()}, {"bank_loads", mgr_bank_loads.load()}, {"voices_live", R<u32>(mgr + 0x100)},
                          {"records", {count(mgr + 0x298), count(mgr + 0x2a0), count(mgr + 0x2a8), count(mgr + 0x2b0)}},
                          {"scene", R<u32>(mgr + 0x2fc) != 0 ? NameText(R<u32>(mgr + 0x2fc)) : ""}, {"mode", R<u32>(mgr + 0x300)},
                          {"params", {R<float>(mgr + 0x304), R<float>(mgr + 0x308), R<float>(mgr + 0x30c), R<float>(mgr + 0x310),
                                      R<float>(mgr + 0x314), R<float>(mgr + 0x318), R<float>(mgr + 0x31c), R<float>(mgr + 0x320)}},
                          {"fades", {R<float>(mgr + 0x134), R<float>(mgr + 0x2ec), R<float>(mgr + 0x2f0)}}};
    }
    // what the task keeps (same figures with the engine's task: TLG_SOUND_OFF=task)
    if (const u64 task = last_task.load(); task != 0) {
        nlohmann::json pools = nlohmann::json::array();
        for (const u32 base : {0x160u, 0x198u, 0xb8u, 0x1d0u, 0x128u, 0xf0u}) {
            pools.push_back(R<u32>(task + base + 0x30));
        }
        out["pools_live"] = pools;
        out["voices"] = R<u32>(task + 0x228);
        out["active_emitters"] = R<u32>(task + 0x348);
        out["nearby"] = R<u32>(R<u64>(Global(0x06890aa8)) + 0x5c08);
        // (no thread check here: the report runs on the debug server's thread)
        const u64 named = R<u64>(Global(NameTable) + 0x20ull * R<u32>(Global(0x06890ab8)) + 0x18);
        u64 record = 0;
        for (u64 c = named != 0 ? R<u64>(named + 0x18) : 0; c != 0 && R<u64>(Global(0x06886668)) != 0; c = R<u64>(c)) {
            if (c == R<u64>(Global(0x06886668))) {
                record = named;
                break;
            }
        }
        if (record != 0) {
            out["tail_hits"] = R<u32>(record + 0x11c);
            out["tail_mean"] = R<float>(record + 0x120);
            out["camera_mode"] = R<s32>(record + 0x158);
            out["wet_boy"] = R<float>(record + 0x80);
            out["wet_trico"] = R<float>(record + 0xdc);
        }
    }
    return out;
}

} // namespace Core::NativeSound
