// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A8: see native_frame_start.h. Written from the line notes of engine.db (RenderDev_vfn10_RotateFrameResources, line pass 2026-11-18) and the
// disassembly of the release loop.
//
// What a frame's rotation does, on the render thread, once per frame after the swap chain's BeginFrame:
//   1. the previous frame's back buffer texture and its render target view (render device + 0x2f0 / + 0x2f8) are released (64-bit reference count at object + 8, the
//      object's virtual + 0x10 when it drops to zero);
//   2. the new frame's graphics context and back buffer are taken from the swap chain (render device + 0x2d0): context = swap + 0x40 + 8 * (swap + 0x38), texture / view =
//      swap + 0x90 / 0x98 + 0x48 * (swap + 0x530), each texture / view referenced once more;
//   3. a block of the frame ring is taken (the engine's helper 0x01c7f020) and the frame counter (render device + 0x3c0) goes up;
//   4. the frame's flags are reset (+0x0c = +0x10, +0x10..0x1f = 0, +0x28 = 0) and the device command queue is emptied (+0x158..0x177, count + 0x178);
//   5. the deferred release list (+0x140, count + 0x148, under the lock + 0x154 that other threads take to add to it) is run: ids 0x110..0x114 release the post-processing
//      targets of slot id - 0x110 (the engine's helper 0x01eed240 on render device + 0x3e10 + 0x60 * slot), pointers above 0x200 drop one 32-bit reference (object + 8) and
//      are destroyed through their virtual + 0x8 when it was the last; other small ids are ignored;
//   6. the new context's topology word (+0x4480) is set to 4 (triangle list), with its dirty bit (+0x447c bit 0).
// Rare frames (queued device commands: shader reload, context reset, flags; or a settings change that rebuilds the samplers) are left to the engine's function whole.

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_frame_start.h"

namespace Core::NativeFrameStart {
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
u64 Fn(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}

constexpr u64 AllocFrameRingBlock = 0x01c7f020; // RenderDev_AllocFrameRingBlock(render device)
constexpr u64 ReleasePostTargets = 0x01eed240;  // ComputePost_ReleaseTargets(target slot)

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
    if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + 8)).fetch_sub(1) == 1) {
        Virtual(object, 0x10);
    }
    W<u64>(render_device + field, 0);
}
void Take64(u64 render_device, u32 field, u64 object) {
    W<u64>(render_device + field, object);
    std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + 8)).fetch_add(1);
}

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_FRAME_START"); return e != nullptr && e[0] == '1'; }();
    return on;
}

std::atomic<u64> frames_ours{0}, frames_engine{0}, released_objects{0}, released_targets{0}, lock_spins{0};

} // namespace

u64 PS4_SYSV_ABI FrameRotate(u64 rd, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn() || rd < 0x100000000ull || rd >= (1ull << 47)) {
        return 0;
    }
    const u64 settings = R<u64>(rd + 0x130);
    if (R<u32>(rd + 0x178) != 0 || (settings != 0 && R<u32>(settings + 0x20) != 0)) {
        frames_engine.fetch_add(1, std::memory_order_relaxed);
        return 0; // queued device commands or a settings change: the engine's function
    }
    const u64 swap = R<u64>(rd + 0x2d0);

    // 1 + 2: back buffer of the new frame, its context
    Release64(rd, 0x2f0);
    Release64(rd, 0x2f8);
    W<u64>(rd + 0x2d8, R<u64>(swap + 0x40 + 8ull * R<u32>(swap + 0x38)));
    const u64 image = swap + 0x48ull * R<u32>(swap + 0x530);
    Take64(rd, 0x2f0, R<u64>(image + 0x90));
    Take64(rd, 0x2f8, R<u64>(image + 0x98));

    // 3: frame ring block, frame counter
    reinterpret_cast<Call1>(Fn(AllocFrameRingBlock))(rd);
    W<u64>(rd + 0x3c0, R<u64>(rd + 0x3c0) + 1);

    // 4: frame flags, the (empty) command queue
    W<u32>(rd + 0x0c, R<u32>(rd + 0x10));
    W<u8>(rd + 0x28, 0);
    std::memset(reinterpret_cast<void*>(rd + 0x10), 0, 0x10);
    std::memset(reinterpret_cast<void*>(rd + 0x158), 0, 0x20);
    W<u32>(rd + 0x178, 0);

    // 5: deferred releases, under the list's lock
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(rd + 0x154));
    for (u32 expected = 0; !lock.compare_exchange_weak(expected, 1); expected = 0) {
        lock_spins.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
    }
    const u64 list = R<u64>(rd + 0x140);
    const u32 count = R<u32>(rd + 0x148);
    for (u32 i = 0; i < count; ++i) {
        const u64 entry = R<u64>(list + 8ull * i);
        if (entry <= 0x200) {
            if (entry >= 0x110 && entry <= 0x114) {
                reinterpret_cast<Call1>(Fn(ReleasePostTargets))(rd + 0x3e10 + 0x60 * (entry - 0x110));
                released_targets.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        const s32 refs = R<s32>(entry + 8);
        W<s32>(entry + 8, refs - 1);
        if (refs <= 1) {
            Virtual(entry, 0x8);
        }
        released_objects.fetch_add(1, std::memory_order_relaxed);
    }
    if (count != 0) {
        W<u32>(rd + 0x148, 0);
    }
    u32 held = 1;
    lock.compare_exchange_strong(held, 0);

    // 6: the new context starts with a triangle list
    const u64 ctx = R<u64>(rd + 0x2d8);
    if (R<u32>(ctx + 0x4480) != 4) {
        W<u32>(ctx + 0x4480, 4);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
    frames_ours.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

nlohmann::json Report() {
    return {{"frames_ours", frames_ours.load()}, {"frames_engine", frames_engine.load()}, {"deferred_objects_released", released_objects.load()},
            {"post_targets_released", released_targets.load()}, {"lock_spins", lock_spins.load()}, {"legacy", LegacyOn()}};
}

} // namespace Core::NativeFrameStart
