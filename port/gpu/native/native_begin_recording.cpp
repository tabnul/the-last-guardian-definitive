// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A8b: BeginRecording (0x01c49540) in stages. Written from the engine's behaviour (documents/tlg/native plan/engine/render-engine/engine.db,
// BeginRecording's line pass), not from decompiler output.
//
// The function runs twice a frame on the render thread: the second call only runs the skinning compute (pass 0) and stays the engine's. The first call (B1..)
// records the frame's async compute work: pending direct dispatches, skinning, three readback groups the game reads back on the CPU (ray casts, AABB tests,
// group C), then submits the async queue.

#include "native/native_intrin.h"
#include "native/native_test_delay.h"
#include <xmmintrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <bit>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#include "native/native_begin_recording.h"
#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_readbacks.h"

#pragma clang fp contract(off)

namespace Core::NativeBeginRecording {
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
u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_BEGIN_RECORDING"); return e != nullptr && e[0] == '1'; }();
    return on;
}

constexpr u64 RenderDevice = 0x0689eed8, EngineCore = 0x069a1b40, Allocators = 0x069ac2c0, SkinnedClass = 0x069b1e28;
constexpr u64 SkinningCompute = 0x01c93730, DispatchDirect = 0x02473340, AsyncMap = 0x02473600, Dispatch = 0x024711c0, WaitForCompute = 0x024712d0,
              CounterReadback = 0x02471530, AsyncCopy = 0x024717c0, OperatorNew = 0x024bd918, ThreadSelf = 0x024bdbd8, Free = 0x024bdc08;

extern "C" uint32_t runtime_thread_tcb_offset(void);
/// The guest thread's TCB (fs:[0] for the engine).
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

/// The engine's lock word release (1 -> 0).
void Unlock(u64 address) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(address)).compare_exchange_strong(held, 0);
}

/// A 32-bit counted engine object (+ 8, 0xdeadc0de once destroyed): add / drop a reference as the engine does.
void AddRef32(u64 object) {
    if (object != 0 && R<u32>(object + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
    }
}
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01cd54c0))(object); // the engine's deferred delete
    }
}

/// Engine arrays {ptr, u32 count, u32 capacity, u32 allocator id}: allocation and growth by the engine's allocators.
u64 AllocatorOf(u64 items) {
    const u32 header = R<u32>(items - 0x10);
    return (header & 0xff) == 10 ? R<u64>(Global(Allocators) + 8ull * (header >> 16)) : 0;
}
u64 Resize(u64 items, u32 allocator_id, u64 bytes) {
    if (items == 0) {
        const u64 allocator = R<u64>(Global(Allocators) + 8ull * allocator_id);
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(allocator, 0x20))(allocator, bytes, 8, 1);
    }
    const u64 allocator = AllocatorOf(items);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Virtual(allocator, 0x28))(allocator, items, bytes, 8, 1);
}
void FreeItems(u64 items) {
    if (items == 0) {
        return;
    }
    const u32 header = R<u32>(items - 0x10);
    const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(Allocators) + 8ull * (header >> 16)) : 0;
    if (allocator != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Virtual(allocator, 0x30))(allocator, items, 1);
    } else {
        W<u8>(items - 0x10, static_cast<u8>(header) | 0x80);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(Free))(items - 0x10);
    }
}

/// The meshes a readback group touches, each once, referenced (the engine's local set on the stack).
struct MeshSet {
    u64 items = 0;
    u32 count = 0, capacity = 0, allocator = 0;
    void Add(u64 mesh) {
        for (u32 i = 0; i < count; ++i) {
            if (R<u64>(items + 8ull * i) == mesh) {
                return;
            }
        }
        const u32 wanted = count + 1;
        if (wanted > capacity) {
            u32 step = (wanted >> 1) + 1;
            step = step >= 0x80000 ? 0x80000 : step;
            u32 grown = step + wanted;
            capacity = grown >= 0x1fffffff ? 0x1fffffff : grown;
            items = Resize(items, allocator, static_cast<u64>(capacity) << 3);
        }
        W<u64>(items + 8ull * count, mesh);
        count = wanted;
        AddRef32(mesh);
    }
    /// The engine's result object keeps this frame's set at `array` (+ 0x40 / count + 0x48 / capacity + 0x4c / allocator + 0x50).
    void CopyInto(u64 array) const {
        for (u32 i = 0; i < R<u32>(array + 8); ++i) {
            const u64 old = R<u64>(R<u64>(array) + 8ull * i);
            if (old != 0) {
                W<u64>(R<u64>(array) + 8ull * i, 0);
                ReleaseRef32(old);
            }
        }
        W<u32>(array + 8, 0);
        if (R<u32>(array + 0xc) != count) {
            W<u32>(array + 0xc, count);
            W<u64>(array, Resize(R<u64>(array), R<u32>(array + 0x10), static_cast<u64>(count) << 3));
        }
        if (count != 0) {
            W<u32>(array + 8, count);
            for (u32 i = 0; i < count; ++i) {
                const u64 mesh = R<u64>(items + 8ull * i);
                W<u64>(R<u64>(array) + 8ull * i, mesh);
                AddRef32(mesh);
            }
        }
    }
    void Release() {
        for (u32 i = 0; i < count; ++i) {
            const u64 mesh = R<u64>(items + 8ull * i);
            if (mesh != 0) {
                W<u64>(items + 8ull * i, 0);
                ReleaseRef32(mesh);
            }
        }
        FreeItems(items);
    }
};

/// The engine's task-service read guard around mesh state (engine core + 0x108: owner thread + 0x248, reader count + 0x23c).
struct TaskReadGuard {
    u64 service;
    bool counted;
    TaskReadGuard() : service(R<u64>(R<u64>(Global(EngineCore)) + 0x108)) {
        counted = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(ThreadSelf))() != R<u64>(service + 0x248);
        if (counted) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x0120d030))(service + 0x23c);
        }
    }
    void Leave() {
        if (reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(ThreadSelf))() != R<u64>(service + 0x248)) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(service + 0x23c)).fetch_sub(1);
        }
    }
};

/// The mesh's GPU buffers holder (a RenderTexture with its buffers, made once per mesh buffer object).
u64 BufferHolder(u64 buffer) {
    u64 holder = R<u64>(buffer + 0x38);
    if (holder == 0) {
        holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(OperatorNew))(0x28);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c80b60))(holder);
        W<u64>(holder, Global(0x026e6e48));
        W<u64>(holder + 0x20, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(0x01c45ba0))(holder, buffer);
        W<u64>(buffer + 0x38, holder);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c45fb0))(holder, R<u64>(R<u64>(Global(RenderDevice)) + 0x2d8), buffer, 0);
    }
    return holder;
}

/// Whether the mesh's class chain (+ 0x18) reaches the skinned mesh class.
bool IsSkinned(u64 mesh) {
    const u64 skinned = R<u64>(Global(SkinnedClass));
    for (u64 cls = R<u64>(mesh + 0x18); cls != 0; cls = R<u64>(cls)) {
        if (cls == skinned) {
            return true;
        }
    }
    return false;
}

void UpdateBuffer(u64 ctx, u64 buffer, u64 source) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(Virtual(ctx, 0xd0))(ctx, buffer, 0, 0, source, 0, 0);
}

/// The group entries' snapshots (the game's lists copied for this frame).
void Snapshot(u64 entry, u64 first, u64 second, u64 third, u64 third_offset) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(first))(entry + 0x10);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(second))(entry + 0x28);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(third))(entry + third_offset);
}

std::atomic<u64> b3_frames{0}, b3_active{0}, b3_entries{0}, b3_boxes{0}, b3_dispatches{0}, b3_skinned{0}, b3_meshes{0};
std::atomic<u64> b4_frames{0}, b4_entries{0}, b4_items{0}, b4_jobs{0}, b4_pass1{0}, b4_kind1{0}, b4_kind2{0};
std::atomic<u64> b5_frames{0}, b5_labels{0}, b5_pool_dry{0};
std::atomic<u64> b1_frames{0}, b1_direct{0}, b2_frames{0}, b2_groups{0}, b2_rays{0}, b2_dispatches{0}, b2_meshes{0};

} // namespace

u64 PS4_SYSV_ABI FrameStart(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r15, frame = c->rsi, sp = c->rsp;
    const u64 async_ctx = R<u64>(R<u64>(R<u64>(Global(RenderDevice)) + 0x2c8) + 0x30258);
    W<u64>(sp + 0x78, async_ctx);
    const u64 pending = rd + 0x2a8;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c4c440))(pending); // collects them under the lock + 0x2bc
    for (u32 i = 0; i < R<u32>(pending + 8); ++i) {
        const u64 entry = R<u64>(pending) + 0x18ull * static_cast<s32>(i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(DispatchDirect))(async_ctx, R<u64>(entry), R<u64>(entry + 8), R<u32>(entry + 0x10));
        b1_direct.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(pending + 8, 0);
    if (R<u32>(pending + 0xc) != 0) {
        W<u32>(pending + 0xc, 0);
        const u64 items = R<u64>(pending);
        u64 resized;
        if (items != 0) {
            const u64 allocator = R<u64>(Global(Allocators) + 8ull * R<u16>(items - 0xe));
            resized = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Virtual(allocator, 0x28))(allocator, items, 0, 8, 1);
        } else {
            const u64 allocator = R<u64>(Global(Allocators) + 8ull * R<u32>(pending + 0x10));
            resized = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(allocator, 0x20))(allocator, 0, 8, 1);
        }
        W<u64>(pending, resized);
    }
    Unlock(rd + 0x2bc);
    W<u64>(sp + 0xb0, frame);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(SkinningCompute))(rd + 0x1ce0, frame, 1);
    c->r14 = frame;
    c->r15 = rd;
    b1_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c496bf);
}

u64 PS4_SYSV_ABI RayGroup(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r15, frame = c->r14, sp = c->rsp;
    const u64 result = R<u64>(frame + 0x31e90);
    W<u32>(rd + 0x2710, 0);
    b2_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(frame + 0x31e38) != 0) {
        const u64 device = R<u64>(Global(RenderDevice));
        const u64 ctx = R<u64>(R<u64>(device + 0x2c8) + 0x30258);
        W<u64>(ctx + 0x1d10, R<u64>(device + 0x1768));
        const u64 hits = R<u64>(rd + 0x2708);
        W<u64>(ctx + 0x2118, hits);
        W<u32>(ctx + 0x2158, 0);
        if (hits != 0) {
            W<u32>(hits + 0x88, 0);
        }
        W<u64>(ctx + 0x21f8, R<u64>(rd + 0x26d0));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01ce57b0))(frame + 0x31e30);
        MeshSet set;
        {
            const u64 slot = R<u64>(GuestTcb() - 0x40);
            set.allocator = slot != 0 ? R<u32>(slot + 0x18) : 0;
        }
        u32 first = 0, groups = 0;
        u64 last_index_view = 0;
        for (u32 g = 0; g < R<u32>(frame + 0x31e38); ++g) {
            const u64 entry = R<u64>(R<u64>(frame + 0x31e30) + 8ull * static_cast<s32>(g));
            Snapshot(entry, 0x01583580, 0x01271ab0, 0x015836b0, 0x58);
            W<u32>(entry + 0x60, 0);
            Unlock(entry + 0x24);
            Unlock(entry + 0x3c);
            Unlock(entry + 0x6c);
            if (R<u32>(entry + 0x18) != 0 && R<u32>(entry + 0x30) != 0) {
                Snapshot(entry, 0x01583580, 0x01271ab0, 0x015836b0, 0x58);
                u32 total = R<u32>(entry + 0x18) + first;
                total = total >= 0x80 ? 0x80 : total;
                for (u32 m = 0; m < R<u32>(entry + 0x30); ++m) {
                    set.Add(R<u64>(R<u64>(entry + 0x28) + 8ull * m));
                }
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(AsyncMap))(R<u64>(rd + 0x26e0), sp + 0x100);
                {
                    u32 rays = R<u32>(entry + 0x18);
                    rays = rays >= 0x80 ? 0x80 : rays;
                    const u64 out = R<u64>(sp + 0x100) + 0x20ull * first;
                    const float half = R<float>(Global(0x024f14e8)), scale = R<float>(Global(0x024f14ec));
                    for (u32 r = 0; r < rays; ++r) {
                        const u64 in = R<u64>(entry + 0x10) + 0x20ull * r;
                        std::memcpy(reinterpret_cast<void*>(out + 0x20ull * r), reinterpret_cast<const void*>(in), 0x10);
                        const u64 src = R<u64>(entry + 0x10) + 0x20ull * r;
                        const float x = R<float>(src + 0x10), y = R<float>(src + 0x14), z = R<float>(src + 0x18);
                        const float length2 = y * y + x * x + z * z;
                        const float estimate = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(length2)));
                        const float factor = (estimate * estimate * length2 + half) * (estimate * scale);
                        W<float>(out + 0x20ull * r + 0x10, factor * x);
                        W<float>(out + 0x20ull * r + 0x14, factor * y);
                        W<float>(out + 0x20ull * r + 0x18, factor * z);
                        W<float>(out + 0x20ull * r + 0x1c, length2 == 0.0f ? 0.0f : length2 * factor);
                    }
                    b2_rays.fetch_add(rays, std::memory_order_relaxed);
                }
                for (u32 m = 0; m < R<u32>(entry + 0x30); ++m) {
                    const u64 mesh = R<u64>(R<u64>(entry + 0x28) + 8ull * static_cast<s32>(m));
                    TaskReadGuard guard;
                    if (mesh == 0 || R<u32>(mesh + 0x30) == 0) {
                        guard.Leave();
                        continue;
                    }
                    const u64 transform = R<u64>(mesh + 0x28);
                    guard.Leave();
                    const u64 owner = IsSkinned(mesh) ? R<u64>(mesh + 0x100) : 0;
                    const u64 buffer = R<u64>(mesh + 0x88) != 0 ? R<u64>(mesh + 0x88) : R<u64>(mesh + 0x80);
                    if (buffer == 0) {
                        continue;
                    }
                    const u64 holder = BufferHolder(buffer);
                    const u64 buffers = R<u64>(holder + 0x20);
                    const u64 index_object = R<u64>(buffers + 0x50);
                    if (index_object == 0) {
                        continue;
                    }
                    const u64 vertices = R<u64>(R<u64>(buffers + 0x48) + 0x38);
                    if (vertices == 0) {
                        continue;
                    }
                    const u64 indices = R<u64>(index_object + 0x38);
                    if (indices == 0) {
                        continue;
                    }
                    u32 triangles = 0;
                    for (u32 k = 0; k < R<u32>(mesh + 0x70); ++k) {
                        triangles += R<u32>(R<u64>(R<u64>(mesh + 0x68) + 8ull * static_cast<s32>(k)) + 0x60);
                    }
                    const u64 who = owner != 0 ? owner : mesh;
                    W<u32>(rd + 0x2670, R<u32>(mesh + 0x50));
                    W<u32>(rd + 0x2674, R<u32>(who + 0x54));
                    W<u32>(rd + 0x2678, triangles);
                    W<u32>(rd + 0x2680, first);
                    W<u32>(rd + 0x2684, total - first);
                    W<u32>(rd + 0x2688, m);
                    W<u32>(rd + 0x268c, g);
                    std::memcpy(reinterpret_cast<void*>(rd + 0x2690), reinterpret_cast<const void*>(transform + 0x70), 0x40);
                    UpdateBuffer(ctx, R<u64>(rd + 0x26d0), rd + 0x2670);
                    W<u64>(ctx + 0x1d18, R<u64>(vertices + 0x28));
                    W<u64>(ctx + 0x1d20, R<u64>(indices + 0x28));
                    W<u64>(ctx + 0x1d28, R<u64>(rd + 0x2700));
                    last_index_view = R<u64>(indices + 0x28);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(Dispatch))(ctx, (triangles + 0x3f) >> 6, 1, 1);
                    W<u32>(rd + 0x2710, 1);
                    b2_dispatches.fetch_add(1, std::memory_order_relaxed);
                }
                Unlock(entry + 0x24);
                Unlock(entry + 0x3c);
                Unlock(entry + 0x6c);
                first = total;
                b2_groups.fetch_add(1, std::memory_order_relaxed);
            }
            groups = R<u32>(frame + 0x31e38);
        }
        if (result != 0) {
            W<u32>(result + 0x58, groups);
            W<u32>(result + 0x5c, first);
            set.CopyInto(result + 0x40);
        }
        NativeReadbacks::NoteRecordedTable(0, frame + 0x31e30); // issue 295: the table these records' group numbers index
        Unlock(frame + 0x31e44);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(WaitForCompute))(ctx);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(CounterReadback))(ctx, R<u64>(rd + 0x26f8), R<u64>(rd + 0x2708));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(AsyncCopy))(ctx, R<u64>(rd + 0x26f0), R<u64>(rd + 0x26e8));
        std::memset(reinterpret_cast<void*>(sp + 0x100), 0, 0x18);
        std::memset(reinterpret_cast<void*>(ctx + 0x1d18), 0, 0x18);
        W<u64>(ctx + 0x2118, 0);
        W<u64>(ctx + 0x1d10, 0);
        W<u64>(ctx + 0x21f8, 0);
        b2_meshes.fetch_add(set.count, std::memory_order_relaxed);
        set.Release();
        // the engine's stack set and last view, read again by the next group's code
        W<u64>(sp + 0x140, set.items);
        W<u32>(sp + 0x148, set.count);
        W<u32>(sp + 0x14c, set.capacity);
        W<u32>(sp + 0x150, set.allocator);
        W<u32>(sp + 0x154, 0);
        if (last_index_view != 0) {
            W<u64>(sp + 0xe8, last_index_view);
        }
    }
    c->r13 = R<u64>(sp + 0x78);
    c->r14 = frame;
    c->r15 = rd;
    W<u64>(sp + 0xa8, rd);
    W<u64>(sp + 0xb0, frame);
    return Global(0x01c4a211);
}

namespace {
/// One AABB dispatch: the constant block (render device + 0x2720 .. + 0x277f), the 4 inputs and the group count.
struct BoxDispatch {
    u8 constants[0x60];
    u64 views[4];
    u32 groups;
};
/// The AABB group's per-mesh dispatches of one entry, from the frame's state; `dry` only describes them (verify mode, after the engine's own run).
template <class Sink>
void BoxEntryDispatches(u64 rd, u64 entry, u32 e, u32 first, u32 total, Sink&& sink) {
    for (u32 m = 0; m < R<u32>(entry + 0x30); ++m) {
        const u64 mesh = R<u64>(R<u64>(entry + 0x28) + 8ull * static_cast<s32>(m));
        const bool skinned = IsSkinned(mesh) && mesh != 0;
        const u64 owner = skinned ? R<u64>(mesh + 0x100) : 0;
        const u64 transform = R<u64>(mesh + 0x28);
        if (transform == 0 || (R<u8>(transform + 0x24) & 1) == 0) {
            continue;
        }
        const u64 buffer = skinned ? R<u64>(mesh + 0x1e0 + 8ull * R<u32>(mesh + 0x1f0)) : (R<u64>(mesh + 0x88) != 0 ? R<u64>(mesh + 0x88) : R<u64>(mesh + 0x80));
        if (buffer == 0) {
            continue;
        }
        const u64 buffers = R<u64>(BufferHolder(buffer) + 0x20);
        const u64 index_object = R<u64>(buffers + 0x50);
        if (index_object == 0) {
            continue;
        }
        const u64 vertices = R<u64>(R<u64>(buffers + 0x48) + 0x38);
        if (vertices == 0) {
            continue;
        }
        const u64 indices = R<u64>(index_object + 0x38);
        if (indices == 0) {
            continue;
        }
        u64 previous = 0;
        if (skinned) {
            const u64 other = R<u64>(mesh + 0x1e0 + 8ull * (R<u32>(mesh + 0x1f0) ^ 1));
            if (other != 0) {
                previous = R<u64>(R<u64>(R<u64>(BufferHolder(other) + 0x20) + 0x48) + 0x38);
            }
        }
        u32 triangles = 0;
        for (u32 k = 0; k < R<u32>(mesh + 0x70); ++k) {
            triangles += R<u32>(R<u64>(R<u64>(mesh + 0x68) + 8ull * static_cast<s32>(k)) + 0x60);
        }
        const u64 who = owner != 0 ? owner : mesh;
        BoxDispatch d{};
        const u32 fields[8] = {R<u32>(mesh + 0x50), R<u32>(who + 0x54), triangles, skinned ? 1u : 0u, first, total - first, m, e};
        std::memcpy(d.constants, fields, sizeof(fields));
        std::memcpy(d.constants + 0x20, reinterpret_cast<const void*>(transform + 0x70), 0x40);
        d.views[0] = R<u64>(vertices + 0x28);
        d.views[1] = previous != 0 ? R<u64>(previous + 0x28) : R<u64>(vertices + 0x28);
        d.views[2] = R<u64>(indices + 0x28);
        d.views[3] = R<u64>(rd + 0x27b0);
        d.groups = (triangles + 0x3f) >> 6;
        sink(d, skinned);
    }
}
bool BoxVerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_BR_VERIFY"); return e != nullptr && std::string{e}.find("b3") != std::string::npos; }();
    return on;
}
std::vector<BoxDispatch> b3_engine_dispatches;
std::atomic<u64> b3v_frames{0}, b3v_dispatches{0}, b3v_count_differ{0}, b3v_constants_differ{0}, b3v_views_differ{0}, b3v_groups_differ{0};
std::atomic<u32> b3v_first_constant{0xffffffffu};
} // namespace

u64 PS4_SYSV_ABI BoxProbe(GuestHooks::MidContext* c) {
    // the engine's dispatch site of the AABB group (verify mode): r13 = the render device, r15 = the async context, ebx = the triangles
    if (BoxVerifyOn()) {
        BoxDispatch d{};
        std::memcpy(d.constants, reinterpret_cast<const void*>(c->r13 + 0x2720), 0x60);
        std::memcpy(d.views, reinterpret_cast<const void*>(c->r15 + 0x1d18), sizeof(d.views));
        d.groups = (static_cast<u32>(c->rbx) + 0x3f) >> 6;
        b3_engine_dispatches.push_back(d);
    }
    return 0;
}

u64 PS4_SYSV_ABI BoxVerifyEnd(GuestHooks::MidContext* c) {
    if (!BoxVerifyOn()) {
        return 0;
    }
    const u64 frame = c->r14;
    const u64 rd = R<u64>(c->rsp + 0xa8);
    const u64 group = frame + 0x31e60;
    std::vector<BoxDispatch> ours;
    bool active = false;
    for (u32 i = 0; i < R<u32>(group + 8); ++i) {
        const u64 entry = R<u64>(R<u64>(group) + 8ull * i);
        active |= R<u32>(entry + 0x18) != 0 && R<u32>(entry + 0x30) != 0;
    }
    if (active) {
        u32 first = 0;
        for (u32 e = 0; e < R<u32>(group + 8); ++e) {
            const u64 entry = R<u64>(R<u64>(group) + 8ull * e);
            if (R<u32>(entry + 0x18) == 0 || R<u32>(entry + 0x30) == 0) {
                continue;
            }
            u32 total = R<u32>(entry + 0x18) + first;
            total = total >= 0x20 ? 0x20 : total;
            BoxEntryDispatches(rd, entry, e, first, total, [&](const BoxDispatch& d, bool) { ours.push_back(d); });
            first = total;
        }
    }
    b3v_frames.fetch_add(1, std::memory_order_relaxed);
    if (ours.size() != b3_engine_dispatches.size()) {
        b3v_count_differ.fetch_add(1, std::memory_order_relaxed);
    }
    const size_t n = std::min(ours.size(), b3_engine_dispatches.size());
    for (size_t k = 0; k < n; ++k) {
        const BoxDispatch& a = ours[k];
        const BoxDispatch& b = b3_engine_dispatches[k];
        if (std::memcmp(a.constants, b.constants, sizeof(a.constants)) != 0) {
            b3v_constants_differ.fetch_add(1, std::memory_order_relaxed);
            for (u32 x = 0; x < sizeof(a.constants); x += 4) {
                if (std::memcmp(a.constants + x, b.constants + x, 4) != 0) {
                    if (x < b3v_first_constant.load()) {
                        b3v_first_constant.store(x);
                    }
                    break;
                }
            }
        }
        if (std::memcmp(a.views, b.views, sizeof(a.views)) != 0) {
            b3v_views_differ.fetch_add(1, std::memory_order_relaxed);
        }
        if (a.groups != b.groups) {
            b3v_groups_differ.fetch_add(1, std::memory_order_relaxed);
        }
    }
    b3v_dispatches.fetch_add(n, std::memory_order_relaxed);
    b3_engine_dispatches.clear();
    return 0;
}

u64 PS4_SYSV_ABI BoxGroup(GuestHooks::MidContext* c) {
    if (LegacyOn() || BoxVerifyOn()) {
        return 0;
    }
    const u64 rd = c->r15, frame = c->r14, sp = c->rsp;
    const u64 result = R<u64>(frame + 0x31e90);
    const u64 group = frame + 0x31e60;
    b3_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(group + 8) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01ce58e0))(group);
        bool active = false;
        for (u32 i = 0; i < R<u32>(group + 8); ++i) {
            const u64 entry = R<u64>(R<u64>(group) + 8ull * static_cast<s32>(i));
            W<u32>(entry + 0x50, 0);
            if (R<u32>(entry + 0x18) != 0 && R<u32>(entry + 0x30) != 0) {
                active = true;
            }
        }
        Unlock(frame + 0x31e74);
        if (active) {
            b3_active.fetch_add(1, std::memory_order_relaxed);
            const u64 device = R<u64>(Global(RenderDevice));
            const u64 ctx = R<u64>(R<u64>(device + 0x2c8) + 0x30258);
            W<u64>(ctx + 0x1d10, R<u64>(device + 0x17a8));
            const u64 hits = R<u64>(rd + 0x27b8);
            W<u64>(ctx + 0x2118, hits);
            W<u32>(ctx + 0x2158, 0);
            if (hits != 0) {
                W<u32>(hits + 0x88, 0);
            }
            W<u64>(ctx + 0x21f8, R<u64>(rd + 0x2780));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01ce58e0))(group);
            MeshSet set;
            {
                const u64 slot = R<u64>(GuestTcb() - 0x40);
                set.allocator = slot != 0 ? R<u32>(slot + 0x18) : 0;
            }
            u32 first = 0;
            for (u32 e = 0; e < R<u32>(group + 8); ++e) {
                const u64 entry = R<u64>(R<u64>(group) + 8ull * static_cast<s32>(e));
                if (R<u32>(entry + 0x18) == 0 || R<u32>(entry + 0x30) == 0) {
                    continue;
                }
                Snapshot(entry, 0x01271980, 0x01271ab0, 0x01271be0, 0x48);
                u32 total = R<u32>(entry + 0x18) + first;
                total = total >= 0x20 ? 0x20 : total;
                for (u32 m = 0; m < R<u32>(entry + 0x30); ++m) {
                    set.Add(R<u64>(R<u64>(entry + 0x28) + 8ull * m));
                }
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(AsyncMap))(R<u64>(rd + 0x2790), sp + 0x140);
                {
                    u32 boxes = R<u32>(entry + 0x18);
                    boxes = boxes >= 0x20 ? 0x20 : boxes;
                    const u64 out = R<u64>(sp + 0x140) + 0x20ull * first;
                    for (u32 b = 0; b < boxes; ++b) {
                        std::memcpy(reinterpret_cast<void*>(out + 0x20ull * b), reinterpret_cast<const void*>(R<u64>(entry + 0x10) + 0x20ull * b), 0x20);
                    }
                    b3_boxes.fetch_add(boxes, std::memory_order_relaxed);
                }
                BoxEntryDispatches(rd, entry, e, first, total, [&](const BoxDispatch& d, bool skinned) {
                    std::memcpy(reinterpret_cast<void*>(rd + 0x2720), d.constants, sizeof(d.constants));
                    UpdateBuffer(ctx, R<u64>(rd + 0x2780), rd + 0x2720);
                    std::memcpy(reinterpret_cast<void*>(sp + 0x140), d.views, sizeof(d.views));
                    std::memcpy(reinterpret_cast<void*>(ctx + 0x1d18), d.views, sizeof(d.views));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(Dispatch))(ctx, d.groups, 1, 1);
                    b3_dispatches.fetch_add(1, std::memory_order_relaxed);
                    if (skinned) {
                        b3_skinned.fetch_add(1, std::memory_order_relaxed);
                    }
                });
                Unlock(entry + 0x24);
                Unlock(entry + 0x3c);
                Unlock(entry + 0x5c);
                first = total;
                b3_entries.fetch_add(1, std::memory_order_relaxed);
            }
            if (result != 0) {
                W<u32>(result + 0x28, R<u32>(group + 8));
                W<u32>(result + 0x2c, first);
                set.CopyInto(result + 0x40);
            }
            NativeReadbacks::NoteRecordedTable(1, group); // issue 295: the table these records' group numbers index
            Unlock(frame + 0x31e74);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(WaitForCompute))(ctx);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(CounterReadback))(ctx, R<u64>(rd + 0x27a8), R<u64>(rd + 0x27b8));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(AsyncCopy))(ctx, R<u64>(rd + 0x27a0), R<u64>(rd + 0x2798));
            std::memset(reinterpret_cast<void*>(sp + 0xe0), 0, 0x18);
            std::memset(reinterpret_cast<void*>(ctx + 0x1d18), 0, 0x18);
            W<u64>(ctx + 0x2118, 0);
            W<u64>(ctx + 0x1d10, 0);
            W<u64>(ctx + 0x21f8, 0);
            b3_meshes.fetch_add(set.count, std::memory_order_relaxed);
            set.Release();
            W<u64>(sp + 0x100, set.items);
            W<u32>(sp + 0x108, set.count);
            W<u32>(sp + 0x10c, set.capacity);
            W<u32>(sp + 0x110, set.allocator);
            W<u32>(sp + 0x114, 0);
        }
    }
    c->rax = R<u64>(frame + 0x31e90);
    c->r13 = R<u64>(sp + 0x78);
    c->r14 = frame;
    c->r15 = rd;
    W<u64>(sp + 0xa8, rd);
    W<u64>(sp + 0xb0, frame);
    return Global(0x01c4add8);
}

namespace {
/// The skinned mesh's GPU inputs for group C: current vertices, previous vertices (0 when none), indices, triangles, the 4x4 + 4x4 matrices. False when skipped.
struct SkinnedInputs {
    u64 vertices, previous, indices, owner;
    u32 triangles;
    u8 matrices[0x40];
};
bool GatherSkinned(u64 mesh, bool with_previous, SkinnedInputs& out) {
    TaskReadGuard guard;
    if (mesh == 0 || R<u32>(mesh + 0x30) == 0 || !IsSkinned(mesh)) {
        guard.Leave();
        return false;
    }
    std::memcpy(out.matrices, reinterpret_cast<const void*>(R<u64>(mesh + 0x28) + 0x70), 0x40);
    guard.Leave();
    const u64 buffer = R<u64>(mesh + 0x1e0 + 8ull * R<u32>(mesh + 0x1f0));
    if (buffer == 0) {
        return false;
    }
    out.owner = R<u64>(mesh + 0x100);
    const u64 buffers = R<u64>(BufferHolder(buffer) + 0x20);
    const u64 index_object = R<u64>(buffers + 0x50);
    if (index_object == 0) {
        return false;
    }
    out.vertices = R<u64>(R<u64>(buffers + 0x48) + 0x38);
    if (out.vertices == 0) {
        return false;
    }
    out.indices = R<u64>(index_object + 0x38);
    if (out.indices == 0) {
        return false;
    }
    out.previous = 0;
    if (with_previous) {
        const u64 other = R<u64>(mesh + 0x1e0 + 8ull * (R<u32>(mesh + 0x1f0) ^ 1));
        if (other != 0) {
            out.previous = R<u64>(R<u64>(R<u64>(BufferHolder(other) + 0x20) + 0x48) + 0x38);
        }
    }
    out.triangles = 0;
    for (u32 k = 0; k < R<u32>(mesh + 0x70); ++k) {
        out.triangles += R<u32>(R<u64>(R<u64>(mesh + 0x68) + 8ull * static_cast<s32>(k)) + 0x60);
    }
    return true;
}
} // namespace

u64 PS4_SYSV_ABI ItemGroup(GuestHooks::MidContext* c) {
    BoxVerifyEnd(c); // B3's verify end sits at this address
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r15, frame = c->r14, sp = c->rsp;
    const u64 result = c->rax;
    const u64 group = frame + 0x31e48;
    b4_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(group + 8) != 0) {
        const u64 device = R<u64>(Global(RenderDevice));
        const u64 ctx = R<u64>(R<u64>(device + 0x2c8) + 0x30258);
        const u64 counters[4] = {R<u64>(rd + 0x2850), R<u64>(rd + 0x2878), R<u64>(rd + 0x2898), R<u64>(rd + 0x28b8)};
        std::memcpy(reinterpret_cast<void*>(ctx + 0x2118), counters, sizeof(counters));
        std::memset(reinterpret_cast<void*>(ctx + 0x2158), 0, 0x10);
        for (u32 k = 0; k < 4; ++k) {
            if (counters[k] != 0) {
                W<u32>(counters[k] + 0x88, R<u32>(Global(0x025384f0) + 4ull * k));
            }
        }
        W<u64>(ctx + 0x21f8, R<u64>(rd + 0x2820));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c995b0))(group);
        // the job list (0x20 bytes each: entry, index, first item, items, has kind 1, has kind 2), from the thread's allocator
        u32 job_capacity = R<u32>(group + 8);
        u32 allocator = 0;
        {
            const u64 slot = R<u64>(GuestTcb() - 0x40);
            allocator = slot != 0 ? R<u32>(slot + 0x18) : 0;
        }
        u64 jobs = Resize(0, allocator, static_cast<u64>(job_capacity) << 5);
        u32 job_count = 0;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(AsyncMap))(R<u64>(rd + 0x2830), sp + 0xc8);
        u32 first = 0, kind1 = 0, kind2 = 0;
        for (u32 e = 0; e < R<u32>(group + 8); ++e) {
            const u64 entry = R<u64>(R<u64>(group) + 8ull * static_cast<s32>(e));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x012819c0))(entry + 0x30);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01271ab0))(entry + 0x18);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01281af0))(entry + 0x48);
            for (u32 k = 0; k < R<u32>(entry + 0x38); ++k) {
                W<u32>(R<u64>(entry + 0x30) + 0xf0ull * static_cast<s32>(k) + 0x60, 0);
            }
            W<u32>(entry + 0x50, 0);
            Unlock(entry + 0x44);
            Unlock(entry + 0x2c);
            Unlock(entry + 0x5c);
            if (R<u64>(entry + 0x10) == 0 || R<u32>(entry + 0x38) == 0) {
                continue;
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x012819c0))(entry + 0x30);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01271ab0))(entry + 0x18);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01281af0))(entry + 0x48);
            u32 total = R<u32>(entry + 0x38) + first;
            total = total >= 0x100 ? 0x100 : total;
            const u32 count = total - first;
            u32 has1 = 0, has2 = 0;
            for (u32 k = 0; k < count; ++k) {
                const u64 item = R<u64>(entry + 0x30) + 0xf0ull * static_cast<s32>(k);
                const u64 out = R<u64>(sp + 0xc8) + 0x70ull * (first + k);
                W<u32>(out + 0x00, R<u32>(item + 0x38));
                W<u32>(out + 0x04, R<u32>(item + 0x30));
                W<u32>(out + 0x08, R<u32>(item + 0x34));
                W<u32>(out + 0x0c, R<u32>(item + 0x3c));
                std::memcpy(reinterpret_cast<void*>(out + 0x20), reinterpret_cast<const void*>(item + 0x40), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + 0x30), reinterpret_cast<const void*>(item + 0x50), 0x10);
                W<u32>(out + 0x10, R<u32>(item + 0xb0));
                std::memcpy(reinterpret_cast<void*>(out + 0x40), reinterpret_cast<const void*>(item + 0xc0), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + 0x50), reinterpret_cast<const void*>(item + 0xd0), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + 0x60), reinterpret_cast<const void*>(item), 0x10);
                if (R<u32>(item + 0x3c) != 0) {
                    has1 = 1;
                    ++kind1;
                }
                if (R<u32>(item + 0xb0) != 0) {
                    has2 = 1;
                    ++kind2;
                }
            }
            Unlock(entry + 0x44);
            Unlock(entry + 0x2c);
            Unlock(entry + 0x5c);
            const u32 wanted = job_count + 1;
            if (wanted > job_capacity) {
                u32 step = (wanted >> 1) + 1;
                step = step >= 0x20000 ? 0x20000 : step;
                const u32 grown = step + wanted;
                job_capacity = grown >= 0x1fffffff ? 0x1fffffff : grown;
                jobs = Resize(jobs, allocator, static_cast<u64>(job_capacity) << 5);
            }
            const u64 job = jobs + 0x20ull * job_count;
            W<u64>(job, entry);
            W<u32>(job + 0x08, e);
            W<u32>(job + 0x0c, first);
            W<u32>(job + 0x10, count);
            W<u32>(job + 0x14, has1);
            W<u32>(job + 0x18, has2);
            job_count = wanted;
            first = total;
            b4_entries.fetch_add(1, std::memory_order_relaxed);
            b4_items.fetch_add(count, std::memory_order_relaxed);
        }
        const auto constants = [&](const SkinnedInputs& in, u64 mesh, u64 job, u32 sub) {
            W<u32>(rd + 0x27c0, R<u32>(mesh + 0x50));
            W<u32>(rd + 0x27c4, R<u32>((in.owner != 0 ? in.owner : mesh) + 0x54));
            W<u32>(rd + 0x27c8, in.triangles);
            W<u32>(rd + 0x27d0, R<u32>(job + 0x0c));
            W<u32>(rd + 0x27d4, R<u32>(job + 0x10));
            W<u32>(rd + 0x27d8, sub);
            W<u32>(rd + 0x27dc, R<u32>(job + 0x08));
            std::memcpy(reinterpret_cast<void*>(rd + 0x27e0), in.matrices, 0x40);
        };
        const auto run = [&](const u64 (&views)[5], u64 shader, u32 groups) {
            std::memcpy(reinterpret_cast<void*>(sp + 0x100), views, sizeof(views));
            std::memcpy(reinterpret_cast<void*>(ctx + 0x1d18), views, sizeof(views));
            W<u64>(ctx + 0x1d10, R<u64>(R<u64>(Global(RenderDevice)) + shader));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(Dispatch))(ctx, groups, 1, 1);
        };
        if (job_count != 0) {
            // pass 1: the entry's own mesh (+ 0x10), over its items
            for (u32 j = 0; j < job_count; ++j) {
                const u64 job = jobs + 0x20ull * j;
                const u64 mesh = R<u64>(R<u64>(job) + 0x10);
                SkinnedInputs in{};
                if (!GatherSkinned(mesh, false, in)) {
                    continue;
                }
                constants(in, mesh, job, 0);
                UpdateBuffer(ctx, R<u64>(rd + 0x2820), rd + 0x27c0);
                const u64 views[5] = {R<u64>(in.vertices + 0x28), R<u64>(in.indices + 0x28), R<u64>(rd + 0x2848), 0, 0};
                run(views, 0x1778, (R<u32>(job + 0x10) + 0x3f) >> 6);
                b4_pass1.fetch_add(1, std::memory_order_relaxed);
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(WaitForCompute))(ctx);
            W<u64>(ctx + 0x2118, 0);
            W<u32>(ctx + 0x2158, 0);
            // pass 2: every mesh of the entry (+ 0x18 list, or + 0x10 alone)
            for (u32 j = 0; j < job_count; ++j) {
                const u64 job = jobs + 0x20ull * j;
                const u64 entry = R<u64>(job);
                MeshSet list;
                {
                    const u64 slot = R<u64>(GuestTcb() - 0x40);
                    list.allocator = slot != 0 ? R<u32>(slot + 0x18) : 0;
                }
                const u32 meshes = R<u32>(entry + 0x20);
                if (meshes == 0) {
                    list.capacity = 2;
                    list.items = Resize(0, list.allocator, 2ull << 3);
                    W<u64>(list.items, R<u64>(entry + 0x10));
                    list.count = 1;
                    AddRef32(R<u64>(entry + 0x10));
                } else {
                    list.capacity = meshes;
                    list.items = Resize(0, list.allocator, static_cast<u64>(meshes) << 3);
                    for (u32 m = 0; m < meshes; ++m) {
                        const u64 mesh = R<u64>(R<u64>(entry + 0x18) + 8ull * m);
                        W<u64>(list.items + 8ull * m, mesh);
                        AddRef32(mesh);
                    }
                    list.count = meshes;
                }
                for (u32 m = 0; m < list.count; ++m) {
                    const u64 mesh = R<u64>(list.items + 8ull * static_cast<s32>(m));
                    SkinnedInputs in{};
                    if (!GatherSkinned(mesh, true, in)) {
                        continue;
                    }
                    constants(in, mesh, job, m);
                    const u32 groups = (in.triangles + 0x3f) >> 6;
                    if (R<u32>(job + 0x14) != 0) {
                        UpdateBuffer(ctx, R<u64>(rd + 0x2820), rd + 0x27c0);
                        const u64 views[5] = {R<u64>(in.vertices + 0x28), R<u64>(in.indices + 0x28), R<u64>(rd + 0x2848), R<u64>(rd + 0x2858), 0};
                        run(views, 0x1788, groups);
                        b4_kind1.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (R<u32>(job + 0x18) != 0) {
                        UpdateBuffer(ctx, R<u64>(rd + 0x2820), rd + 0x27c0);
                        const u64 views[5] = {R<u64>(in.vertices + 0x28), in.previous != 0 ? R<u64>(in.previous + 0x28) : R<u64>(in.vertices + 0x28),
                                              R<u64>(in.indices + 0x28), R<u64>(rd + 0x2848), R<u64>(rd + 0x2858)};
                        run(views, 0x1798, groups);
                        b4_kind2.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                list.Release();
            }
            b4_jobs.fetch_add(job_count, std::memory_order_relaxed);
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(WaitForCompute))(ctx);
            W<u64>(ctx + 0x2118, 0);
            W<u32>(ctx + 0x2158, 0);
        }
        if (result != 0) {
            W<u32>(result + 0x88, R<u32>(group + 8));
            W<u32>(result + 0x8c, first);
            W<u32>(result + 0x90, kind2);
            W<u32>(result + 0xa0, kind1);
        }
        NativeReadbacks::NoteRecordedTable(2, group); // issue 295: the table these records' group numbers index
        Unlock(frame + 0x31e5c);
        using Copy = void(PS4_SYSV_ABI*)(u64, u64, u64);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(WaitForCompute))(ctx);
        reinterpret_cast<Copy>(Global(AsyncCopy))(ctx, R<u64>(rd + 0x2840), R<u64>(rd + 0x2838));
        reinterpret_cast<Copy>(Global(CounterReadback))(ctx, R<u64>(rd + 0x2870), R<u64>(rd + 0x2878));
        reinterpret_cast<Copy>(Global(AsyncCopy))(ctx, R<u64>(rd + 0x2868), R<u64>(rd + 0x2860));
        reinterpret_cast<Copy>(Global(CounterReadback))(ctx, R<u64>(rd + 0x2890), R<u64>(rd + 0x2898));
        reinterpret_cast<Copy>(Global(AsyncCopy))(ctx, R<u64>(rd + 0x2888), R<u64>(rd + 0x2880));
        reinterpret_cast<Copy>(Global(CounterReadback))(ctx, R<u64>(rd + 0x28b0), R<u64>(rd + 0x28b8));
        reinterpret_cast<Copy>(Global(AsyncCopy))(ctx, R<u64>(rd + 0x28a8), R<u64>(rd + 0x28a0));
        std::memset(reinterpret_cast<void*>(sp + 0x140), 0, 0x28);
        std::memset(reinterpret_cast<void*>(sp + 0x100), 0, 0x20);
        std::memset(reinterpret_cast<void*>(ctx + 0x1d18), 0, 0x28);
        std::memset(reinterpret_cast<void*>(ctx + 0x2118), 0, 0x20);
        W<u64>(ctx + 0x1d10, 0);
        W<u64>(ctx + 0x21f8, 0);
        FreeItems(jobs);
    }
    c->r13 = R<u64>(sp + 0x78);
    c->r14 = frame;
    c->r15 = rd;
    W<u64>(sp + 0xa8, rd);
    W<u64>(sp + 0xb0, frame);
    return Global(0x01c4c2f8);
}

namespace {
int TrailingOnes(u64 v) {
    return static_cast<int>(std::countr_zero(~v)); // 64 when all set, like tzcnt of 0
}
/// The label pool (render device + 0x2c8): 0x10118 the words, 0x10120 + 16 * w the 128-bit use mask of word group w, 0x10220 the full mask over the groups.
/// The engine's own rules, kept as they are (a group's upper half is found but its lower half marked).
u64 TakeLabel(u64 pool) {
    const u64 full0 = R<u64>(pool + 0x10220), full1 = R<u64>(pool + 0x10228);
    if ((~full0 | full1) == 0) {
        return 0;
    }
    const int group = full0 == ~0ull ? TrailingOnes(full1) + 0x40 : TrailingOnes(full0);
    const u64 masks = pool + 0x10120 + 16ull * static_cast<u32>(group);
    const u64 low = R<u64>(masks), high = R<u64>(masks + 8);
    const int bit = low != ~0ull ? TrailingOnes(low) : TrailingOnes(high) + 0x40;
    const int index = group * 0x80 + bit;
    if (index > 0x7ff) {
        return 0;
    }
    const u64 now = low | (1ull << (bit & 0x3f));
    W<u64>(masks + 8, high);
    W<u64>(masks, now);
    if ((~now | high) == 0) {
        W<u64>(pool + 0x10228, full1);
        W<u64>(pool + 0x10220, full0 | (1ull << (group & 0x3f)));
    }
    return index < 0 ? 0 : R<u64>(pool + 0x10118) + 8ull * static_cast<u32>(index);
}
} // namespace

u64 PS4_SYSV_ABI Finish(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r15;
    b5_frames.fetch_add(1, std::memory_order_relaxed);
    Core::TestDelay::NoteQueryGen(); // decoupling stage 1: one query generation (B2-B4 recorded, B5 label next)
    if (R<u64>(rd + 0x2c0) == 0) {
        const u64 label = TakeLabel(R<u64>(rd + 0x2c8));
        if (label == 0) {
            b5_pool_dry.fetch_add(1, std::memory_order_relaxed);
            NativeReadbacks::NoteRecordingSubmitted();
            return 0; // the engine's path (it writes through the null word)
        }
        W<u64>(label, 1);
        W<u64>(rd + 0x2c0, label);
        b5_labels.fetch_add(1, std::memory_order_relaxed);
    }
    // issue 295: the table copies of this recording belong to the records the reader reads after this submit's label. Noted before the submit: the label still
    // says "pending" (the reader set it after its last read), so no read can pass it before this unit is done.
    NativeReadbacks::NoteRecordingSubmitted();
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(0x02472ed0))(c->r13, R<u64>(rd + 0x2c0)); // the async queue submit, its label word gets 0x11
    W<u8>(Global(0x067d6b20), 1);
    c->rax = R<u64>(Global(0x02700698));
    return Global(0x01c4c415);
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"b1_frame_start", {{"frames", b1_frames.load()}, {"direct_dispatches", b1_direct.load()}}},
            {"b2_ray_group", {{"frames", b2_frames.load()}, {"groups", b2_groups.load()}, {"rays", b2_rays.load()}, {"dispatches", b2_dispatches.load()},
                              {"meshes", b2_meshes.load()}}},
            {"b3_box_group", {{"frames", b3_frames.load()}, {"active", b3_active.load()}, {"entries", b3_entries.load()}, {"boxes", b3_boxes.load()},
                              {"dispatches", b3_dispatches.load()}, {"skinned", b3_skinned.load()}, {"meshes", b3_meshes.load()}}},
            {"b4_item_group", {{"frames", b4_frames.load()}, {"entries", b4_entries.load()}, {"items", b4_items.load()}, {"jobs", b4_jobs.load()},
                               {"pass1", b4_pass1.load()}, {"kind1", b4_kind1.load()}, {"kind2", b4_kind2.load()}}},
            {"b5_finish", {{"frames", b5_frames.load()}, {"labels", b5_labels.load()}, {"pool_dry", b5_pool_dry.load()}}},
            {"b3_verify", {{"frames", b3v_frames.load()}, {"dispatches", b3v_dispatches.load()}, {"count_differ", b3v_count_differ.load()},
                           {"constants_differ", b3v_constants_differ.load()}, {"first_constant", b3v_first_constant.load()}, {"views_differ", b3v_views_differ.load()},
                           {"groups_differ", b3v_groups_differ.load()}}}};
}

} // namespace Core::NativeBeginRecording
