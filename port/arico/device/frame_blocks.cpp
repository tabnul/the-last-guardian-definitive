// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/frame_blocks.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <mutex>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/hook_calls.h"

namespace Core::NativeDraw {

namespace {

/// The frame allocator bumps its offset with plain reads and writes; the engine itself only calls it from the render thread. Our copies of the lights, the scene slots and
/// the skinning matrices take blocks from it on the threads that write those, so every call (the engine's own, through the hook below, and ours) takes this lock.
std::mutex g_frame_alloc_mutex;

/// Where the game had the frame ring before it moved to our memory (0: it has not moved)
std::atomic<u64> old_ring_address{0}, old_ring_bytes{0};

bool OldRing(u64& address, u64& bytes) {
    address = old_ring_address.load(std::memory_order_acquire);
    bytes = old_ring_bytes.load(std::memory_order_relaxed);
    return address != 0 && bytes != 0;
}

} // namespace

void KeepOldRing(u64 address, u64 bytes) {
    old_ring_bytes.store(bytes, std::memory_order_relaxed);
    old_ring_address.store(address, std::memory_order_release);
}

FrameBlocks OpenFrameBlocks() {
    if (ImageBase() == 0) {
        return {};
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("AllocFrameGarlic");
    const u64 device = Binding::GameVariable<u64>(Binding::At::GraphicsLibraryDevice);
    return {.device = device,
            .memory = device != 0 ? Rd<u64>(device, offsetof(Binding::GraphicsDevice, frame_memory)) : 0,
            .allocate = original != 0 ? original : Binding::InGame(Binding::At::AllocateFrameMemory)};
}

void PointDescriptor(u64 object, u64 first_word, u64 address) {
    const u64 second_word = first_word + sizeof(u32);
    Wr<u32>(object, first_word, static_cast<u32>(address));
    Wr<u32>(object, second_word, (Rd<u32>(object, second_word) & ~0xfffu) | (static_cast<u32>(address >> 32) & 0xfffu));
}

void NewBufferVersion(const FrameBlocks& blocks, u64 buffer) {
    const s64 version = reinterpret_cast<std::atomic<s64>*>(blocks.device + offsetof(Binding::GraphicsDevice, constant_buffer_version))->fetch_add(1);
    Wr<s64>(buffer, offsetof(Binding::GraphicsTexture, version), version);
}

void PointConstantBuffer(const FrameBlocks& blocks, u64 buffer, u64 block, u32 size) {
    // rows of 16 bytes, read as four floats
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0]), static_cast<u32>(block));
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[1]), (static_cast<u32>(block >> 32) & 0xfffu) | 0x100000u);
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[2]), (size + 0xfu) >> 4);
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[3]), 0x20077facu);
    NewBufferVersion(blocks, buffer);
}

u64 LockedFrameAlloc(u64 original, u64 allocator, u64 size, u64 alignment, bool host_memory) {
    u64 block;
    {
        std::scoped_lock lock{g_frame_alloc_mutex};
        u64 host_base = 0, host_size = 0;
        if (host_memory && OldRing(host_base, host_size)) {
            // the slot ring's blocks come from the ring's old window in host memory (the engine's own blocks, and the skin, light and recording redirects', are
            // in device memory now); a bump allocator as the engine's (its size rounding included), wrapping at the end: a lap is hundreds of frames for these
            static u64 host_offset = 0; // (under g_frame_alloc_mutex)
            const u64 align = std::max<u64>(alignment & 0xffffffffull, 1);
            const u64 need = ((size & 0xffffffffull) + 0x43f) & ~0x3full;
            u64 at = (host_base + host_offset + align - 1) & ~(align - 1);
            if (at + need > host_base + host_size) {
                at = (host_base + align - 1) & ~(align - 1);
            }
            host_offset = at + need - host_base;
            block = at;
        } else {
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(original)(allocator, size, alignment);
        }
    }
    return block;
}

/// The game stored straight into a buffer's memory, without a device call: the device layer is told.
void DirectWrite(u64 buffer, u64 memory, u64 bytes, Core::Device::Writer writer) {
    (void)Core::Device::Route(Core::Device::Call::WriteBuffer, [&] { return Core::Device::Hooks::WriteBuffer(buffer, memory, bytes, writer); });
}

} // namespace Core::NativeDraw
