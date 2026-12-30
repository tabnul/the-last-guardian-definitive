// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The game made or deleted a buffer or a texture, or asks for memory for one.

#include <atomic>
#include <cstring>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/game_addresses.h"
#include "arico/device/contents.h"
#include "arico/diag/native_debug_server.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/binding/game_image.h"
#include "arico/binding/loader_places.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/resource_entries.h"

namespace Core::NativeDraw {

/// The D3D11 usage of a texture of the game (3 = staging). A texture keeps the description it was made from, and each kind has the usage word in another place.
/// ~0u for anything else.
u32 TextureUsage(u64 resource) {
    constexpr u64 Kept = offsetof(Binding::GraphicsTexture, width);
    switch (Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind))) {
    case 2:
        return Rd<u32>(resource, Kept + offsetof(Binding::RowTextureDescription, usage));
    case 3:
        return Rd<u32>(resource, Kept + offsetof(Binding::TextureDescription, usage));
    case 4:
        return Rd<u32>(resource, Kept + offsetof(Binding::VolumeTextureDescription, usage));
    default:
        return ~0u;
    }
}

/// The game makes a buffer (device, description, initial data, out): it is complete when the original returns.
u64 PS4_SYSV_ABI ResourceBufferCreated(u64 device, u64 description, u64 initial, u64 out, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("ResourceBufferCreate");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    // level 5: an immutable buffer without initial data, access by the processor, writes by shaders (bit 0x80) or external memory (bit 0x80000) gets an address of our range: the file reads that fill it go to host memory and into its device buffer
    if (Core::A18::NoGuestLevel() >= 5 && description != 0 && initial == 0 && Rd<u32>(description, offsetof(Binding::BufferDescription, usage)) == 1 && Rd<u32>(description, offsetof(Binding::BufferDescription, processor_access)) == 0 &&
        (Rd<u32>(description, offsetof(Binding::BufferDescription, bind_flags)) & 0x80) == 0 && (Rd<u32>(description, offsetof(Binding::BufferDescription, more_flags)) & 0x80000) == 0) {
        Core::A18::SetPhantomBufferNext(true);
        Core::A18::CountReason(10);
    }
    reinterpret_cast<GuestFunction6>(original)(device, description, initial, out, a4, a5);
    Core::A18::SetPhantomBufferNext(false);
    if (out != 0) {
        const u64 created = Guarded([&] { return Rd<u64>(out); });
        if (created != 0 && description != 0) { // census (TLG_A18_CENSUS=1): the buffer's memory filed by its description
            Guarded([&]() -> u64 {
                const u64 key = 0xb000000000ull | u64{Rd<u32>(description, offsetof(Binding::BufferDescription, usage)) & 0xf} << 32 | u64{Rd<u32>(description, offsetof(Binding::BufferDescription, processor_access)) != 0} << 28 | u64{initial != 0} << 24 |
                                u64{Rd<u32>(description, offsetof(Binding::BufferDescription, bind_flags)) & 0xfff} << 12 | (Rd<u32>(description, offsetof(Binding::BufferDescription, more_flags)) & 0xfff);
                Core::A18::CensusRetag(Rd<u64>(created, offsetof(Binding::GraphicsTexture, memory)), key);
                return 0;
            });
        }
        Guarded([&]() -> u64 { NativeDevice::NoteResource(created); return 0; });
    }
    return 1;
}

/// The game makes a texture: its function runs here, and the texture is noted when it returns.
template <u32 Kind>
u64 PS4_SYSV_ABI ResourceTextureInitAnnounced(u64 object, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static constexpr const char* Names[3] = {"ResourceTexture1D", "ResourceTexture2D", "ResourceTexture3D"};
    const u64 original = Core::GuestHooks::OriginalEntry(Names[Kind]);
    if (original == 0) {
        return 0;
    }
    if constexpr (Kind != 1) {
        // the 1D and 3D hooks sit on the creation functions (device, description, initial data, out), not on the object's initialization: the texture is `*out` after the call
        if (Core::A18::NoGuestOn() && Core::A18::FileTexture()) {
            Core::A18::CountReason(6);
            // level 3: a volume texture from a file (one block of memory, never filled with zeros) without initial data, writes by shaders (0x80 / 0x20) or external
            // memory (0x80000 / 0x20000) gets an address of our range; the loader's payload read then fills our volume image as for the 2D ones
            if (Kind == 2 && Core::A18::NoGuestLevel() >= 3 && a2 == 0 && a1 != 0 && (Rd<u32>(a1, offsetof(Binding::VolumeTextureDescription, bind_flags)) & 0xa0) == 0 && (Rd<u32>(a1, offsetof(Binding::VolumeTextureDescription, more_flags)) & 0xa0000) == 0) {
                Core::A18::SetPhantomNext(true);
                Core::A18::CountReason(8);
            }
        }
        const u64 created_result = reinterpret_cast<GuestFunction6>(original)(object, a1, a2, a3, a4, a5);
        Core::A18::SetPhantomNext(false);
        Guarded([&]() -> u64 {
            const u64 texture = a3 != 0 ? Rd<u64>(a3) : 0;
            NativeDevice::NoteTextureCreated(texture);
            return 0;
        });
        return 0x8000000000000000ull | (created_result & 0x7fffffffffffffffull);
    }
    // a file texture that is plain (one layer, one sample, no writes by shaders (bit 0x80), not a cube (bit 0x4) or external memory (bit 0x80000), no initial
    // data a2) gets an address that owns no memory (native_a18_phantom.cpp)
    // level 2: 2D arrays and cubes too (the payload holds every layer in the guest layout, which the payload upload copies as it would from memory)
    if (Core::A18::NoGuestOn() && Core::A18::FileTexture()) {
        Core::A18::CountStage(2);
        if (a1 != 0) {
            const u32 layers = Rd<u32>(a1, offsetof(Binding::TextureDescription, layer_count)), misc = Rd<u32>(a1, offsetof(Binding::TextureDescription, more_flags));
            const bool array = layers != 1, cube = (misc & 0x4) != 0, samples = Rd<u32>(a1, offsetof(Binding::TextureDescription, sample_count)) != 1, uav = (Rd<u32>(a1, offsetof(Binding::TextureDescription, bind_flags)) & 0x80) != 0,
                       external = (misc & 0x80000) != 0, initial = a2 != 0;
            const bool level2 = Core::A18::NoGuestLevel() >= 2;
            for (const auto& [why, reason] : std::initializer_list<std::pair<bool, int>>{{array, 0}, {cube, 1}, {samples, 2}, {uav, 3}, {external, 4}, {initial, 5}}) {
                if (why) {
                    Core::A18::CountReason(reason);
                }
            }
            if (!samples && !uav && !external && !initial && (level2 || (!array && !cube))) {
                Core::A18::SetPhantomNext(true);
                Core::A18::CountStage(3);
                if (array || cube) {
                    Core::A18::CountReason(7);
                }
            }
        }
    }
    // level 4: a render or depth target (bind flags 0x20 / 0x40) the processor never touches (default usage, no access, no initial data, not external memory): its main surface gets an address of our range (our image is the only copy; the GPU makes its contents)
    if (Core::A18::NoGuestLevel() >= 4 && !Core::A18::FileTexture() && a2 == 0 && a1 != 0 &&
        (Rd<u32>(a1, offsetof(Binding::TextureDescription, bind_flags)) & (Core::A18::NoGuestLevel() >= 6 ? (0x20 | 0x40 | 0x80) : (0x20 | 0x40))) != 0 && // level 6: GPU-written (UAV) textures too
        Rd<u32>(a1, offsetof(Binding::TextureDescription, usage)) == 0 && Rd<u32>(a1, offsetof(Binding::TextureDescription, processor_access)) == 0 && (Rd<u32>(a1, offsetof(Binding::TextureDescription, more_flags)) & 0x80000) == 0) {
        Core::A18::SetPhantomTargetNext(true);
        Core::A18::CountReason(9);
    }
    const u64 result = reinterpret_cast<GuestFunction6>(original)(object, a1, a2, a3, a4, a5);
    Core::A18::SetPhantomNext(false);
    Core::A18::SetPhantomTargetNext(false);
    Guarded([&]() -> u64 {
        NativeDevice::NoteTextureCreated(object);
        return 0;
    });
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

/// Runs where the game fills a new flat texture (rax) with zeros: for an address-less texture that is skipped (rbx = 0 as the code before the call sets it).
u64 PS4_SYSV_ABI A18SkipZeroFill(Core::GuestHooks::MidContext* c) {
    if (!Core::A18::IsPhantom(Rd<u64>(c->rax, offsetof(Binding::GraphicsTexture, memory)))) {
        return 0;
    }
    c->rbx = 0;
    Core::A18::CountMemsetSkipped();
    return Binding::InGame(Binding::At::AfterTextureZeroFill);
}

/// Runs after the file read into a new index buffer (r14) whose size was rounded up to 4 bytes, where the game writes a zero word at its end (the size in bytes
/// is in its stack). For an address-less buffer the zero goes into its device buffer; the code continues behind that write (rax / rcx as the game leaves them;
/// nothing after reads them).
u64 PS4_SYSV_ABI A18PadWord(Core::GuestHooks::MidContext* c) {
    const u64 memory = Rd<u64>(c->r14, offsetof(Binding::GraphicsTexture, memory));
    if (!Core::A18::IsPhantom(memory)) {
        return 0;
    }
    const u32 index = (Rd<u32>(c->rbp - Binding::IndexBufferBytesBelowFrame) >> 1) - 1;
    const u16 zero = 0;
    Core::Device::Hook::LoadMemory(memory + 2ull * index, 2, false, reinterpret_cast<const u8*>(&zero));
    c->rax = memory;
    c->rcx = index;
    return Binding::InGame(Binding::At::AfterIndexPadding);
}

/// The game's allocators of graphics memory: 0 = for the graphics card (device, size, alignment, type), 1 = for both sides (device, size, alignment). A block we give out
/// ourselves counts as alive in the device, as one of the game's own would.
template <u32 Which>
u64 PS4_SYSV_ABI GpuAlloc(u64 device, u64 size, u64 alignment, u64 type, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry(Which == 0 ? "AllocGarlicMemory" : "AllocOnionMemory");
    constexpr u64 LiveBlocks = Which == 0 ? offsetof(Binding::GraphicsDevice, live_card_blocks) : offsetof(Binding::GraphicsDevice, live_shared_blocks);
    const u64 caller = Binding::GameAddressOf(ret);
    if (original == 0) {
        return 0;
    }
    if constexpr (Which == 0) {
        // the texture's memory is an address of our range, nothing allocated
        // level 5: an immutable buffer without initial data: memory of our own arena (host memory we own), not the PS4 block
        if (Core::A18::NoGuestOn() && Core::A18::TakePhantomBuffer(caller)) {
            if (const u64 own = Core::A18::ArenaAlloc(size & 0xffffffffull, alignment & 0xffffffffull); own != 0) {
                std::atomic_ref<u64>(*reinterpret_cast<u64*>(device + LiveBlocks)).fetch_add(1);
                return (1ull << 63) | own;
            }
        }
        if (Core::A18::NoGuestOn() && (Core::A18::TakePhantomNext() || Core::A18::TakePhantomTarget(caller))) {
            Core::A18::CountStage(4);
            if (const u64 phantom = Core::A18::PhantomAlloc(size & 0xffffffffull, alignment & 0xffffffffull); phantom != 0) {
                std::atomic_ref<u64>(*reinterpret_cast<u64*>(device + LiveBlocks)).fetch_add(1);
                return (1ull << 63) | phantom;
            }
        }
    }
    // level 6: every other texture / buffer allocation (garlic or onion) takes memory of our arena: out of the PS4 block, CPU and GPU see it as before
    // level 7: every engine GPU allocation (the device ring, context heaps, queries, shader code too): the PS4 GPU heaps are no longer used
    if ((Core::A18::NoGuestLevel() >= 6 && Core::A18::ArenaSite(caller)) || (Core::A18::NoGuestLevel() >= 7 && Core::A18::Level7Site(caller))) {
        if (const u64 own = Core::A18::ArenaAlloc(size & 0xffffffffull, alignment & 0xffffffffull); own != 0) {
            Core::A18::CountArenaSite(Which);
            std::atomic_ref<u64>(*reinterpret_cast<u64*>(device + LiveBlocks)).fetch_add(1);
            return (1ull << 63) | own;
        }
    }
    const u64 result = reinterpret_cast<GuestFunction6>(original)(device, size, alignment, type, a4, a5);
    Core::A18::CensusAlloc(Which, caller, result, size & 0xffffffffull, type); // census (TLG_A18_CENSUS=1)
    return (1ull << 63) | result; // skip the guest function (it ran), return its result
}

u64 FindResourceHandler(const std::string& name) {
    if (name == "alloc_garlic_memory") {
        return reinterpret_cast<u64>(&GpuAlloc<0>);
    }
    if (name == "alloc_onion_memory") {
        return reinterpret_cast<u64>(&GpuAlloc<1>);
    }
    if (name == "resource_buffer_created") {
        return reinterpret_cast<u64>(&ResourceBufferCreated);
    }
    if (name == "resource_texture_init_1d") {
        return reinterpret_cast<u64>(&ResourceTextureInitAnnounced<0>);
    }
    if (name == "resource_texture_init_2d") {
        return reinterpret_cast<u64>(&ResourceTextureInitAnnounced<1>);
    }
    if (name == "a18_skip_zero_fill") {
        return reinterpret_cast<u64>(&A18SkipZeroFill);
    }
    if (name == "a18_pad_word") {
        return reinterpret_cast<u64>(&A18PadWord);
    }
    if (name == "resource_texture_init_3d") {
        return reinterpret_cast<u64>(&ResourceTextureInitAnnounced<2>);
    }
    return 0;
}

} // namespace Core::NativeDraw
