// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's maps of buffers and textures, and its other direct writes into them: where the memory comes from and when the writes are taken.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <string>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#endif
#include "platform/native_linux.h" // Linux side of the Windows calls (empty on Windows)
#include "base/log.h"
#include "arico/binding/render_device.h"
#include "arico/binding/material.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/frame_ring.h"
#include "arico/binding/skinning.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/graphics_view.h"
#include "arico/device/contents.h"
#include "arico/device/frame_blocks.h"
#include "arico/diag/native_debug_server.h"
#include "arico/device/hook_calls.h"
#include "arico/systems/native_raycast_cpu.h"
#include "arico/tracker/native_vkb.h"
#include "arico/diag/native_vkb_work_census.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/output/native_vkb_aa.h"
#include "arico/frame/native_zpass_gen.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/constant_places.h"
#include "arico/device/map_copies.h"
#include "arico/device/map_entries.h"
#include "arico/device/resource_entries.h"
#include "arico/device/texture_map.h"

namespace Core::NativeDraw {

namespace {

/// This thread's in-place Map of a dynamic buffer, until its writes are taken (its Unmap, or the first GPU work after it)
struct DynMap {
    u64 resource{}, memory{}, bytes{};
};
thread_local DynMap t_dyn_map{};

} // namespace
std::atomic<u64> c_dyn_taken_at_work{0};

namespace {
/// The game's Unmap is an empty function, and its frame and scene code never even call it: they fill the mapped memory and go on to draw. On PS4 the GPU reads that memory when it runs, so every write
/// made before the draw is seen. Our dynamic buffer lives in device memory and gets the writes by a copy in the frame stream, so the copy must come before the first
/// draw, dispatch or copy this thread records after the Map (it came at the thread's next Map: thousands of draws a run read the old contents).
/// Maps of textures for writing are kept the same way, in device/texture_map.h (issue 259).

} // namespace

void TakePendingDynamicMap() {
    Core::Device::FinishTextureMap(); // issue 259: a texture Map's block too
    TakePendingMapCopies();           // and the copies of its other Maps
    if (t_dyn_map.resource == 0) [[likely]] {
        return;
    }
    Core::Device::Hook::UnmapBuffer(t_dyn_map.memory, t_dyn_map.bytes);
    t_dyn_map = {};
    c_dyn_taken_at_work.fetch_add(1, std::memory_order_relaxed);
}

u64 MapsTakenAtWork() {
    return c_dyn_taken_at_work.load(std::memory_order_relaxed);
}

namespace {

/// This game function (texture holder, rows) maps a dynamic texture for writing (Map discard), `memcpy`s its rows into the mapped window and returns without an Unmap (an empty function
/// in the engine). The window is announced here, when the copy is done, not at the next frame start: until then an upload of the image sees the window's announcement lag behind its bytes.
u64 PS4_SYSV_ABI DynTextureFill(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)ret;
    static const u64 original = Core::GuestHooks::OriginalEntry("DynTextureFill");
    if (original != 0 && IsHeapPointer(a0)) [[unlikely]] {
        Core::Vkb::WorkCensus::Note("dyn_texture_fill", ret); // D2 census (debug)
        Core::Vkb::WorkCensus::Scope scope{"DynTextureFill"};
        // V2e: the engine maps the dynamic texture (holder + 0x40) write-discard and copies its rows in, once a frame (holder + 0x20 is the frame it did); our image gets the new contents
        const u64 result = reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, a4, a5);
        // issue 259: the rows go into the Map's linear block, not into the texture's memory, so re-reading that memory brought back old contents. The block is
        // complete here: it goes into our image now (TextureMapWritten), in the stream before any later work reads the texture (taken only at the thread's next
        // draw, the copy came after work that already read the texture: rocks stayed wet in 6 of 8 takes, 0 of 7 when taken here).
        Core::Device::FinishTextureMap();
        return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
    }
    return 0;
}

u64 PS4_SYSV_ABI RingDiscover(u64 allocator, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (allocator != 0) {
        auto* const ring = reinterpret_cast<Binding::FrameRing*>(allocator);
        (void)Core::Vkb::PlaceFrameRing(ring->bytes, ring->start); // once
    }
    // the engine's allocation runs here under the allocator lock and its result is returned
    u64 allocated = 0;
    bool ran = false;
    if (allocator != 0) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("AllocFrameGarlic"); original != 0) {
            allocated = LockedFrameAlloc(original, allocator, a1, a2);
            ran = true;
        }
    }
    return ran ? (0x8000000000000000ull | (allocated & 0x7fffffffffffffffull)) : 0;
}

/// The Map of the compute context: the engine hands out the CPU address of a resource the async queue computed. The game's
/// function runs; the range it returns is noted (explicit readbacks, step 1: measurement only).
u64 PS4_SYSV_ABI NoteAsyncMap(u64 resource, u64 out, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("AsyncMap");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0 || resource == 0 || out == 0) {
        return 0;
    }
    reinterpret_cast<GuestFunction6>(original)(resource, out, a2, a3, a4, a5);
    const u64 mapped = Rd<u64>(out);
    const u32 mapped_size = Rd<u32>(out, offsetof(Binding::MappedMemory, row_bytes));
    if (mapped != 0 && mapped_size != 0 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) == 1) {
        Core::Device::Hook::ShareBuffer(Rd<u64>(resource, offsetof(Binding::GraphicsTexture, id))); // the buffer lives where this pointer writes (by its engine id)
    }
    return 1;
}

/// The worker job that reads the four staging ranges. The window between entering and leaving it is the time the CPU may read
/// them (explicit readbacks, step 3: landings that begin inside it are counted).
u64 PS4_SYSV_ABI StagingWorkerWindow(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("StagingWorker");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, a4, a5);
    if (Core::NativeRaycast::ShadowOn()) {
        Core::NativeRaycast::CompareAfterRead();
    }
    return 1;
}

/// The two calls that set how much of the PS4's card compute work may use: nothing here reads it.
u64 PS4_SYSV_ABI SkipResourceLimits(u64 context, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return context != 0
               ? 1
               : 0;
}

using GuestMap7 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);

/// Guard for the engine's render data creation (render data, resource, kind, ...) when the GPU instancing loop calls it at first use. A buffer whose usage bits
/// (bits 2 and 3) are not set yet, asked for an unordered access view (kind bit 0x80) without a view format and without raw or structured
/// bits, gets the format 0, whose element size is 0: an integer divide by zero (seen once in about 50 starts while the game loads; the description of the resource is
/// not filled in yet). A resource without its element size divides by zero earlier in the same function. Both return failure here, which the instancing loop handles
/// (it deletes the half made render data and creates it again on the next frame). Other callers treat a failure as fatal and are left alone.
std::atomic<u64> render_data_guard_calls{0}, render_data_guard_stopped[2];
u64 PS4_SYSV_ABI RenderDataCreateGuard(u64 render_data, u64 resource, u64 kind, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)render_data, (void)a3, (void)a4, (void)a5, (void)caller_rsp;
    const u64 site = Binding::GameAddressOf(ret);
    if (site < Binding::At::InstancingLoopStart || site >= Binding::At::InstancingLoopEnd || !IsHeapPointer(resource)) {
        return 0;
    }
    render_data_guard_calls.fetch_add(1, std::memory_order_relaxed);
    const auto stop = [&](u32 why) {
        const u64 count = render_data_guard_stopped[why].fetch_add(1, std::memory_order_relaxed);
        if (count < 3) {
            TLG_LOG(CP, Warn, "render data guard: the instancing loop asks for a view of resource {:#x} that the engine would divide by zero on ({}): kind {:#x}, resource kind {:#x}, element size {:#x}, size and uses {:#x}, bind flags {:#x}, view format {:#x}",
                        resource, why == 0 ? "no element size" : "unordered access view without a format", static_cast<u32>(kind), Rd<u32>(resource, offsetof(Binding::RenderDataSource, kind)), Rd<u32>(resource, offsetof(Binding::RenderDataSource, element_size)), Rd<u64>(resource, offsetof(Binding::RenderDataSource, size_and_uses)),
                        Rd<u32>(resource, offsetof(Binding::RenderDataSource, bind_flags)), Rd<u32>(resource, offsetof(Binding::RenderDataSource, view_format)));
        }
        return 0x8000000000000000ull; // skip the function, it returns 0 (failure)
    };
    u64 verdict = 0;
    Guarded([&]() -> u64 {
        const u32 element = Rd<u32>(resource, offsetof(Binding::RenderDataSource, element_size));
        if (element == 0) {
            verdict = stop(0);
            return 0;
        }
        const u64 size = Rd<u64>(resource, offsetof(Binding::RenderDataSource, size_and_uses));
        const u32 low = static_cast<u32>(size);
        if (low == low % element || (size & 0x2000000000ull) != 0) {
            return 0; // the engine leaves early
        }
        const u32 high = static_cast<u32>(size >> 32);
        const u32 flags = static_cast<u32>(kind) | Rd<u32>(resource, offsetof(Binding::RenderDataSource, bind_flags));
        const bool buffer = Rd<u32>(resource, offsetof(Binding::RenderDataSource, kind)) - 1u < 2u;
        if (buffer && ((high >> 2) & 1) == 0 && ((high >> 3) & 1) == 0 && (flags & 0x80) != 0 && (flags & 3) == 0 && Rd<u32>(resource, offsetof(Binding::RenderDataSource, view_format)) == 0) {
            verdict = stop(1);
        }
        return 0;
    });
    return verdict;
}

// The skinning pass (render thread, two passes per frame) takes the next of its four matrix slots, copies the bone matrices into the slot buffer's memory
// (its memory pointer is read once, after the pick) and binds the slot's GPU view for its
// compute dispatches, all inside the one call (the native generator does the same reads). A ring of 4 with 2 passes per frame covers 2 frames only. Rename instead of
// waiting: before the pass, the slot's memory pointer and the address in the descriptors of its view and buffer point at a fresh frame-ring block, so the matrices land there and the dispatches
// read them there; after the pass the memory pointer is put back (the engine's object stays its own).
std::atomic<u64> c_skr_passes{0}, c_skr_renamed{0}, c_skr_bytes{0}, c_skr_declined{0}, c_skr_alloc_failed{0};
struct SkinRename {
    u64 buffer{0}, memory{0};
    u64 block{0}, bytes{0}; ///< TLG_HOOK_RING: the ring block the engine writes the matrices into during the pass
};
SkinRename SkinRingRename(u64 ring, u64 scene) {
    SkinRename r;
    Guarded([&]() -> u64 {
        const FrameBlocks blocks = OpenFrameBlocks();
        const u32 index = (Rd<u32>(ring, offsetof(Binding::SkinSystem, ring_index)) + 1) & 3;
        const u64 buffer = Rd<u64>(ring, offsetof(Binding::SkinSystem, ring_buffers) + index * sizeof(u64));
        const u64 view = Rd<u64>(ring, offsetof(Binding::SkinSystem, ring_views) + index * sizeof(u64));
        if (blocks.memory == 0 || !IsHeapPointer(buffer) || !IsHeapPointer(view)) {
            c_skr_declined.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        const u32 kind = Rd<u32>(view, offsetof(Binding::GraphicsView, dimension));
        const u64 memory = Rd<u64>(buffer, offsetof(Binding::GraphicsTexture, memory));
        const u32 size = Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, width));
        if ((kind != 1 && kind != 0xb) || memory == 0 || size == 0 || size > (16u << 20)) {
            c_skr_declined.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        // only the matrices this pass writes (64 bytes each, counted over the job list as the pass does), not the slot buffer's whole size
        u64 matrices = 0;
        u32 jobs = 0;
        for (u64 node = Rd<u64>(scene, offsetof(Binding::FrameData, first_skinned_object)); node != 0 && jobs < 100000; node = Rd<u64>(node), ++jobs) {
            matrices += Rd<u32>(node, offsetof(Binding::SkinnedItem, matrix_count));
        }
        const u64 bytes = std::min<u64>(size, (std::max<u64>(matrices, 1) * 64 + 0xff) & ~u64{0xff});
        const u64 block = LockedFrameAlloc(blocks.allocate, blocks.memory, bytes, 0x100);
        if (block == 0) {
            c_skr_alloc_failed.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        PointDescriptor(view, offsetof(Binding::ShaderView, buffer_descriptor[0]), block);
        PointDescriptor(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0]), block);
        NewBufferVersion(blocks, buffer);
        Wr<u64>(buffer, offsetof(Binding::GraphicsTexture, memory), block);
        r.buffer = buffer;
        r.memory = memory;
        r.block = block;
        r.bytes = bytes;
        c_skr_renamed.fetch_add(1, std::memory_order_relaxed);
        c_skr_bytes.fetch_add(bytes, std::memory_order_relaxed);
        return 0;
    });
    return r;
}
void SkinRingRestore(const SkinRename& r) {
    if (r.buffer != 0) {
        Guarded([&]() -> u64 {
            Wr<u64>(r.buffer, offsetof(Binding::GraphicsTexture, memory), r.memory);
            return 0;
        });
    }
    const u64 n = c_skr_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 255) == 1) {
        Core::DebugServer::Publish("skin_ring", {{"passes", n}, {"slots_renamed", c_skr_renamed.load()}, {"bytes", c_skr_bytes.load()}, {"declined", c_skr_declined.load()},
                                                 {"ring_allocation_failed", c_skr_alloc_failed.load()}});
    }
}

u64 PS4_SYSV_ABI SkinWrites(u64 ring, u64 scene, u64 flag, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    if (IsHeapPointer(ring) && IsHeapPointer(scene)) {
        bool work = false;
        Guarded([&]() -> u64 {
            work = Rd<u64>(scene, offsetof(Binding::FrameData, first_skinned_object)) != 0;
            return 0;
        });
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("SkinWrites");
        if (work && loop_entry != 0) {
            const SkinRename renamed = SkinRingRename(ring, scene);
            if (!(NativeZPassGen::SkinEnabled() && NativeZPassGen::HandleSkin(ring, scene, flag, loop_entry))) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(loop_entry)(ring, scene, flag);
            }
            SkinRingRestore(renamed);
            if (renamed.block != 0) {
                DirectWrite(renamed.buffer, renamed.block, renamed.bytes, Core::Device::Writer::Skinning);
            }
            return 0x8000000000000000ull;
        }
    }
    if (NativeZPassGen::SkinEnabled() && IsHeapPointer(ring) && IsHeapPointer(scene)) {
        // B3: the loop is generated
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("SkinWrites");
        if (NativeZPassGen::HandleSkin(ring, scene, flag, loop_entry)) {
            return 1;
        }
        return 0;
    }
    return 0;
}

/// This game function (object, source) fills a 160 byte light constant structure from the source (colour, position, ...) straight into the memory of a buffer of a ring of
/// three (one of the object's slots and, when the source has a second part, one of its second slots; the function moves the slot index on first), no Map.
u64 PS4_SYSV_ABI LightWrites(u64 object, u64 source, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a2, (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    // the light constants sit in a ring of three buffers that the game rewrites 4 submissions (about 2 frames) after a draw recorded them, while the raster thread
    // may still read them with the game two frames ahead (late read samples, 2026-11-04: record submit 597, slot rewritten at 601). The game runs here; the 160 bytes it wrote are then copied into a
    // fresh block of the frame ring (64 MB, lapped after about 50 frames) and the buffer's descriptor is pointed at the block, the way the game's UpdateSubresource does it for a dynamic constant buffer.
    static const u64 original = Core::GuestHooks::OriginalEntry("LightWrites");
    if (original == 0 || !IsHeapPointer(object)) {
        return 0;
    }
    reinterpret_cast<GuestFunction6>(original)(object, source, a2, a3, a4, a5);
    struct Written {
        u64 buffer, memory, bytes;
    };
    std::array<Written, 2> written{};
    Guarded([&]() -> u64 {
        const FrameBlocks blocks = OpenFrameBlocks();
        if (blocks.memory == 0) {
            return 0;
        }
        const u32 index = Rd<u32>(object, offsetof(Binding::RenderObject, slot_index));
        const u64 second = Rd<u64>(source, offsetof(Binding::Material, second_part));
        const bool has_second = second != 0 && Rd<u64>(second, offsetof(Binding::MaterialSecondPart, in_use)) != 0;
        constexpr u64 SecondSlots = offsetof(Binding::RenderObject, second_slots);
        for (const u64 slots : {u64{offsetof(Binding::RenderObject, slots)}, SecondSlots}) {
            if (slots == SecondSlots && !has_second) {
                continue;
            }
            const u64 buffer = Rd<u64>(object, slots + index * sizeof(Binding::ConstantSlot));
            if (!IsHeapPointer(buffer)) {
                continue;
            }
            const u64 memory = Rd<u64>(buffer, offsetof(Binding::GraphicsTexture, memory));
            const u32 size = Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, width));
            if (memory == 0 || size == 0 || size > 0x1000) {
                continue;
            }
            const u64 place = NewConstantPlace(buffer, size), block = place != 0 ? place : LockedFrameAlloc(blocks.allocate, blocks.memory, size, 0x10);
            written[slots == SecondSlots] = {buffer, block != 0 ? block : memory, size};
            if (block == 0) {
                continue;
            }
            std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(memory), size);
            PointConstantBuffer(blocks, buffer, block, size);
        }
        return 0;
    });
    for (const Written& w : written) {
        if (w.buffer != 0) {
            DirectWrite(w.buffer, w.memory, w.bytes, Core::Device::Writer::Light);
        }
    }
    return 0x8000000000000000ull;
}

/// The start of a frame's recording fills two small dynamic buffers directly (no Map): the input of the item tests (28,672 bytes: 256 records of 0x70)
/// and the input of the ray tests (4,096 bytes: 128 records of 32), from the arrays of the frame data. Both are announced whole (the buffers are small).
void InstallUnmapSlot();

/// The engine's camera cut of a frame, as the AA takes it: 2 (the targets were made again), or 1 (the culling saw a cut request **or a zero game step**) with a
/// non-zero step. The scene code clears its history on any of them; above 30 fps zero-step frames come in normal play (about 1 in 10, run k4_spears2), where the
/// image does not move: our AA resets only on a cut request or new targets
bool FrameCameraCut(u64 frame_data) {
    const u32 flag = Rd<u32>(frame_data, offsetof(Binding::FrameData, camera_cut));
    return flag == 2 || (flag == 1 && Rd<float>(frame_data, offsetof(Binding::FrameData, frame_step)) != 0.0f);
}

u64 PS4_SYSV_ABI RecordingWrites(u64 device, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a1, (void)a2, (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    // The engine calls BeginRecording twice a frame: on its render thread with the FrameData and a third argument 0, before it records that frame, and on a job
    // worker with another object and 1 (that object holds no cut flag; its call once overwrote the frame's cut in a shared slot). Only the first one
    // starts a frame, on its own thread (F2b: frame generation takes the cut without an AA too).
    if ((a2 & 0xff) == 0 && IsHeapPointer(a1)) {
        Core::Vkb::Aa::OpenFrame(&FrameCameraCut, a1);
    } else {
        Core::Vkb::Aa::StartWithoutFrame();
    }
    if (!IsHeapPointer(device)) {
        return 0;
    }
    NextPictureOfPlaces();
    NativeDevice::DrainDeferredFrees(); // the frees the engine asked for some frames ago (was reached through the writer announcements' frame start until 2026-11-20)
    InstallUnmapSlot();
    // The two buffers are one buffer each; the async dispatches of the frame read them through their views. For the length of the call the memory pointer, and until the next
    // frame the address in the descriptor of the buffer and of every view of it, point at a fresh block of the frame ring.
    static const u64 original = Core::GuestHooks::OriginalEntry("RecordingWrites");
    if (original == 0) {
        return 0;
    }
    struct Renamed {
        u64 buffer, memory, block, bytes;
    };
    std::array<Renamed, 2> renamed{};
    static std::atomic<u64> calls{0}, buffers_renamed{0}, views_renamed{0}, views_skipped{0}, declined{0}, alloc_failed{0};
    Guarded([&]() -> u64 {
        const FrameBlocks blocks = OpenFrameBlocks();
        if (blocks.memory == 0) {
            declined.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        u32 k = 0;
        for (const u64 field : {u64{offsetof(Binding::RenderDevice, item_tests.input_buffer)}, u64{offsetof(Binding::RenderDevice, ray_tests.input_buffer)}}) {
            const u64 buffer = Rd<u64>(device, field);
            if (!IsHeapPointer(buffer) || Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, kind)) != 1) {
                declined.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 memory = Rd<u64>(buffer, offsetof(Binding::GraphicsTexture, memory));
            const u32 width = Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, width));
            if (memory == 0 || width == 0 || width > (1u << 22)) {
                declined.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 block = LockedFrameAlloc(blocks.allocate, blocks.memory, width, 0x100);
            if (block == 0) {
                alloc_failed.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            static std::mutex offsets_mutex;
            static std::map<std::pair<u64, u64>, u64> offsets; // (object, descriptor word) -> the descriptor's offset into the buffer, learned while it still points into the buffer's own memory
            const auto point = [&](u64 object, u64 word0) {
                // a descriptor at object + word0: keep its offset into the buffer, move its base onto the block. The descriptor keeps the previous frame's block until here, so the offset is remembered.
                const u64 address = Binding::BufferAddress(Rd<u32>(object, word0), Rd<u32>(object, word0 + sizeof(u32)));
                u64 offset = 0;
                {
                    std::scoped_lock lock{offsets_mutex};
                    const auto it = offsets.find({object, word0});
                    if (it != offsets.end()) {
                        offset = it->second;
                    } else if (address >= memory && address < memory + width) {
                        offset = address - memory;
                        offsets.emplace(std::make_pair(object, word0), offset);
                    } else {
                        return false;
                    }
                }
                PointDescriptor(object, word0, block + offset);
                return true;
            };
            static std::mutex views_mutex;
            static std::unordered_map<u64, std::pair<std::vector<u64>, std::vector<u64>>> views_of; // buffer -> (its shader views, its output views), found once
            std::pair<std::vector<u64>, std::vector<u64>> views;
            {
                std::scoped_lock lock{views_mutex};
                auto& cached = views_of[buffer];
                if (cached.first.empty() && cached.second.empty()) {
                    NativeDevice::ViewsOf(buffer, cached.first, cached.second);
                }
                views = cached;
            }
            point(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0]));
            for (const u64 view : views.first) {
                (point(view, offsetof(Binding::ShaderView, buffer_descriptor[0])) ? views_renamed : views_skipped).fetch_add(1, std::memory_order_relaxed);
            }
            for (const u64 view : views.second) {
                (point(view, offsetof(Binding::GpuOutputView, buffer_descriptor[0])) ? views_renamed : views_skipped).fetch_add(1, std::memory_order_relaxed);
            }
            Wr<u64>(buffer, offsetof(Binding::GraphicsTexture, memory), block);
            renamed[k++] = {buffer, memory, block, width};
            buffers_renamed.fetch_add(1, std::memory_order_relaxed);
        }
        return 0;
    });
    reinterpret_cast<GuestFunction6>(original)(device, a1, a2, a3, a4, a5);
    Guarded([&]() -> u64 {
        for (const Renamed& r : renamed) {
            if (r.buffer != 0) {
                Wr<u64>(r.buffer, offsetof(Binding::GraphicsTexture, memory), r.memory);
            }
        }
        return 0;
    });
    for (const Renamed& r : renamed) {
        if (r.buffer != 0) {
            DirectWrite(r.buffer, r.block, r.bytes, Core::Device::Writer::FrameStart);
        }
    }
    const u64 n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 255) == 1) {
        Core::DebugServer::Publish("recording_ring", {{"calls", n}, {"buffers_renamed", buffers_renamed.load()}, {"views_renamed", views_renamed.load()},
                                                      {"views_outside_the_buffer", views_skipped.load()}, {"declined", declined.load()}, {"ring_allocation_failed", alloc_failed.load()}});
    }
    return 0x8000000000000000ull;
}

/// The graphics context's Unmap(context, resource, subresource) is an empty function in the engine (it only returns), too short for a hook. Its entry
/// in the context's function table is replaced by this function (installed once, when the first Map is seen, after the image is relocated): it tells the
/// device layer that the writes into the memory the thread's Map of this resource handed out are finished.

u64 PS4_SYSV_ABI UnmapSlot(u64 ctx, u64 resource, u64 subresource) {
    (void)ctx, (void)subresource;
    if (Core::Device::TextureMapOpenFor(resource)) {
        Core::Device::FinishTextureMap(); // issue 259: the CPU is done with the texture Map's block
    }
    if (t_dyn_map.resource != 0 && t_dyn_map.resource == resource) {
        Core::Device::Hook::UnmapBuffer(t_dyn_map.memory, t_dyn_map.bytes); // the in-place Map's writes into our device buffer
        t_dyn_map = {};
    }
    return 0;
}

void InstallUnmapSlot() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) {
        return;
    }
    if (ImageBase() == 0) {
        done.store(false);
        return;
    }
    auto* slot = reinterpret_cast<u64*>(Binding::InGame(Binding::At::GraphicsContextFunctions));
    if (const u64 empty = Binding::InGame(Binding::At::EmptyUnmap); *slot != empty) {
        TLG_LOG(CP, Error, "native updates: the Unmap slot holds {:#x}, expected {:#x}: not installed", *slot, empty);
        return;
    }
#ifdef _WIN32
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(u64), PAGE_READWRITE, &old_protect)) { // the table is read only after relocation
        TLG_LOG(CP, Error, "native updates: cannot make the Unmap slot writable");
        return;
    }
    *slot = reinterpret_cast<u64>(&UnmapSlot);
    VirtualProtect(slot, sizeof(u64), old_protect, &old_protect);
#else
    if (!WriteProtectedSlot(slot, reinterpret_cast<u64>(&UnmapSlot))) { // the table is read only after relocation
        TLG_LOG(CP, Error, "native updates: cannot make the Unmap slot writable");
        return;
    }
#endif
    LOG_INFO(Core, "native updates: the Unmap slot of the device context is replaced");
}

/// Runs the game's Map of a texture. The dispatch it writes copies the block it hands out into the texture; `copies` holds it until our own copy is made.
u64 MapTextureBlock(u64 original, u64 ctx, u64 resource, u64 subresource, u64 type, u64 a4, u64 size, u64 out, Core::Device::DriverWork::Held& copies) {
    Core::Device::FinishTextureMap(); // an earlier texture Map of this thread is complete
    Core::Device::DriverWork::Promise promise;
    const u64 result = reinterpret_cast<GuestMap7>(original)(ctx, resource, subresource, type, a4, size, out);
    copies = promise.Take();
    return result;
}
/// The block goes into our image when the processor is done with it.
void OpenTextureBlock(u64 resource, u64 subresource, u64 out, const Core::Device::DriverWork::Held& copies) {
    Core::Device::OpenTextureMap({.resource = resource,
                                  .texture = Rd<u64>(resource, offsetof(Binding::GraphicsTexture, id)),
                                  .block = reinterpret_cast<const u8*>(Rd<u64>(out)),
                                  .subresource = static_cast<u32>(subresource),
                                  .row_bytes = Rd<u32>(out, offsetof(Binding::MappedMemory, row_bytes)),
                                  .slice_bytes = Rd<u32>(out, offsetof(Binding::MappedMemory, slice_bytes)),
                                  .width = Rd<u32>(resource, offsetof(Binding::GraphicsTexture, width)),
                                  .height = Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) == 2 ? 1u : Rd<u32>(resource, offsetof(Binding::GraphicsTexture, height))}, // (a 1D texture has no height)
                                 copies);
}

u64 PS4_SYSV_ABI TagMap(u64 ctx, u64 resource, u64 subresource, u64 type, u64 a4, u64 size, u64 ret, u64 caller_rsp) {
    if (ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) == 1) {
        InstallUnmapSlot(); // the Unmap is where an in-place Map's writes are finished
        if (t_dyn_map.resource != 0) {
            Core::Device::Hook::UnmapBuffer(t_dyn_map.memory, t_dyn_map.bytes); // the Map before had no Unmap on this thread: its writes are taken now
            t_dyn_map = {};
        }
        // the engine's Map runs here; the pointer it hands out is the buffer's own memory (in place) or another block (the frame ring)
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = StackArgument<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            const u64 result = reinterpret_cast<GuestMap7>(original_map)(ctx, resource, subresource, type, a4, size, out_map);
            const u64 pointer = Rd<u64>(out_map), memory = Rd<u64>(resource, offsetof(Binding::GraphicsTexture, memory)), bytes = Rd<u32>(resource, offsetof(Binding::GraphicsTexture, width));
            const bool in_place = pointer >= memory && pointer < memory + std::max<u64>(bytes, 1);
            Core::Device::Hook::MapBuffer(Rd<u64>(resource, offsetof(Core::Binding::GraphicsTexture, id)), static_cast<u32>(type), Rd<u32>(resource, offsetof(Binding::GraphicsTexture, height)), pointer, bytes, in_place);
            if (in_place && type != 1 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, height)) == 2) {
                t_dyn_map = {resource, memory, bytes};
            }
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    if (ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) >= 2 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) <= 4 && (type == 1 || type == 3) &&
        TextureUsage(resource) == 3) {
        // A staging texture mapped for reading (the CPU's auto-exposure reads a 16x16 R32F luminance texture this way every frame). The engine's Map runs and hands
        // out the texture's memory and row pitch; the result of our copy into it is written there before the caller reads it
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = StackArgument<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            Core::Device::DriverWork::Held copies;
            const u64 result = MapTextureBlock(original_map, ctx, resource, subresource, type, a4, size, out_map, copies);
            const u64 pointer = Rd<u64>(out_map);
            const u32 row_pitch = Rd<u32>(out_map, offsetof(Binding::MappedMemory, row_bytes)), depth_pitch = Rd<u32>(out_map, offsetof(Binding::MappedMemory, slice_bytes)); // the engine's mapped subresource: pointer, row pitch, depth pitch
            if (pointer != 0) {
                Core::Device::Hook::ReadTexture(Rd<u64>(resource, offsetof(Binding::GraphicsTexture, id)), static_cast<u32>(subresource), reinterpret_cast<u8*>(pointer), row_pitch, depth_pitch);
            }
            if (static_cast<u32>(result) == 0 && pointer != 0 && type == 3) {
                OpenTextureBlock(resource, subresource, out_map, copies); // mapped to read and write: what the processor changes goes back into the texture
            } else {
                Core::Device::DriverWork::Settle(copies, false);
            }
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    if (ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) >= 2 &&
        Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) <= 4 && (type == 2 || type == 3 || type == 4)) {
        // issue 259: a Map of a texture for writing hands out a linear block (row and depth pitch from
        // the surface info) and records a GPU copy of that block into the texture in the game's command buffer, which nobody runs. The
        // game fills small dynamic textures this way every frame (the water height maps the wetness pass reads: without them every vertex under the water's rest
        // height turned wet). The engine's function runs; the block is copied into our image when the CPU is done with it (device/texture_map.h).
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = StackArgument<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            Core::Device::DriverWork::Held copies;
            const u64 result = MapTextureBlock(original_map, ctx, resource, subresource, type, a4, size, out_map, copies);
            const u64 pointer = Rd<u64>(out_map);
            if (static_cast<u32>(result) == 0 && pointer != 0) {
                OpenTextureBlock(resource, subresource, out_map, copies);
            } else {
                Core::Device::DriverWork::Settle(copies, false);
                Core::Vkb::NoteTextureMapNoPointer();
            }
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    return 0;
}

} // namespace

u64 FindMapHandler(const std::string& name) {
    if (name == "skip_resource_limits") {
        return reinterpret_cast<u64>(&SkipResourceLimits);
    }
    if (name == "recording_writes") {
        return reinterpret_cast<u64>(&RecordingWrites);
    }
    if (name == "light_writes") {
        return reinterpret_cast<u64>(&LightWrites);
    }
    if (name == "render_data_create_guard") {
        return reinterpret_cast<u64>(&RenderDataCreateGuard);
    }
    if (name == "skin_writes") {
        return reinterpret_cast<u64>(&SkinWrites);
    }
    if (name == "tag_map") {
        return reinterpret_cast<u64>(&TagMap);
    }
    if (name == "dyn_texture_fill") {
        return reinterpret_cast<u64>(&DynTextureFill);
    }
    if (name == "ring_discover") {
        return reinterpret_cast<u64>(&RingDiscover);
    }
    if (name == "staging_worker_window") {
        return reinterpret_cast<u64>(&StagingWorkerWindow);
    }
    if (name == "asyncmap_note") {
        return reinterpret_cast<u64>(&NoteAsyncMap);
    }
    return 0;
}

} // namespace Core::NativeDraw
