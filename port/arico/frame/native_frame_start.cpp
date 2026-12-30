// SPDX-License-Identifier: GPL-2.0-or-later
// See native_frame_start.h. Written from our notes on it and the
// disassembly of the release loop.
//
// What a frame's rotation does, on the render thread, once per frame after the swap chain's BeginFrame:
//   1. the previous frame's back buffer texture and its render target view (render device + 0x2f0 / + 0x2f8) are released (64-bit reference count at object + 8, the
//      object's virtual + 0x10 when it drops to zero);
//   2. the new frame's graphics context and back buffer are taken from the swap chain (render device + 0x2d0): context = swap + 0x40 + 8 * (swap + 0x38), texture / view =
//      swap + 0x90 / 0x98 + 0x48 * (swap + 0x530), each texture / view referenced once more;
//   3. a block of the frame ring is taken (the engine's helper AllocateFrameRingBlock) and the frame counter (render device + 0x3c0) goes up;
//   4. the frame's flags are reset (+0x0c = +0x10, +0x10..0x1f = 0, +0x28 = 0) and the device command queue is emptied (+0x158..0x177, count + 0x178);
//   5. the deferred release list (+0x140, count + 0x148, under the lock + 0x154 that other threads take to add to it) is run: ids 0x110..0x114 release the post-processing
//      targets of slot id - 0x110 (the engine's helper ReleasePostTargets on render device + 0x3e10 + 0x60 * slot), pointers above 0x200 drop one 32-bit reference (object + 8) and
//      are destroyed through their virtual + 0x8 when it was the last; other small ids are ignored;
//   6. the new context's topology word (+0x4480) is set to 4 (triangle list), with its dirty bit (+0x447c bit 0).
// Rare frames (queued device commands: shader reload, context reset, flags; or a settings change that rebuilds the samplers) are left to the engine's function whole.

#include <atomic>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>

#include "arico/binding/native_guest.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/render_device.h"
#include "arico/diag/switch_reader.h"
#include "arico/binding/game_image.h"
#include "arico/binding/object_functions.h"
#include "arico/frame/native_frame_start.h"

namespace Core::NativeFrameStart {
using namespace Core::Binding;
namespace {

using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::W;

using Call1 = void(PS4_SYSV_ABI*)(u64);

void Virtual(u64 object, u32 slot) {
    const u64 vtable = R<u64>(object);
    reinterpret_cast<Call1>(R<u64>(vtable + slot))(object);
}

/// A texture or view of the swap chain: 64-bit reference count at + 8, released through virtual + 0x10.
void Release64(u64 render_device, u32 field) {
    const u64 object = R<u64>(render_device + field);
    if (object == 0) {
        return;
    }
    if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
        Virtual(object, offsetof(ObjectFunctions, destroy));
    }
    W<u64>(render_device + field, 0);
}
void Take64(u64 render_device, u32 field, u64 object) {
    W<u64>(render_device + field, object);
    std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + offsetof(GraphicsObject, references))).fetch_add(1);
}

std::atomic<u64> frames_ours{0}, frames_engine{0}, released_objects{0}, released_targets{0}, lock_spins{0};

} // namespace

u64 PS4_SYSV_ABI FrameRotate(u64 rd, u64, u64, u64, u64, u64, u64) {
    if (rd < 0x100000000ull || rd >= (1ull << 47)) {
        return 0;
    }
    const u64 settings = R<u64>(rd + offsetof(RenderDevice, settings));
    if (R<u32>(rd + offsetof(RenderDevice, queued_commands)) != 0 || (settings != 0 && R<u32>(settings + offsetof(DeviceSettings, pending_changes)) != 0)) {
        frames_engine.fetch_add(1, std::memory_order_relaxed);
        return 0; // queued device commands or a settings change: the engine's function
    }
    const u64 swap = R<u64>(rd + offsetof(RenderDevice, swap_chain));

    // 1 + 2: back buffer of the new frame, its context
    Release64(rd, offsetof(RenderDevice, back_buffer_texture));
    Release64(rd, offsetof(RenderDevice, back_buffer_view));
    W<u64>(rd + offsetof(RenderDevice, context), R<u64>(swap + offsetof(SwapChain, contexts[0]) + 8ull * R<u32>(swap + offsetof(SwapChain, context_index))));
    const u64 image = swap + sizeof(SwapImage) * R<u32>(swap + offsetof(SwapChain, image_index));
    Take64(rd, offsetof(RenderDevice, back_buffer_texture), R<u64>(image + offsetof(SwapChain, images[0].texture)));
    Take64(rd, offsetof(RenderDevice, back_buffer_view), R<u64>(image + offsetof(SwapChain, images[0].view)));

    // 3: frame ring block, frame counter
    reinterpret_cast<Call1>(Global(At::AllocateFrameRingBlock))(rd);
    W<u64>(rd + offsetof(RenderDevice, frame_counter), R<u64>(rd + offsetof(RenderDevice, frame_counter)) + 1);

    // 4: frame flags, the (empty) command queue
    W<u32>(rd + offsetof(RenderDevice, frame_flags), R<u32>(rd + offsetof(RenderDevice, draw_count)));
    W<u8>(rd + offsetof(RenderDevice, reset_wanted), 0);
    std::memset(reinterpret_cast<void*>(rd + offsetof(RenderDevice, draw_count)), 0, 0x10);
    std::memset(reinterpret_cast<void*>(rd + offsetof(RenderDevice, command_queue)), 0, sizeof(RenderDevice::command_queue));
    W<u32>(rd + offsetof(RenderDevice, queued_commands), 0);

    // 5: deferred releases, under the list's lock
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(rd + offsetof(RenderDevice, release_list.lock)));
    for (u32 expected = 0; !lock.compare_exchange_weak(expected, 1); expected = 0) {
        lock_spins.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
    }
    const u64 list = R<u64>(rd + offsetof(RenderDevice, release_list.data));
    const u32 count = R<u32>(rd + offsetof(RenderDevice, release_list.count));
    for (u32 i = 0; i < count; ++i) {
        const u64 entry = R<u64>(list + 8ull * i);
        if (entry <= HighestReleaseId) {
            if (entry >= FirstPostTargetsId && entry <= LastPostTargetsId) {
                reinterpret_cast<Call1>(Global(At::ReleasePostTargets))(rd + offsetof(RenderDevice, post_targets) + sizeof(PostTargetSlot) * (entry - FirstPostTargetsId));
                released_targets.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        const s32 refs = R<s32>(entry + offsetof(CountedObject, references));
        W<s32>(entry + offsetof(CountedObject, references), refs - 1);
        if (refs <= 1) {
            Virtual(entry, offsetof(ObjectFunctions, destroy_and_free));
        }
        released_objects.fetch_add(1, std::memory_order_relaxed);
    }
    if (count != 0) {
        W<u32>(rd + offsetof(RenderDevice, release_list.count), 0);
    }
    u32 held = 1;
    lock.compare_exchange_strong(held, 0);

    // 6: the new context starts with a triangle list
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != 4) {
        W<u32>(ctx + offsetof(GraphicsContext, topology), 4);
        W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
    }
    frames_ours.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

nlohmann::json Report() {
    return {{"frames_ours", frames_ours.load()}, {"frames_engine", frames_engine.load()}, {"deferred_objects_released", released_objects.load()},
            {"post_targets_released", released_targets.load()}, {"lock_spins", lock_spins.load()}, {"legacy", false}};
}

} // namespace Core::NativeFrameStart
