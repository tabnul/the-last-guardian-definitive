// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/frame_blocks.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <mutex>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/frame_ring.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/hook_calls.h"
#include "arico/diag/ring_age.h"

namespace Core::NativeDraw {

namespace {

/// The frame allocator bumps its offset with plain reads and writes; the engine itself only calls it from the render thread. Our copies of the lights, the scene slots and
/// the skinning matrices take blocks from it on the threads that write those, so every call (the engine's own, through the hook below, and ours) takes this lock.
std::mutex g_frame_alloc_mutex;

std::atomic<u64> steady_base{0}, steady_bytes{0};

} // namespace

void KeepSteadyConstants(u64 base, u64 bytes) {
    steady_bytes.store(bytes, std::memory_order_relaxed);
    steady_base.store(base, std::memory_order_release);
}
bool SteadyConstants(u64& base, u64& bytes) {
    base = steady_base.load(std::memory_order_acquire);
    bytes = steady_bytes.load(std::memory_order_relaxed);
    return base != 0;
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

void DescribeConstantBuffer(u64 buffer, u64 block, u32 size) {
    // rows of 16 bytes, read as four floats
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0]), static_cast<u32>(block));
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[1]), (static_cast<u32>(block >> 32) & 0xfffu) | 0x100000u);
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[2]), (size + 0xfu) >> 4);
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[3]), 0x20077facu);
}
void PointConstantBuffer(const FrameBlocks& blocks, u64 buffer, u64 block, u32 size) {
    DescribeConstantBuffer(buffer, block, size);
    NewBufferVersion(blocks, buffer);
}

u64 LockedFrameAlloc(u64 original, u64 allocator, u64 size, u64 alignment) {
    std::scoped_lock lock{g_frame_alloc_mutex};
    const u64 block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(original)(allocator, size, alignment);
    if (RingAge::on.load(std::memory_order_relaxed)) [[unlikely]] {
        RingAge::GivenOut(block, size, Rd<u32>(allocator, offsetof(Binding::FrameRing, frame_index)));
    }
    return block;
}

/// The game stored straight into a buffer's memory, without a device call: the device layer is told.
void DirectWrite(u64 buffer, u64 memory, u64 bytes, Core::Device::Writer writer) {
    (void)Core::Device::Route(Core::Device::Call::WriteBuffer, [&] { return Core::Device::Hooks::WriteBuffer(buffer, memory, bytes, writer); });
}

} // namespace Core::NativeDraw
