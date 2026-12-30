// SPDX-License-Identifier: GPL-2.0-or-later
// BeginRecording in stages. Written from the engine's behaviour,
// not from decompiler output.
//
// The function runs twice a frame on the render thread: the second call only runs the skinning compute (pass 0) and stays the engine's. The first call (B1..)
// records the frame's async compute work: pending direct dispatches, skinning, three readback groups the game reads back on the CPU (ray casts, AABB tests,
// group C), then submits the async queue.

#include "arico/binding/native_guest.h"
#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_test_delay.h"
#include <xmmintrin.h>

#include <atomic>
#include <cstring>
#include <algorithm>
#include <bit>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#include "arico/frame/native_begin_recording.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/native_readbacks.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/draw_item.h"
#include "arico/binding/frame_stack.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/mesh_tests.h"
#include "arico/binding/object_functions.h"
#include "arico/binding/render_device.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/world.h"

#pragma clang fp contract(off)

namespace Core::NativeBeginRecording {

using namespace Core::Binding;
namespace {

using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::Vcall;
using NativeGuest::W;

/// The engine's lock word release (1 -> 0).
void Unlock(u64 address) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(address)).compare_exchange_strong(held, 0);
}

/// A 32-bit counted engine object (+ 8, 0xdeadc0de once destroyed): add / drop a reference as the engine does.
void AddRef32(u64 object) {
    if (object != 0 && R<u32>(object + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references))).fetch_add(1);
    }
}
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (NativeGuest::ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::DeferredDelete))(object); // the engine's deferred delete
    }
}

/// Engine arrays {ptr, u32 count, u32 capacity, u32 allocator id}: allocation and growth by the engine's allocators.
u64 AllocatorOf(u64 items) {
    const u32 header = NativeGuest::BlockWord(items);
    return (header & 0xff) == 10 ? R<u64>(Global(At::Allocators) + 8ull * (header >> 16)) : 0;
}
u64 Resize(u64 items, u32 allocator_id, u64 bytes) {
    if (items == 0) {
        const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * allocator_id);
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 8, 1);
    }
    const u64 allocator = AllocatorOf(items);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, items, bytes, 8, 1);
}
void FreeItems(u64 items) {
    if (items == 0) {
        return;
    }
    const u32 header = NativeGuest::BlockWord(items);
    const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(At::Allocators) + 8ull * (header >> 16)) : 0;
    if (allocator != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, free)))(allocator, items, 1);
    } else {
        W<u8>(NativeGuest::BlockHeader(items), static_cast<u8>(header) | 0x80);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::Free))(NativeGuest::BlockHeader(items));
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
        for (u32 i = 0; i < R<u32>(array + offsetof(GameArray, count)); ++i) {
            const u64 old = R<u64>(R<u64>(array) + 8ull * i);
            if (old != 0) {
                W<u64>(R<u64>(array) + 8ull * i, 0);
                ReleaseRef32(old);
            }
        }
        W<u32>(array + offsetof(GameArray, count), 0);
        if (R<u32>(array + offsetof(GameArray, capacity)) != count) {
            W<u32>(array + offsetof(GameArray, capacity), count);
            W<u64>(array, Resize(R<u64>(array), R<u32>(array + offsetof(GameArray, allocator)), static_cast<u64>(count) << 3));
        }
        if (count != 0) {
            W<u32>(array + offsetof(GameArray, count), count);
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
    TaskReadGuard() : service(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world))) {
        counted = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(At::ThreadSelf))() != R<u64>(service + offsetof(World, writer_thread));
        if (counted) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::ReaderLock))(service + offsetof(World, readers));
        }
    }
    void Leave() {
        if (reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(At::ThreadSelf))() != R<u64>(service + offsetof(World, writer_thread))) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(service + offsetof(World, readers))).fetch_sub(1);
        }
    }
};

/// The mesh's GPU buffers holder (a RenderTexture with its buffers, made once per mesh buffer object).
u64 BufferHolder(u64 buffer) {
    u64 holder = R<u64>(buffer + offsetof(MeshBuffer, holder));
    if (holder == 0) {
        holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(At::OperatorNew))(sizeof(MeshBufferHolder));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::LightBufferConstruct))(holder);
        W<u64>(holder, Global(At::BufferHolderFunctions));
        W<u64>(holder + offsetof(MeshBufferHolder, buffers), 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::SetBufferHolder))(holder, buffer);
        W<u64>(buffer + offsetof(MeshBuffer, holder), holder);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::MakeBufferHolder))(holder, R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, context)), buffer, 0);
    }
    return holder;
}

/// Whether the mesh's class chain (+ 0x18) reaches the skinned mesh class.
bool IsSkinned(u64 mesh) {
    const u64 skinned = R<u64>(Global(At::SkinnedClass));
    for (u64 cls = R<u64>(mesh + offsetof(DrawItem, class_record)); cls != 0; cls = R<u64>(cls)) {
        if (cls == skinned) {
            return true;
        }
    }
    return false;
}

void UpdateBuffer(u64 ctx, u64 buffer, u64 source) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, buffer, 0, 0, source, 0, 0);
}

/// The group entries' snapshots (the game's lists copied for this frame).
void Snapshot(u64 entry, u64 first, u64 second, u64 third, u64 third_offset) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(first))(entry + offsetof(RayTestGroup, rays));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(second))(entry + offsetof(RayTestGroup, meshes));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(third))(entry + third_offset);
}

std::atomic<u64> b3_frames{0}, b3_active{0}, b3_entries{0}, b3_boxes{0}, b3_dispatches{0}, b3_skinned{0}, b3_meshes{0};
std::atomic<u64> b4_frames{0}, b4_entries{0}, b4_items{0}, b4_jobs{0}, b4_pass1{0}, b4_kind1{0}, b4_kind2{0};
std::atomic<u64> b5_frames{0}, b5_labels{0}, b5_pool_dry{0};
std::atomic<u64> b1_frames{0}, b1_direct{0}, b2_frames{0}, b2_groups{0}, b2_rays{0}, b2_dispatches{0}, b2_meshes{0};

} // namespace

u64 PS4_SYSV_ABI FrameStart(GuestHooks::MidContext* c) {
    const u64 rd = c->r15, frame = c->rsi, sp = c->rsp;
    const u64 async_ctx = R<u64>(R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, graphics_device)) + offsetof(GraphicsDevice, async_context));
    W<u64>(sp + offsetof(RecordingStartStack, async_context), async_ctx);
    const u64 pending = rd + offsetof(Binding::RenderDevice, direct_dispatches);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::CollectPending))(pending); // collects them under their lock
    for (u32 i = 0; i < R<u32>(pending + offsetof(GameArray, count)); ++i) {
        const u64 entry = R<u64>(pending) + sizeof(DirectDispatch) * static_cast<s32>(i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::DispatchDirect))(async_ctx, R<u64>(entry + offsetof(DirectDispatch, first_value)), R<u64>(entry + offsetof(DirectDispatch, second_value)),
                                                                                              R<u32>(entry + offsetof(DirectDispatch, third_value)));
        b1_direct.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(pending + offsetof(GameArray, count), 0);
    if (R<u32>(pending + offsetof(GameArray, capacity)) != 0) {
        W<u32>(pending + offsetof(GameArray, capacity), 0);
        const u64 items = R<u64>(pending);
        u64 resized;
        if (items != 0) {
            const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * NativeGuest::AllocatorIndexOf(items));
            resized = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, items, 0, 8, 1);
        } else {
            const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * R<u32>(pending + offsetof(GameArray, allocator)));
            resized = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, 0, 8, 1);
        }
        W<u64>(pending, resized);
    }
    Unlock(rd + offsetof(Binding::RenderDevice, direct_dispatches.lock));
    W<u64>(sp + offsetof(RecordingStartStack, frame_data), frame);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(At::SkinningCompute))(rd + offsetof(Binding::RenderDevice, skinning_state), frame, 1);
    c->r14 = frame;
    c->r15 = rd;
    b1_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::FrameStartEnd);
}

u64 PS4_SYSV_ABI RayGroup(GuestHooks::MidContext* c) {
    const u64 rd = c->r15, frame = c->r14, sp = c->rsp;
    const u64 result = R<u64>(frame + offsetof(FrameData, test_results));
    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.dispatched), 0);
    b2_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(frame + offsetof(FrameData, ray_test_groups.count)) != 0) {
        const u64 device = R<u64>(Global(At::RenderDevice));
        const u64 ctx = R<u64>(R<u64>(device + offsetof(Binding::RenderDevice, graphics_device)) + offsetof(GraphicsDevice, async_context));
        W<u64>(ctx + offsetof(AsyncContext, compute_shader), R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[118].shader)));
        const u64 hits = R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.hit_view));
        W<u64>(ctx + offsetof(AsyncContext, compute_outputs), hits);
        W<u32>(ctx + offsetof(AsyncContext, output_start_counts), 0);
        if (hits != 0) {
            W<u32>(hits + offsetof(GpuOutputView, count), 0);
        }
        W<u64>(ctx + offsetof(AsyncContext, constant_buffers[0]), R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.constant_buffer)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeRayTestGroups))(frame + offsetof(FrameData, ray_test_groups));
        MeshSet set;
        {
            const u64 slot = R<u64>(NativeGuest::ThreadAllocatorPlace());
            set.allocator = slot != 0 ? R<u32>(slot + offsetof(ThreadAllocatorSlot, allocator)) : 0;
        }
        u32 first = 0, groups = 0;
        u64 last_index_view = 0;
        for (u32 g = 0; g < R<u32>(frame + offsetof(FrameData, ray_test_groups.count)); ++g) {
            const u64 entry = R<u64>(R<u64>(frame + offsetof(FrameData, ray_test_groups.data)) + 8ull * static_cast<s32>(g));
            Snapshot(entry, At::RayEntryFirstCallback, At::SharedEntryCallback, At::RayEntryLastCallback, offsetof(RayTestGroup, results));
            W<u32>(entry + offsetof(RayTestGroup, results.count), 0);
            Unlock(entry + offsetof(RayTestGroup, rays.lock));
            Unlock(entry + offsetof(RayTestGroup, meshes.lock));
            Unlock(entry + offsetof(RayTestGroup, results.lock));
            if (R<u32>(entry + offsetof(RayTestGroup, rays.count)) != 0 && R<u32>(entry + offsetof(RayTestGroup, meshes.count)) != 0) {
                Snapshot(entry, At::RayEntryFirstCallback, At::SharedEntryCallback, At::RayEntryLastCallback, offsetof(RayTestGroup, results));
                u32 total = R<u32>(entry + offsetof(RayTestGroup, rays.count)) + first;
                total = total >= 0x80 ? 0x80 : total;
                for (u32 m = 0; m < R<u32>(entry + offsetof(RayTestGroup, meshes.count)); ++m) {
                    set.Add(R<u64>(R<u64>(entry + offsetof(RayTestGroup, meshes.data)) + 8ull * m));
                }
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::AsyncMap))(R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.input_buffer)), sp + offsetof(RecordingStartStack, first_block));
                {
                    u32 rays = R<u32>(entry + offsetof(RayTestGroup, rays.count));
                    rays = rays >= 0x80 ? 0x80 : rays;
                    const u64 out = R<u64>(sp + offsetof(RecordingStartStack, first_block)) + sizeof(TestRay) * first;
                    const float half = R<float>(Global(At::NumberMinus3_19)), scale = R<float>(Global(At::NumberMinus0_5_19));
                    for (u32 r = 0; r < rays; ++r) {
                        const u64 in = R<u64>(entry + offsetof(RayTestGroup, rays.data)) + sizeof(TestRay) * r;
                        std::memcpy(reinterpret_cast<void*>(out + sizeof(TestRay) * r), reinterpret_cast<const void*>(in), 0x10);
                        const u64 src = R<u64>(entry + offsetof(RayTestGroup, rays.data)) + sizeof(TestRay) * r;
                        const float x = R<float>(src + offsetof(TestRay, direction)), y = R<float>(src + offsetof(TestRay, direction[1])), z = R<float>(src + offsetof(TestRay, direction[2]));
                        const float length2 = y * y + x * x + z * z;
                        const float estimate = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(length2)));
                        const float factor = (estimate * estimate * length2 + half) * (estimate * scale);
                        W<float>(out + sizeof(TestRay) * r + offsetof(TestRay, direction), factor * x);
                        W<float>(out + sizeof(TestRay) * r + offsetof(TestRay, direction[1]), factor * y);
                        W<float>(out + sizeof(TestRay) * r + offsetof(TestRay, direction[2]), factor * z);
                        W<float>(out + sizeof(TestRay) * r + offsetof(TestRay, length), length2 == 0.0f ? 0.0f : length2 * factor);
                    }
                    b2_rays.fetch_add(rays, std::memory_order_relaxed);
                }
                for (u32 m = 0; m < R<u32>(entry + offsetof(RayTestGroup, meshes.count)); ++m) {
                    const u64 mesh = R<u64>(R<u64>(entry + offsetof(RayTestGroup, meshes.data)) + 8ull * static_cast<s32>(m));
                    TaskReadGuard guard;
                    if (mesh == 0 || R<u32>(mesh + offsetof(DrawItem, live)) == 0) {
                        guard.Leave();
                        continue;
                    }
                    const u64 transform = R<u64>(mesh + offsetof(DrawItem, node));
                    guard.Leave();
                    const u64 owner = IsSkinned(mesh) ? R<u64>(mesh + offsetof(DrawItem, skin_slot_flags)) : 0;
                    const u64 buffer = R<u64>(mesh + offsetof(DrawItem, preferred_model)) != 0 ? R<u64>(mesh + offsetof(DrawItem, preferred_model)) : R<u64>(mesh + offsetof(DrawItem, model));
                    if (buffer == 0) {
                        continue;
                    }
                    const u64 holder = BufferHolder(buffer);
                    const u64 buffers = R<u64>(holder + offsetof(MeshBufferHolder, buffers));
                    const u64 index_object = R<u64>(buffers + offsetof(GpuBuffers, index_object));
                    if (index_object == 0) {
                        continue;
                    }
                    const u64 vertices = R<u64>(R<u64>(buffers + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
                    if (vertices == 0) {
                        continue;
                    }
                    const u64 indices = R<u64>(index_object + offsetof(GpuBufferObject, buffer));
                    if (indices == 0) {
                        continue;
                    }
                    u32 triangles = 0;
                    for (u32 k = 0; k < R<u32>(mesh + offsetof(DrawItem, parts.count)); ++k) {
                        triangles += R<u32>(R<u64>(R<u64>(mesh + offsetof(DrawItem, parts.data)) + 8ull * static_cast<s32>(k)) + offsetof(MeshPart, triangle_count));
                    }
                    const u64 who = owner != 0 ? owner : mesh;
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.first_vertex), R<u32>(mesh + offsetof(DrawItem, first_vertex)));
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.first_index), R<u32>(who + offsetof(DrawItem, first_index)));
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.triangle_count), triangles);
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.first_test), first);
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.test_count), total - first);
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.mesh_index), m);
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.group_index), g);
                    std::memcpy(reinterpret_cast<void*>(rd + offsetof(Binding::RenderDevice, ray_tests.constants.mesh_matrix)), reinterpret_cast<const void*>(transform + offsetof(SceneNode, local_to_world)), 0x40);
                    UpdateBuffer(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.constant_buffer)), rd + offsetof(Binding::RenderDevice, ray_tests.constants));
                    W<u64>(ctx + offsetof(AsyncContext, compute_inputs), R<u64>(vertices + offsetof(GpuBuffer, input_view)));
                    W<u64>(ctx + offsetof(AsyncContext, compute_inputs[1]), R<u64>(indices + offsetof(GpuBuffer, input_view)));
                    W<u64>(ctx + offsetof(AsyncContext, compute_inputs[2]), R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.input_view)));
                    last_index_view = R<u64>(indices + offsetof(GpuBuffer, input_view));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(At::Dispatch))(ctx, (triangles + 0x3f) >> 6, 1, 1);
                    W<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.dispatched), 1);
                    b2_dispatches.fetch_add(1, std::memory_order_relaxed);
                }
                Unlock(entry + offsetof(RayTestGroup, rays.lock));
                Unlock(entry + offsetof(RayTestGroup, meshes.lock));
                Unlock(entry + offsetof(RayTestGroup, results.lock));
                first = total;
                b2_groups.fetch_add(1, std::memory_order_relaxed);
            }
            groups = R<u32>(frame + offsetof(FrameData, ray_test_groups.count));
        }
        if (result != 0) {
            W<u32>(result + offsetof(TestResults, ray_group_count), groups);
            W<u32>(result + offsetof(TestResults, ray_count), first);
            set.CopyInto(result + offsetof(TestResults, meshes));
        }
        NativeReadbacks::NoteRecordedTable(0, frame + offsetof(FrameData, ray_test_groups)); // issue 295: the table these records' group numbers index
        Unlock(frame + offsetof(FrameData, ray_test_groups.lock));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForAsyncCompute))(ctx);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::CounterReadback))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.hit_count_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.hit_view)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AsyncCopy))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.hit_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.hit_buffer)));
        std::memset(reinterpret_cast<void*>(sp + offsetof(RecordingStartStack, first_block)), 0, sizeof(u64) * 3);
        std::memset(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, compute_inputs)), 0, sizeof(u64) * 3);
        W<u64>(ctx + offsetof(AsyncContext, compute_outputs), 0);
        W<u64>(ctx + offsetof(AsyncContext, compute_shader), 0);
        W<u64>(ctx + offsetof(AsyncContext, constant_buffers[0]), 0);
        b2_meshes.fetch_add(set.count, std::memory_order_relaxed);
        set.Release();
        // the engine's stack set and last view, read again by the next group's code
        W<u64>(sp + offsetof(RecordingStartStack, second_block), set.items);
        W<u32>(sp + offsetof(RecordingStartStack, second_block) + offsetof(GameArray, count), set.count);
        W<u32>(sp + offsetof(RecordingStartStack, second_block) + offsetof(GameArray, capacity), set.capacity);
        W<u32>(sp + offsetof(RecordingStartStack, second_block) + offsetof(GameArray, allocator), set.allocator);
        W<u32>(sp + offsetof(RecordingStartStack, second_block) + offsetof(GameArray, lock), 0);
        if (last_index_view != 0) {
            W<u64>(sp + offsetof(RecordingStartStack, bound_views[1]), last_index_view);
        }
    }
    c->r13 = R<u64>(sp + offsetof(RecordingStartStack, async_context));
    c->r14 = frame;
    c->r15 = rd;
    W<u64>(sp + offsetof(RecordingStartStack, render_device), rd);
    W<u64>(sp + offsetof(RecordingStartStack, frame_data), frame);
    return Global(At::RayGroupEnd);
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
    for (u32 m = 0; m < R<u32>(entry + offsetof(BoxTestGroup, meshes.count)); ++m) {
        const u64 mesh = R<u64>(R<u64>(entry + offsetof(BoxTestGroup, meshes.data)) + 8ull * static_cast<s32>(m));
        const bool skinned = IsSkinned(mesh) && mesh != 0;
        const u64 owner = skinned ? R<u64>(mesh + offsetof(DrawItem, skin_slot_flags)) : 0;
        const u64 transform = R<u64>(mesh + offsetof(DrawItem, node));
        if (transform == 0 || (R<u8>(transform + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        const u64 buffer = skinned ? R<u64>(mesh + offsetof(DrawItem, skinned_buffers) + 8ull * R<u32>(mesh + offsetof(DrawItem, skinned_buffer_index))) : (R<u64>(mesh + offsetof(DrawItem, preferred_model)) != 0 ? R<u64>(mesh + offsetof(DrawItem, preferred_model)) : R<u64>(mesh + offsetof(DrawItem, model)));
        if (buffer == 0) {
            continue;
        }
        const u64 buffers = R<u64>(BufferHolder(buffer) + offsetof(MeshBufferHolder, buffers));
        const u64 index_object = R<u64>(buffers + offsetof(GpuBuffers, index_object));
        if (index_object == 0) {
            continue;
        }
        const u64 vertices = R<u64>(R<u64>(buffers + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
        if (vertices == 0) {
            continue;
        }
        const u64 indices = R<u64>(index_object + offsetof(GpuBufferObject, buffer));
        if (indices == 0) {
            continue;
        }
        u64 previous = 0;
        if (skinned) {
            const u64 other = R<u64>(mesh + offsetof(DrawItem, skinned_buffers) + 8ull * (R<u32>(mesh + offsetof(DrawItem, skinned_buffer_index)) ^ 1));
            if (other != 0) {
                previous = R<u64>(R<u64>(R<u64>(BufferHolder(other) + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
            }
        }
        u32 triangles = 0;
        for (u32 k = 0; k < R<u32>(mesh + offsetof(DrawItem, parts.count)); ++k) {
            triangles += R<u32>(R<u64>(R<u64>(mesh + offsetof(DrawItem, parts.data)) + 8ull * static_cast<s32>(k)) + offsetof(MeshPart, triangle_count));
        }
        const u64 who = owner != 0 ? owner : mesh;
        BoxDispatch d{};
        const u32 fields[8] = {R<u32>(mesh + offsetof(DrawItem, first_vertex)), R<u32>(who + offsetof(DrawItem, first_index)), triangles, skinned ? 1u : 0u, first, total - first, m, e};
        std::memcpy(d.constants, fields, sizeof(fields));
        std::memcpy(d.constants + offsetof(MeshTestConstants, mesh_matrix), reinterpret_cast<const void*>(transform + offsetof(SceneNode, local_to_world)), 0x40);
        d.views[0] = R<u64>(vertices + offsetof(GpuBuffer, input_view));
        d.views[1] = previous != 0 ? R<u64>(previous + offsetof(GpuBuffer, input_view)) : R<u64>(vertices + offsetof(GpuBuffer, input_view));
        d.views[2] = R<u64>(indices + offsetof(GpuBuffer, input_view));
        d.views[3] = R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.input_view));
        d.groups = (triangles + 0x3f) >> 6;
        sink(d, skinned);
    }
}
bool BoxVerifyOn() {
    static const bool on = Core::Diag::Text("TLG_VKB_BR_VERIFY", "").find("b3") != std::string_view::npos;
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
        std::memcpy(d.constants, reinterpret_cast<const void*>(c->r13 + offsetof(Binding::RenderDevice, box_tests.constants)), sizeof(Binding::RenderDevice::box_tests.constants));
        std::memcpy(d.views, reinterpret_cast<const void*>(c->r15 + offsetof(AsyncContext, compute_inputs)), sizeof(d.views));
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
    const u64 rd = R<u64>(c->rsp + offsetof(RecordingStartStack, render_device));
    const u64 group = frame + offsetof(FrameData, box_test_groups);
    std::vector<BoxDispatch> ours;
    bool active = false;
    for (u32 i = 0; i < R<u32>(group + offsetof(GameArray, count)); ++i) {
        const u64 entry = R<u64>(R<u64>(group) + 8ull * i);
        active |= R<u32>(entry + offsetof(BoxTestGroup, boxes.count)) != 0 && R<u32>(entry + offsetof(BoxTestGroup, meshes.count)) != 0;
    }
    if (active) {
        u32 first = 0;
        for (u32 e = 0; e < R<u32>(group + offsetof(GameArray, count)); ++e) {
            const u64 entry = R<u64>(R<u64>(group) + 8ull * e);
            if (R<u32>(entry + offsetof(BoxTestGroup, boxes.count)) == 0 || R<u32>(entry + offsetof(BoxTestGroup, meshes.count)) == 0) {
                continue;
            }
            u32 total = R<u32>(entry + offsetof(BoxTestGroup, boxes.count)) + first;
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
    if (BoxVerifyOn()) {
        return 0;
    }
    const u64 rd = c->r15, frame = c->r14, sp = c->rsp;
    const u64 result = R<u64>(frame + offsetof(FrameData, test_results));
    const u64 group = frame + offsetof(FrameData, box_test_groups);
    b3_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(group + offsetof(GameArray, count)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeBoxTestGroup))(group);
        bool active = false;
        for (u32 i = 0; i < R<u32>(group + offsetof(GameArray, count)); ++i) {
            const u64 entry = R<u64>(R<u64>(group) + 8ull * static_cast<s32>(i));
            W<u32>(entry + offsetof(BoxTestGroup, results.count), 0);
            if (R<u32>(entry + offsetof(BoxTestGroup, boxes.count)) != 0 && R<u32>(entry + offsetof(BoxTestGroup, meshes.count)) != 0) {
                active = true;
            }
        }
        Unlock(frame + offsetof(FrameData, box_test_groups.lock));
        if (active) {
            b3_active.fetch_add(1, std::memory_order_relaxed);
            const u64 device = R<u64>(Global(At::RenderDevice));
            const u64 ctx = R<u64>(R<u64>(device + offsetof(Binding::RenderDevice, graphics_device)) + offsetof(GraphicsDevice, async_context));
            W<u64>(ctx + offsetof(AsyncContext, compute_shader), R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[122].shader)));
            const u64 hits = R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.hit_view));
            W<u64>(ctx + offsetof(AsyncContext, compute_outputs), hits);
            W<u32>(ctx + offsetof(AsyncContext, output_start_counts), 0);
            if (hits != 0) {
                W<u32>(hits + offsetof(GpuOutputView, count), 0);
            }
            W<u64>(ctx + offsetof(AsyncContext, constant_buffers[0]), R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.constant_buffer)));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeBoxTestGroup))(group);
            MeshSet set;
            {
                const u64 slot = R<u64>(NativeGuest::ThreadAllocatorPlace());
                set.allocator = slot != 0 ? R<u32>(slot + offsetof(ThreadAllocatorSlot, allocator)) : 0;
            }
            u32 first = 0;
            for (u32 e = 0; e < R<u32>(group + offsetof(GameArray, count)); ++e) {
                const u64 entry = R<u64>(R<u64>(group) + 8ull * static_cast<s32>(e));
                if (R<u32>(entry + offsetof(BoxTestGroup, boxes.count)) == 0 || R<u32>(entry + offsetof(BoxTestGroup, meshes.count)) == 0) {
                    continue;
                }
                Snapshot(entry, At::BoxEntryFirstCallback, At::SharedEntryCallback, At::BoxEntryLastCallback, offsetof(BoxTestGroup, results));
                u32 total = R<u32>(entry + offsetof(BoxTestGroup, boxes.count)) + first;
                total = total >= 0x20 ? 0x20 : total;
                for (u32 m = 0; m < R<u32>(entry + offsetof(BoxTestGroup, meshes.count)); ++m) {
                    set.Add(R<u64>(R<u64>(entry + offsetof(BoxTestGroup, meshes.data)) + 8ull * m));
                }
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::AsyncMap))(R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.input_buffer)), sp + offsetof(RecordingStartStack, second_block));
                {
                    u32 boxes = R<u32>(entry + offsetof(BoxTestGroup, boxes.count));
                    boxes = boxes >= 0x20 ? 0x20 : boxes;
                    const u64 out = R<u64>(sp + offsetof(RecordingStartStack, second_block)) + sizeof(TestBox) * first;
                    for (u32 b = 0; b < boxes; ++b) {
                        std::memcpy(reinterpret_cast<void*>(out + sizeof(TestBox) * b), reinterpret_cast<const void*>(R<u64>(entry + offsetof(BoxTestGroup, boxes.data)) + sizeof(TestBox) * b), sizeof(TestBox));
                    }
                    b3_boxes.fetch_add(boxes, std::memory_order_relaxed);
                }
                BoxEntryDispatches(rd, entry, e, first, total, [&](const BoxDispatch& d, bool skinned) {
                    std::memcpy(reinterpret_cast<void*>(rd + offsetof(Binding::RenderDevice, box_tests.constants)), d.constants, sizeof(d.constants));
                    UpdateBuffer(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.constant_buffer)), rd + offsetof(Binding::RenderDevice, box_tests.constants));
                    std::memcpy(reinterpret_cast<void*>(sp + offsetof(RecordingStartStack, second_block)), d.views, sizeof(d.views));
                    std::memcpy(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, compute_inputs)), d.views, sizeof(d.views));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(At::Dispatch))(ctx, d.groups, 1, 1);
                    b3_dispatches.fetch_add(1, std::memory_order_relaxed);
                    if (skinned) {
                        b3_skinned.fetch_add(1, std::memory_order_relaxed);
                    }
                });
                Unlock(entry + offsetof(BoxTestGroup, boxes.lock));
                Unlock(entry + offsetof(BoxTestGroup, meshes.lock));
                Unlock(entry + offsetof(BoxTestGroup, results.lock));
                first = total;
                b3_entries.fetch_add(1, std::memory_order_relaxed);
            }
            if (result != 0) {
                W<u32>(result + offsetof(TestResults, box_group_count), R<u32>(group + offsetof(GameArray, count)));
                W<u32>(result + offsetof(TestResults, box_count), first);
                set.CopyInto(result + offsetof(TestResults, meshes));
            }
            NativeReadbacks::NoteRecordedTable(1, group); // issue 295: the table these records' group numbers index
            Unlock(frame + offsetof(FrameData, box_test_groups.lock));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForAsyncCompute))(ctx);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::CounterReadback))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.hit_count_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.hit_view)));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AsyncCopy))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.hit_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.hit_buffer)));
            std::memset(reinterpret_cast<void*>(sp + offsetof(RecordingStartStack, bound_views)), 0, sizeof(RecordingStartStack::bound_views));
            std::memset(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, compute_inputs)), 0, sizeof(u64) * 3);
            W<u64>(ctx + offsetof(AsyncContext, compute_outputs), 0);
            W<u64>(ctx + offsetof(AsyncContext, compute_shader), 0);
            W<u64>(ctx + offsetof(AsyncContext, constant_buffers[0]), 0);
            b3_meshes.fetch_add(set.count, std::memory_order_relaxed);
            set.Release();
            W<u64>(sp + offsetof(RecordingStartStack, first_block), set.items);
            W<u32>(sp + offsetof(RecordingStartStack, first_block) + offsetof(GameArray, count), set.count);
            W<u32>(sp + offsetof(RecordingStartStack, first_block) + offsetof(GameArray, capacity), set.capacity);
            W<u32>(sp + offsetof(RecordingStartStack, first_block) + offsetof(GameArray, allocator), set.allocator);
            W<u32>(sp + offsetof(RecordingStartStack, first_block) + offsetof(GameArray, lock), 0);
        }
    }
    c->rax = R<u64>(frame + offsetof(FrameData, test_results));
    c->r13 = R<u64>(sp + offsetof(RecordingStartStack, async_context));
    c->r14 = frame;
    c->r15 = rd;
    W<u64>(sp + offsetof(RecordingStartStack, render_device), rd);
    W<u64>(sp + offsetof(RecordingStartStack, frame_data), frame);
    return Global(At::BoxEntryDispatchesEnd);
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
    if (mesh == 0 || R<u32>(mesh + offsetof(DrawItem, live)) == 0 || !IsSkinned(mesh)) {
        guard.Leave();
        return false;
    }
    std::memcpy(out.matrices, reinterpret_cast<const void*>(R<u64>(mesh + offsetof(DrawItem, node)) + offsetof(SceneNode, local_to_world)), 0x40);
    guard.Leave();
    const u64 buffer = R<u64>(mesh + offsetof(DrawItem, skinned_buffers) + 8ull * R<u32>(mesh + offsetof(DrawItem, skinned_buffer_index)));
    if (buffer == 0) {
        return false;
    }
    out.owner = R<u64>(mesh + offsetof(DrawItem, skin_slot_flags));
    const u64 buffers = R<u64>(BufferHolder(buffer) + offsetof(MeshBufferHolder, buffers));
    const u64 index_object = R<u64>(buffers + offsetof(GpuBuffers, index_object));
    if (index_object == 0) {
        return false;
    }
    out.vertices = R<u64>(R<u64>(buffers + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
    if (out.vertices == 0) {
        return false;
    }
    out.indices = R<u64>(index_object + offsetof(GpuBufferObject, buffer));
    if (out.indices == 0) {
        return false;
    }
    out.previous = 0;
    if (with_previous) {
        const u64 other = R<u64>(mesh + offsetof(DrawItem, skinned_buffers) + 8ull * (R<u32>(mesh + offsetof(DrawItem, skinned_buffer_index)) ^ 1));
        if (other != 0) {
            out.previous = R<u64>(R<u64>(R<u64>(BufferHolder(other) + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
        }
    }
    out.triangles = 0;
    for (u32 k = 0; k < R<u32>(mesh + offsetof(DrawItem, parts.count)); ++k) {
        out.triangles += R<u32>(R<u64>(R<u64>(mesh + offsetof(DrawItem, parts.data)) + 8ull * static_cast<s32>(k)) + offsetof(MeshPart, triangle_count));
    }
    return true;
}
} // namespace

u64 PS4_SYSV_ABI ItemGroup(GuestHooks::MidContext* c) {
    BoxVerifyEnd(c); // B3's verify end sits at this address
    const u64 rd = c->r15, frame = c->r14, sp = c->rsp;
    const u64 result = c->rax;
    const u64 group = frame + offsetof(FrameData, item_test_groups);
    b4_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(group + offsetof(GameArray, count)) != 0) {
        const u64 device = R<u64>(Global(At::RenderDevice));
        const u64 ctx = R<u64>(R<u64>(device + offsetof(Binding::RenderDevice, graphics_device)) + offsetof(GraphicsDevice, async_context));
        const u64 counters[4] = {R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.first_pass_view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[0].view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[1].view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[2].view))};
        std::memcpy(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, compute_outputs)), counters, sizeof(counters));
        std::memset(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, output_start_counts)), 0, 0x10);
        for (u32 k = 0; k < 4; ++k) {
            if (counters[k] != 0) {
                W<u32>(counters[k] + offsetof(GpuOutputView, count), R<u32>(Global(At::ItemOutputCounts) + 4ull * k));
            }
        }
        W<u64>(ctx + offsetof(AsyncContext, constant_buffers[0]), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.constant_buffer)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeItemTestGroup))(group);
        // the job list (0x20 bytes each: entry, index, first item, items, has kind 1, has kind 2), from the thread's allocator
        u32 job_capacity = R<u32>(group + offsetof(GameArray, count));
        u32 allocator = 0;
        {
            const u64 slot = R<u64>(NativeGuest::ThreadAllocatorPlace());
            allocator = slot != 0 ? R<u32>(slot + offsetof(ThreadAllocatorSlot, allocator)) : 0;
        }
        u64 jobs = Resize(0, allocator, static_cast<u64>(job_capacity) << 5);
        u32 job_count = 0;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::AsyncMap))(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.input_buffer)), sp + offsetof(RecordingStartStack, mapped_items));
        u32 first = 0, kind1 = 0, kind2 = 0;
        for (u32 e = 0; e < R<u32>(group + offsetof(GameArray, count)); ++e) {
            const u64 entry = R<u64>(R<u64>(group) + 8ull * static_cast<s32>(e));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeItemTestItems))(entry + offsetof(ItemTestGroup, items));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::SharedEntryCallback))(entry + offsetof(ItemTestGroup, meshes));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeItemTestResults))(entry + offsetof(ItemTestGroup, results));
            for (u32 k = 0; k < R<u32>(entry + offsetof(ItemTestGroup, items.count)); ++k) {
                W<u32>(R<u64>(entry + offsetof(ItemTestGroup, items.data)) + sizeof(TestItem) * static_cast<s32>(k) + offsetof(TestItem, has_hit), 0);
            }
            W<u32>(entry + offsetof(ItemTestGroup, results.count), 0);
            Unlock(entry + offsetof(ItemTestGroup, items.lock));
            Unlock(entry + offsetof(ItemTestGroup, meshes.lock));
            Unlock(entry + offsetof(ItemTestGroup, results.lock));
            if (R<u64>(entry + offsetof(ItemTestGroup, own_mesh)) == 0 || R<u32>(entry + offsetof(ItemTestGroup, items.count)) == 0) {
                continue;
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeItemTestItems))(entry + offsetof(ItemTestGroup, items));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::SharedEntryCallback))(entry + offsetof(ItemTestGroup, meshes));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::FreeItemTestResults))(entry + offsetof(ItemTestGroup, results));
            u32 total = R<u32>(entry + offsetof(ItemTestGroup, items.count)) + first;
            total = total >= 0x100 ? 0x100 : total;
            const u32 count = total - first;
            u32 has1 = 0, has2 = 0;
            for (u32 k = 0; k < count; ++k) {
                const u64 item = R<u64>(entry + offsetof(ItemTestGroup, items.data)) + sizeof(TestItem) * static_cast<s32>(k);
                const u64 out = R<u64>(sp + offsetof(RecordingStartStack, mapped_items)) + sizeof(TestItemRecord) * (first + k);
                W<u32>(out + offsetof(TestItemRecord, copied_word_a), R<u32>(item + offsetof(TestItem, copied_word_a)));
                W<u32>(out + offsetof(TestItemRecord, copied_word_b), R<u32>(item + offsetof(TestItem, copied_word_b)));
                W<u32>(out + offsetof(TestItemRecord, copied_word_c), R<u32>(item + offsetof(TestItem, copied_word_c)));
                W<u32>(out + offsetof(TestItemRecord, second_pass), R<u32>(item + offsetof(TestItem, second_pass)));
                std::memcpy(reinterpret_cast<void*>(out + offsetof(TestItemRecord, segment_start)), reinterpret_cast<const void*>(item + offsetof(TestItem, segment_start)), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + offsetof(TestItemRecord, segment_end)), reinterpret_cast<const void*>(item + offsetof(TestItem, segment_end)), 0x10);
                W<u32>(out + offsetof(TestItemRecord, third_pass), R<u32>(item + offsetof(TestItem, third_pass)));
                std::memcpy(reinterpret_cast<void*>(out + offsetof(TestItemRecord, copied_four_a)), reinterpret_cast<const void*>(item + offsetof(TestItem, copied_four_a)), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + offsetof(TestItemRecord, copied_four_b)), reinterpret_cast<const void*>(item + offsetof(TestItem, copied_four_b)), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + offsetof(TestItemRecord, first_corner)), reinterpret_cast<const void*>(item), 0x10);
                if (R<u32>(item + offsetof(TestItem, second_pass)) != 0) {
                    has1 = 1;
                    ++kind1;
                }
                if (R<u32>(item + offsetof(TestItem, third_pass)) != 0) {
                    has2 = 1;
                    ++kind2;
                }
            }
            Unlock(entry + offsetof(ItemTestGroup, items.lock));
            Unlock(entry + offsetof(ItemTestGroup, meshes.lock));
            Unlock(entry + offsetof(ItemTestGroup, results.lock));
            const u32 wanted = job_count + 1;
            if (wanted > job_capacity) {
                u32 step = (wanted >> 1) + 1;
                step = step >= 0x20000 ? 0x20000 : step;
                const u32 grown = step + wanted;
                job_capacity = grown >= 0x1fffffff ? 0x1fffffff : grown;
                jobs = Resize(jobs, allocator, static_cast<u64>(job_capacity) << 5);
            }
            const u64 job = jobs + sizeof(ItemTestJob) * job_count;
            W<u64>(job, entry);
            W<u32>(job + offsetof(ItemTestJob, group_index), e);
            W<u32>(job + offsetof(ItemTestJob, first_item), first);
            W<u32>(job + offsetof(ItemTestJob, item_count), count);
            W<u32>(job + offsetof(ItemTestJob, second_pass), has1);
            W<u32>(job + offsetof(ItemTestJob, third_pass), has2);
            job_count = wanted;
            first = total;
            b4_entries.fetch_add(1, std::memory_order_relaxed);
            b4_items.fetch_add(count, std::memory_order_relaxed);
        }
        const auto constants = [&](const SkinnedInputs& in, u64 mesh, u64 job, u32 sub) {
            W<u32>(rd + offsetof(Binding::RenderDevice, item_tests.constants.first_vertex), R<u32>(mesh + offsetof(DrawItem, first_vertex)));
            W<u32>(rd + offsetof(Binding::RenderDevice, item_tests.constants.first_index), R<u32>((in.owner != 0 ? in.owner : mesh) + offsetof(DrawItem, first_index)));
            W<u32>(rd + offsetof(Binding::RenderDevice, item_tests.constants.triangle_count), in.triangles);
            W<u32>(rd + offsetof(Binding::RenderDevice, item_tests.constants.first_test), R<u32>(job + offsetof(ItemTestJob, first_item)));
            W<u32>(rd + offsetof(Binding::RenderDevice, item_tests.constants.test_count), R<u32>(job + offsetof(ItemTestJob, item_count)));
            W<u32>(rd + offsetof(Binding::RenderDevice, item_tests.constants.mesh_index), sub);
            W<u32>(rd + offsetof(Binding::RenderDevice, item_tests.constants.group_index), R<u32>(job + offsetof(ItemTestJob, group_index)));
            std::memcpy(reinterpret_cast<void*>(rd + offsetof(Binding::RenderDevice, item_tests.constants.mesh_matrix)), in.matrices, 0x40);
        };
        const auto run = [&](const u64 (&views)[5], u64 shader, u32 groups) {
            std::memcpy(reinterpret_cast<void*>(sp + offsetof(RecordingStartStack, first_block)), views, sizeof(views));
            std::memcpy(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, compute_inputs)), views, sizeof(views));
            W<u64>(ctx + offsetof(AsyncContext, compute_shader), R<u64>(R<u64>(Global(At::RenderDevice)) + shader));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(At::Dispatch))(ctx, groups, 1, 1);
        };
        if (job_count != 0) {
            // pass 1: the entry's own mesh (+ 0x10), over its items
            for (u32 j = 0; j < job_count; ++j) {
                const u64 job = jobs + sizeof(ItemTestJob) * j;
                const u64 mesh = R<u64>(R<u64>(job) + offsetof(ItemTestGroup, own_mesh));
                SkinnedInputs in{};
                if (!GatherSkinned(mesh, false, in)) {
                    continue;
                }
                constants(in, mesh, job, 0);
                UpdateBuffer(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.constant_buffer)), rd + offsetof(Binding::RenderDevice, item_tests.constants));
                const u64 views[5] = {R<u64>(in.vertices + offsetof(GpuBuffer, input_view)), R<u64>(in.indices + offsetof(GpuBuffer, input_view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.input_view)), 0, 0};
                run(views, offsetof(Binding::RenderDevice, compute_shaders[119].shader), (R<u32>(job + offsetof(ItemTestJob, item_count)) + 0x3f) >> 6);
                b4_pass1.fetch_add(1, std::memory_order_relaxed);
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForAsyncCompute))(ctx);
            W<u64>(ctx + offsetof(AsyncContext, compute_outputs), 0);
            W<u32>(ctx + offsetof(AsyncContext, output_start_counts), 0);
            // pass 2: every mesh of the entry (+ 0x18 list, or + 0x10 alone)
            for (u32 j = 0; j < job_count; ++j) {
                const u64 job = jobs + sizeof(ItemTestJob) * j;
                const u64 entry = R<u64>(job);
                MeshSet list;
                {
                    const u64 slot = R<u64>(NativeGuest::ThreadAllocatorPlace());
                    list.allocator = slot != 0 ? R<u32>(slot + offsetof(ThreadAllocatorSlot, allocator)) : 0;
                }
                const u32 meshes = R<u32>(entry + offsetof(ItemTestGroup, meshes.count));
                if (meshes == 0) {
                    list.capacity = 2;
                    list.items = Resize(0, list.allocator, 2ull << 3);
                    W<u64>(list.items, R<u64>(entry + offsetof(ItemTestGroup, own_mesh)));
                    list.count = 1;
                    AddRef32(R<u64>(entry + offsetof(ItemTestGroup, own_mesh)));
                } else {
                    list.capacity = meshes;
                    list.items = Resize(0, list.allocator, static_cast<u64>(meshes) << 3);
                    for (u32 m = 0; m < meshes; ++m) {
                        const u64 mesh = R<u64>(R<u64>(entry + offsetof(ItemTestGroup, meshes.data)) + 8ull * m);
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
                    if (R<u32>(job + offsetof(ItemTestJob, second_pass)) != 0) {
                        UpdateBuffer(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.constant_buffer)), rd + offsetof(Binding::RenderDevice, item_tests.constants));
                        const u64 views[5] = {R<u64>(in.vertices + offsetof(GpuBuffer, input_view)), R<u64>(in.indices + offsetof(GpuBuffer, input_view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.input_view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.later_pass_input_view)), 0};
                        run(views, offsetof(Binding::RenderDevice, compute_shaders[120].shader), groups);
                        b4_kind1.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (R<u32>(job + offsetof(ItemTestJob, third_pass)) != 0) {
                        UpdateBuffer(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.constant_buffer)), rd + offsetof(Binding::RenderDevice, item_tests.constants));
                        const u64 views[5] = {R<u64>(in.vertices + offsetof(GpuBuffer, input_view)), in.previous != 0 ? R<u64>(in.previous + offsetof(GpuBuffer, input_view)) : R<u64>(in.vertices + offsetof(GpuBuffer, input_view)),
                                              R<u64>(in.indices + offsetof(GpuBuffer, input_view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.input_view)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.later_pass_input_view))};
                        run(views, offsetof(Binding::RenderDevice, compute_shaders[121].shader), groups);
                        b4_kind2.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                list.Release();
            }
            b4_jobs.fetch_add(job_count, std::memory_order_relaxed);
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForAsyncCompute))(ctx);
            W<u64>(ctx + offsetof(AsyncContext, compute_outputs), 0);
            W<u32>(ctx + offsetof(AsyncContext, output_start_counts), 0);
        }
        if (result != 0) {
            W<u32>(result + offsetof(TestResults, item_group_count), R<u32>(group + offsetof(GameArray, count)));
            W<u32>(result + offsetof(TestResults, item_count), first);
            W<u32>(result + offsetof(TestResults, third_pass_count), kind2);
            W<u32>(result + offsetof(TestResults, second_pass_count), kind1);
        }
        NativeReadbacks::NoteRecordedTable(2, group); // issue 295: the table these records' group numbers index
        Unlock(frame + offsetof(FrameData, item_test_groups.lock));
        using Copy = void(PS4_SYSV_ABI*)(u64, u64, u64);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::WaitForAsyncCompute))(ctx);
        reinterpret_cast<Copy>(Global(At::AsyncCopy))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.first_pass_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.first_pass_buffer)));
        reinterpret_cast<Copy>(Global(At::CounterReadback))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[0].count_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[0].view)));
        reinterpret_cast<Copy>(Global(At::AsyncCopy))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[0].readback)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[0].buffer)));
        reinterpret_cast<Copy>(Global(At::CounterReadback))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[1].count_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[1].view)));
        reinterpret_cast<Copy>(Global(At::AsyncCopy))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[1].readback)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[1].buffer)));
        reinterpret_cast<Copy>(Global(At::CounterReadback))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[2].count_readback)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[2].view)));
        reinterpret_cast<Copy>(Global(At::AsyncCopy))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[2].readback)), R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[2].buffer)));
        std::memset(reinterpret_cast<void*>(sp + offsetof(RecordingStartStack, second_block)), 0, sizeof(u64) * 5);
        std::memset(reinterpret_cast<void*>(sp + offsetof(RecordingStartStack, first_block)), 0, sizeof(u64) * 4);
        std::memset(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, compute_inputs)), 0, sizeof(u64) * 5);
        std::memset(reinterpret_cast<void*>(ctx + offsetof(AsyncContext, compute_outputs)), 0, sizeof(u64) * 4);
        W<u64>(ctx + offsetof(AsyncContext, compute_shader), 0);
        W<u64>(ctx + offsetof(AsyncContext, constant_buffers[0]), 0);
        FreeItems(jobs);
    }
    c->r13 = R<u64>(sp + offsetof(RecordingStartStack, async_context));
    c->r14 = frame;
    c->r15 = rd;
    W<u64>(sp + offsetof(RecordingStartStack, render_device), rd);
    W<u64>(sp + offsetof(RecordingStartStack, frame_data), frame);
    return Global(At::ItemGroupEnd);
}

namespace {
int TrailingOnes(u64 v) {
    return static_cast<int>(std::countr_zero(~v)); // 64 when all set, like tzcnt of 0
}
/// The label pool (render device + 0x2c8): 0x10118 the words, 0x10120 + 16 * w the 128-bit use mask of word group w, 0x10220 the full mask over the groups.
/// The engine's own rules, kept as they are (a group's upper half is found but its lower half marked).
u64 TakeLabel(u64 pool) {
    const u64 full0 = R<u64>(pool + offsetof(GraphicsDevice, full_label_groups)), full1 = R<u64>(pool + offsetof(GraphicsDevice, full_label_groups[1]));
    if ((~full0 | full1) == 0) {
        return 0;
    }
    const int group = full0 == ~0ull ? TrailingOnes(full1) + 0x40 : TrailingOnes(full0);
    const u64 masks = pool + offsetof(GraphicsDevice, label_masks) + sizeof(LabelMask) * static_cast<u32>(group);
    const u64 low = R<u64>(masks), high = R<u64>(masks + offsetof(LabelMask, high));
    const int bit = low != ~0ull ? TrailingOnes(low) : TrailingOnes(high) + 0x40;
    const int index = group * 0x80 + bit;
    if (index > 0x7ff) {
        return 0;
    }
    const u64 now = low | (1ull << (bit & 0x3f));
    W<u64>(masks + offsetof(LabelMask, high), high);
    W<u64>(masks, now);
    if ((~now | high) == 0) {
        W<u64>(pool + offsetof(GraphicsDevice, full_label_groups[1]), full1);
        W<u64>(pool + offsetof(GraphicsDevice, full_label_groups), full0 | (1ull << (group & 0x3f)));
    }
    return index < 0 ? 0 : R<u64>(pool + offsetof(GraphicsDevice, labels)) + 8ull * static_cast<u32>(index);
}
} // namespace

u64 PS4_SYSV_ABI Finish(GuestHooks::MidContext* c) {
    const u64 rd = c->r15;
    b5_frames.fetch_add(1, std::memory_order_relaxed);
    Core::TestDelay::NoteQueryGen(); // decoupling stage 1: one query generation (B2-B4 recorded, B5 label next)
    if (R<u64>(rd + offsetof(Binding::RenderDevice, frame_label)) == 0) {
        const u64 label = TakeLabel(R<u64>(rd + offsetof(Binding::RenderDevice, graphics_device)));
        if (label == 0) {
            b5_pool_dry.fetch_add(1, std::memory_order_relaxed);
            NativeReadbacks::NoteRecordingSubmitted();
            return 0; // the engine's path (it writes through the null word)
        }
        W<u64>(label, 1);
        W<u64>(rd + offsetof(Binding::RenderDevice, frame_label), label);
        b5_labels.fetch_add(1, std::memory_order_relaxed);
    }
    // issue 295: the table copies of this recording belong to the records the reader reads after this submit's label. Noted before the submit: the label still
    // says "pending" (the reader set it after its last read), so no read can pass it before this unit is done.
    NativeReadbacks::NoteRecordingSubmitted();
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::SubmitAsyncQueue))(c->r13, R<u64>(rd + offsetof(Binding::RenderDevice, frame_label))); // the async queue submit, its label word gets 0x11
    W<u8>(Global(At::AsyncLabelSubmitted), 1);
    c->rax = R<u64>(Global(At::FinishReturnValue));
    return Global(At::FinishEnd);
}

nlohmann::json Report() {
    return {{"enabled", true},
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
