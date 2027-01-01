// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A new block of memory for the scene constants the game rewrites while earlier draws still need the old values.

#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>
#include "arico/binding/frame_data.h"
#include "arico/binding/frame_ring.h"
#include "arico/binding/graphics_device.h"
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
u32 SceneSlotGroup() {
    return Binding::GameVariable<u32>(Binding::At::SceneSlotGroup);
}

std::atomic<u64> c_sr_calls{0}, c_sr_slots{0}, c_sr_bytes{0}, c_sr_skipped{0}, c_sr_alloc_failed{0}, c_sr_group_reset{0}, c_sr_pieces{0};

/// The blocks are cut out of 64 KB pieces of the frame ring: the game's allocator takes at least 0x440 bytes more than asked for, every time, and one lock and one call each. A
/// new frame starts a new piece (the allocator's frame index moves at the frame's end), so no block is older in the ring than one allocated by itself. The threads that fill the
/// next frame's data take them while the render thread may still end the frame before: such a block counts to that earlier frame, as the light and skin blocks do. Its bytes are
/// only written again after a whole lap of the ring (64 MB; the frames in flight held at most 28 MB in the heaviest scene).
struct SlotPiece {
    u64 at = 0, end = 0, allocator = 0;
    u32 index = 0, frame = 0;
};
thread_local SlotPiece t_slot_piece{};
u64 SlotBlock(const FrameBlocks& blocks, u32 size) {
    constexpr u64 PieceBytes = 64 * 1024, Line = 64;
    SlotPiece& p = t_slot_piece;
    const u32 index = Rd<u32>(blocks.memory, offsetof(Binding::FrameRing, frame_index)), frame = Rd<u32>(blocks.device, offsetof(Binding::GraphicsDevice, frame));
    const u64 need = (size + Line - 1) & ~(Line - 1);
    if (p.at + need > p.end || p.allocator != blocks.memory || p.index != index || p.frame != frame) {
        const u64 piece = LockedFrameAlloc(blocks.allocate, blocks.memory, PieceBytes, Line);
        if (piece == 0) {
            p = {};
            return 0;
        }
        p = {piece, piece + PieceBytes, blocks.memory, index, frame};
        c_sr_pieces.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 block = p.at;
    p.at += need;
    return block;
}

void SlotRingCopy(u32 group, u32 first, u32 upto) {
    if (ImageBase() == 0 || group >= 3 || upto <= first || upto > 8192) {
        return;
    }
    struct Copied {
        u64 buffer, block;
        u32 size;
    };
    static thread_local std::vector<Copied> made; // (its storage is kept)
    made.clear();
    u64 bytes = 0;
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
            const u64 block = SlotBlock(blocks, size);
            if (block == 0) {
                c_sr_alloc_failed.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(memory), size);
            PointConstantBuffer(blocks, buffer, block, size);
            bytes += size;
            made.push_back({buffer, block, size});
        }
        return 0;
    });
    c_sr_slots.fetch_add(made.size(), std::memory_order_relaxed);
    c_sr_bytes.fetch_add(bytes, std::memory_order_relaxed);
    for (const Copied& c : made) {
        DirectWrite(c.buffer, c.block, c.size, Core::Device::Writer::SceneSlot);
    }
    const u64 n = c_sr_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 1023) == 1) {
        Core::DebugServer::Publish("slot_ring", {{"calls", n}, {"slots_copied", c_sr_slots.load()}, {"bytes_copied", c_sr_bytes.load()}, {"skipped", c_sr_skipped.load()},
                                                 {"ring_allocation_failed", c_sr_alloc_failed.load()}, {"pieces", c_sr_pieces.load()}, {"group_resets_seen", c_sr_group_reset.load()}});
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

/// Our BuildBatches (native_scene_draw.cpp) run inside the same slot ring copy as the engine's own function under its hook.
void SlotRingAround(u64 frame, void (*body)(void*), void* ctx) {
    if (!IsHeapPointer(frame) || ImageBase() == 0) {
        body(ctx);
        return;
    }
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

/// The copy of slots `first` to `upto` - 1, on any thread (the portions of the batches made side by side; the slots are given out already)
void SlotRingRange(u64 frame, u32 first, u32 upto) {
    if (upto > first && IsHeapPointer(frame) && ImageBase() != 0) {
        SlotRingCopy(SceneSlotGroup(), first, upto);
    }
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
    return 0;
}

} // namespace Core::NativeDraw
