// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A new block of memory for the scene constants the game rewrites while earlier draws still need the old values.

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include "arico/binding/frame_data.h"
#include "arico/binding/game_array.h"
#include "arico/binding/batch.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/game_addresses.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_debug_server.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/game_image.h"
#include "arico/device/frame_blocks.h"
#include "arico/device/slot_ring.h"

namespace Core::NativeDraw {

namespace {

// The scene's per object constant slots: a ring of three groups of 8192 slot buffers of 0x130 bytes. Two game functions take the next slot and write the object's constants
// straight into the slot buffer's memory, with no Map in between, on the thread that fills the frame data; a group comes back after 3 frames, while the raster thread (the
// game runs up to two frames ahead) may still read it. So each slot the call took is copied, after the call, into a fresh block of the frame ring and the slot buffer's
// descriptor points there (as LightWrites does for the lights): the draw recorded later binds the block, and the next frame's write into the slot's own memory touches
// nothing a frame in flight reads.
// Check: the slots copied are compared with their memory again before the next call and at the group switch; a difference means a write after the copy (lost to the draw).
u32 SceneSlotGroup() {
    return Binding::GameVariable<u32>(Binding::At::SceneSlotGroup);
}

struct SlotCopy {
    u64 memory, block;
    u32 size, slot;
    u64 buffer;
};
std::mutex g_slot_ring_mutex;
std::vector<SlotCopy> g_slot_copies; ///< slots copied since the last check (under g_slot_ring_mutex)
std::atomic<u64> c_sr_calls{0}, c_sr_slots{0}, c_sr_bytes{0}, c_sr_skipped{0}, c_sr_alloc_failed{0}, c_sr_checked{0}, c_sr_changed{0}, c_sr_group_reset{0};

} // namespace

void SlotRingCheck(const char* where) {
    std::vector<SlotCopy> copies;
    {
        std::scoped_lock lock{g_slot_ring_mutex};
        copies.swap(g_slot_copies);
    }
    for (const SlotCopy& c : copies) {
        c_sr_checked.fetch_add(1, std::memory_order_relaxed);
        const u8* now = reinterpret_cast<const u8*>(c.memory);
        const u8* then = reinterpret_cast<const u8*>(c.block);
        if (std::memcmp(now, then, c.size) == 0) {
            continue;
        }
        c_sr_changed.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<u32> examples{0};
        if (examples.fetch_add(1, std::memory_order_relaxed) < 24) {
            u32 off = 0;
            while (off < c.size && now[off] == then[off]) {
                ++off;
            }
            Core::RareEvents::Note("slot_ring_written_after_copy", fmt::format("slot {} memory {:#x}: first differing byte at +{:#x} (checked {})", c.slot, c.memory, off, where));
        }
    }
}

namespace {

void SlotRingCopy(u32 group, u32 first, u32 upto) {
    if (ImageBase() == 0 || group >= 3 || upto <= first || upto > 8192) {
        return;
    }
    std::vector<SlotCopy> made;
    Guarded([&]() -> u64 {
        const FrameBlocks blocks = OpenFrameBlocks();
        if (blocks.memory == 0) {
            return 0;
        }
        const u64 ring = Binding::GameVariable<u64>(Binding::At::SceneSlotRing + group * sizeof(Binding::GameArray));
        if (!IsHeapPointer(ring)) {
            return 0;
        }
        for (u32 i = first; i < upto; ++i) {
            const u64 slot = Rd<u64>(ring, i * sizeof(u64));
            const u64 buffer = IsHeapPointer(slot) ? Rd<u64>(slot, offsetof(Binding::SceneSlot, buffer)) : 0;
            if (!IsHeapPointer(buffer)) {
                c_sr_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 memory = Rd<u64>(buffer, offsetof(Binding::GraphicsTexture, memory));
            const u32 size = Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, width));
            if (memory == 0 || size == 0 || size > 0x1000) {
                c_sr_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 block = LockedFrameAlloc(blocks.allocate, blocks.memory, size, 0x10, true);
            if (block == 0) {
                c_sr_alloc_failed.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(memory), size);
            PointConstantBuffer(blocks, buffer, block, size);
            c_sr_slots.fetch_add(1, std::memory_order_relaxed);
            c_sr_bytes.fetch_add(size, std::memory_order_relaxed);
            made.push_back({memory, block, size, i, buffer});
        }
        std::scoped_lock lock{g_slot_ring_mutex};
        if (g_slot_copies.size() < 20000) {
            g_slot_copies.insert(g_slot_copies.end(), made.begin(), made.end());
        }
        return 0;
    });
    for (const SlotCopy& c : made) {
        DirectWrite(c.buffer, c.block, c.size, Core::Device::Writer::SceneSlot);
    }
    const u64 n = c_sr_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 1023) == 1) {
        Core::DebugServer::Publish("slot_ring", {{"calls", n}, {"slots_copied", c_sr_slots.load()}, {"bytes_copied", c_sr_bytes.load()}, {"skipped", c_sr_skipped.load()},
                                                 {"ring_allocation_failed", c_sr_alloc_failed.load()}, {"slots_checked", c_sr_checked.load()},
                                                 {"slots_written_after_the_copy", c_sr_changed.load()}, {"group_resets_seen", c_sr_group_reset.load()}});
    }
}

/// Runs the slot writer `name` itself (`run(its address)` makes the call) and copies the slots it took (the frame data counts them, same group);
/// false: the original runs as usual
template <typename Run>
bool SlotRingRun(const char* name, u64 frame, Run&& run) {
    if (!IsHeapPointer(frame)) {
        return false;
    }
    const u64 original = Core::GuestHooks::OriginalEntry(name);
    if (original == 0 || ImageBase() == 0) {
        return false;
    }
    SlotRingCheck("next call");
    const u32 group = SceneSlotGroup();
    const u32 before = Rd<u32>(frame, offsetof(Binding::FrameData, used_slot_count));
    run(original);
    const u32 after = Rd<u32>(frame, offsetof(Binding::FrameData, used_slot_count));
    const u32 group_after = SceneSlotGroup();
    if (group_after != group || after < before) {
        c_sr_group_reset.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    SlotRingCopy(group, before, after);
    return true;
}

} // namespace

/// Runs where the game moves on to the next group: the slot ring's check at the group switch.
u64 PS4_SYSV_ABI SceneGroupAdvanceHook(Core::GuestHooks::MidContext* ctx) {
    (void)ctx;
    SlotRingCheck("group switch");
    return 0;
}

/// Our BuildBatches (native_scene_draw.cpp) run inside the same slot ring copy as the engine's own function under its hook.
void SlotRingAround(u64 frame, void (*body)(void*), void* ctx) {
    if (!IsHeapPointer(frame) || ImageBase() == 0) {
        body(ctx);
        return;
    }
    SlotRingCheck("next call");
    const u32 group = SceneSlotGroup();
    const u32 before = Rd<u32>(frame, offsetof(Binding::FrameData, used_slot_count));
    body(ctx);
    const u32 after = Rd<u32>(frame, offsetof(Binding::FrameData, used_slot_count));
    const u32 group_after = SceneSlotGroup();
    if (group_after != group || after < before) {
        c_sr_group_reset.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    SlotRingCopy(group, before, after);
}

u64 PS4_SYSV_ABI SceneSlotWrites(u64 frame, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)ret;
    if (SlotRingRun("SceneSlotWrites", frame, [&](u64 original) {
            const float distance = *reinterpret_cast<const float*>(caller_rsp - Core::GuestHooks::SavedXmm0Below);
            reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, float)>(original)(frame, a1, a2, a3, a4, a5, distance);
        })) {
        return 0x8000000000000000ull;
    }
    return 0;
}

thread_local std::vector<std::array<u64, 6>>* t_matrix_call_log = nullptr;
/// For the check of our batches: the matrix slot writes of this thread are logged into `log` while it is set (nullptr ends it).
void SetMatrixCallLog(std::vector<std::array<u64, 6>>* log) {
    t_matrix_call_log = log;
}

u64 PS4_SYSV_ABI SceneSlotWritesMatrices(u64 frame, u64 kind, u64 a1, u64 a2, u64 a3, u64 a4, u64 ret, u64 caller_rsp) {
    if (t_matrix_call_log != nullptr) {
        t_matrix_call_log->push_back({frame, kind, a1, a2, a3, a4});
    }
    (void)ret;
    static std::atomic<u64> calls{0}, slot_calls{0};
    const u64 n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((kind & 0xffffffffull) != 0x14) {
        slot_calls.fetch_add(1, std::memory_order_relaxed);
    }
    if ((n & 255) == 1) {
        Core::DebugServer::Publish("scene_slot_matrix_writer", {{"calls", n}, {"calls_that_take_a_slot", slot_calls.load()}, {"note", "the game function that writes the matrices of a scene slot, announced before it runs"}});
    }
    if ((kind & 0xffffffffull) != 0x14 && SlotRingRun("SceneSlotWritesMatrices", frame, [&](u64 original) {
            const u64 start = *reinterpret_cast<const u64*>(caller_rsp); // the seventh argument (the first vertex) lies on the caller's stack
            reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(original)(frame, kind, a1, a2, a3, a4, start);
        })) {
        return 0x8000000000000000ull;
    }
    return 0;
}

u64 FindSlotRingHandler(const std::string& name) {
    if (name == "scene_slot_writes") {
        return reinterpret_cast<u64>(&SceneSlotWrites);
    }
    if (name == "scene_slot_writes_matrices") {
        return reinterpret_cast<u64>(&SceneSlotWritesMatrices);
    }
    if (name == "native_scene_group_advance") {
        return reinterpret_cast<u64>(&SceneGroupAdvanceHook);
    }
    return 0;
}

} // namespace Core::NativeDraw
