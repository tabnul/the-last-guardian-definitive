// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's copy, fill, clear and texture update calls, handed to the device layer.

#include <algorithm>
#include "base/log.h"
#include <atomic>
#include <cstring>
#include <string>
#include "arico/binding/render_texture.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/graphics_view.h"
#include "arico/device/contents.h"
#include "arico/device/hook_calls.h"
#include "arico/tracker/native_vkb.h"
#include "arico/diag/native_vkb_work_census.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/draw_entries.h"
#include "arico/device/copy_entries.h"
#include "arico/device/work_counters.h"
#include "arico/device/long_lived_constants.h"
#include "arico/device/map_copies.h"
#include "arico/device/map_entries.h"
#include "arico/device/resource_entries.h"

namespace Core::NativeDraw {

namespace {

/// The value of a counter whose count is known to the processor, written into its buffer's memory. Issue 83 P4: the graphics card owns that buffer, so the value is a 4-byte
/// fill at this point of the frame stream, in the game's order, like the copy from the card's own counter. The game's function writes it while recording, when earlier
/// work on the buffer can still be in flight.
void WriteCounterValue(Device::QueueId queue, u64 memory, u32 value) {
    if (Device::Route(
            Device::Call::FillRange, [&] { return Device::Current().FillRange(queue, {memory, sizeof(u32)}, value); })) {
        Live().counter_value_stream.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (Live().counter_value_not_ours.fetch_add(1, std::memory_order_relaxed) == 0) { // not one of our buffers: the write by the processor is the only way left
        LOG_WARNING(Render_Vulkan, "vkb counter value: the counter buffer at {:#x} is not one of our buffers; the value is written by the processor (counted)", memory);
    }
    Wr<u32>(memory, value);
}

/// (async compute context, counter buffer, unordered access view): hands an append / consume counter back to its
/// buffer. A counter without a slot or with a start value that still waits gets that value; otherwise the card's counter is copied into the buffer.
u64 PS4_SYSV_ABI TagAscCounterReadback(u64 jcc, u64 buffer, u64 view, u64 a3, u64 a4, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (jcc == 0 || !valid(buffer) || !valid(view)) {
        return NothingToDo("an async counter copy", ret);
    }
    const u64 memory = Binding::BufferAddress(Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0])), Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[1])));
    if (memory == 0 || (memory & 3) != 0) {
        return NothingToDo("an async counter copy", ret);
    }
    const u32 slot = Rd<u32>(view, offsetof(Binding::GpuOutputView, counter_slot));
    u32 pending = 0xffffffffu;
    if (slot != 0xffffffffu) {
        if (slot >= 8) {
            return NothingToDo("an async counter copy", ret);
        }
        pending = Rd<u32>(jcc, offsetof(Binding::AsyncContext, output_start_counts) + slot * 4);
    }
    TakePendingMapCopies(); // the counter goes into a buffer the game may just have mapped and filled
    if (slot != 0xffffffffu && pending == 0xffffffffu) [[unlikely]] {
        const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
        (void)Device::Route(
            Device::Call::CopyCounter, [&] { return Device::Hooks::CopyAsyncCounter(Device::QueueId{AsyncQueueOf(jcc)}, jcc, view, memory); }); // the GPU counter stream
        Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, frame_stamp), Rd<u32>(jcc, offsetof(Binding::AsyncContext, frame_stamp)));
        return 1;
    }
    // the counter's value (no GPU counter, or a start value set on the context)
    u32 value = pending;
    if (slot == 0xffffffffu) {
        value = Rd<u32>(view, offsetof(Binding::GpuOutputView, count)) != 0xffffffffu ? Rd<u32>(view, offsetof(Binding::GpuOutputView, count)) : 0;
    }
    WriteCounterValue(Device::QueueId{AsyncQueueOf(jcc)}, memory, value);
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, frame_stamp), Rd<u32>(jcc, offsetof(Binding::AsyncContext, frame_stamp)));
    Live().counter_readback.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// CopyStructureCount(context, buffer, offset, view): the same on the device context.
u64 PS4_SYSV_ABI TagCopyStructureCount(u64 ctx, u64 buffer, u64 offset, u64 view, u64 a4, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (!valid(ctx) || !valid(buffer) || !valid(view)) {
        return NothingToDo("a counter copy", ret);
    }
    const u64 memory = Binding::BufferAddress(Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0])), Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[1])));
    const u32 slot = Rd<u32>(view, offsetof(Binding::GpuOutputView, counter_slot));
    if (memory == 0 || (memory & 3) != 0 || slot >= 8) {
        return NothingToDo("a counter copy", ret);
    }
    TakePendingMapCopies(); // the Map copies still waiting are made first
    if (const u32 start = Rd<u32>(ctx, offsetof(Binding::GraphicsContext, write_view_start_counts) + slot * 4); start != 0xffffffffu) {
        WriteCounterValue(Device::GraphicsQueue, memory, start); // a start value was set on the context: that is the count
    } else {
        (void)Device::Route(
            Device::Call::CopyCounter, [&] { return Device::Hooks::CopyCounter(ctx, view, memory); });
    }
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, frame_stamp), Rd<u32>(ctx, offsetof(Binding::GraphicsContext, frame_stamp))); // the engine's use stamp (frame stamp), as its function does
    return 1;
}

u64 PS4_SYSV_ABI TagAscCopyResource(u64 jcc, u64 destination, u64 source, u64 a3, u64 a4, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (jcc == 0 || !valid(destination) || !valid(source)) {
        return NothingToDo("an async copy", ret);
    }
    const auto texture_base = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64)>(Binding::InGame(Binding::At::TextureMemoryAddress));
    const auto address_of = [&](u64 resource) -> u64 {
        if (Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) == 1) {
            return Binding::BufferAddress(Rd<u32>(resource, offsetof(Binding::GraphicsTexture, buffer_descriptor[0])), Rd<u32>(resource, offsetof(Binding::GraphicsTexture, buffer_descriptor[1])));
        }
        return static_cast<u64>(texture_base(resource + offsetof(Binding::GraphicsTexture, texture_descriptor))) << 8;
    };
    u64 bytes;
    if (Rd<u32>(source, offsetof(Binding::GraphicsTexture, kind)) == 1) {
        const u32 stride = (Rd<u32>(source, offsetof(Binding::GraphicsTexture, buffer_descriptor[1])) >> 16) & 0x3fff;
        bytes = static_cast<u64>(stride != 0 ? stride : 1) * Rd<u32>(source, offsetof(Binding::GraphicsTexture, buffer_descriptor[2]));
    } else {
        bytes = (static_cast<u64>((Rd<u32>(source, offsetof(Binding::GraphicsTexture, texture_descriptor[2])) >> 14) & 0x3fff) + 1) * (((Rd<u32>(source, offsetof(Binding::GraphicsTexture, texture_descriptor[4])) >> 13) & 0x3fff) + 1);
    }
    bytes = (bytes + 3) & ~3ull;
    const u64 to = address_of(destination);
    const u64 from = address_of(source);
    if (bytes == 0) {
        return EmptyCall();
    }
    if (to == 0 || from == 0) {
        return NothingToDo("an async copy", ret);
    }
    // our copy: a buffer's bytes, or a texture's first subresource (what the engine's memory copy of width x height bytes covers)
    TakePendingMapCopies(); // the Map copies still waiting are made first
    const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
    if (Rd<u32>(source, offsetof(Binding::GraphicsTexture, kind)) == 1 && Rd<u32>(destination, offsetof(Binding::GraphicsTexture, kind)) == 1) {
        (void)Device::Route(
            Device::Call::CopyRange, [&] { return Device::Current().CopyRange(Device::QueueId{AsyncQueueOf(jcc)}, to, {from, bytes}); });
    } else {
        (void)Device::Route(
            Device::Call::CopySubresource, [&] { return Device::Hooks::CopySubresource(Device::QueueId{AsyncQueueOf(jcc)}, destination, 0, source, 0); });
    }
    Wr<u32>(destination, offsetof(Binding::GraphicsTexture, frame_stamp), Rd<u32>(jcc, offsetof(Binding::AsyncContext, frame_stamp)));
    Wr<u32>(source, offsetof(Binding::GraphicsTexture, frame_stamp), Rd<u32>(jcc, offsetof(Binding::AsyncContext, frame_stamp)));
    return 1;
}

/// (command buffer, destination, source, bytes): the copy from memory to memory. The copy is ours, in the frame stream.
u64 PS4_SYSV_ABI TagDmaCopy(u64 dcb, u64 destination, u64 source, u64 bytes, u64 a4, u64 a5, u64 ret) {
    const u32 size = static_cast<u32>(bytes);
    TakePendingMapCopies(); // the Map copies still waiting are made first
    Core::Vkb::WorkCensus::Note("dma_copy", ret, size); // D2 census (debug)
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
    if (size != 0 && !Device::Route(
                         Device::Call::CopyRange, [&] { return Device::Current().CopyRange(Device::GraphicsQueue, destination, {source, size}); })) {
        Core::NativeSync::DmaCopy typed;
        typed.kind = Core::NativeSync::DmaCopy::Kind::MemoryToMemory;
        typed.destination = destination;
        typed.source = source;
        typed.bytes = size;
        (void)Device::Route(
            Device::Call::CopyDma, [&] { return Device::Current().CopyDma(Device::GraphicsQueue, typed); });
    }
    return 1;
}

/// The game moves a texture to new memory, or drops its largest mips: (old render texture, compute queue, mip) -> the new render
/// texture, whose memory the engine fills by a raw copy of the old one's (mip -1: the whole texture; else from that mip on into a half-size texture). The engine's function
/// runs; then our new image gets the old image's contents (found by the ids of the two graphics textures).
u64 PS4_SYSV_ABI TextureMove(u64 old_texture, u64 queue, u64 mip, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)ret;
    if (old_texture == 0) {
        return 0; // the original runs
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("TextureMove");
    if (original == 0) {
        return 0;
    }
    const u64 old_js = Rd<u64>(old_texture, offsetof(Binding::GameTexture, texture));
    const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(queue)}; // issue 74: the move runs on that compute context (its own copy calls are hooked too)
    const u64 moved = reinterpret_cast<GuestFunction6>(original)(old_texture, queue, mip, a3, a4, a5);
    if (moved != 0 && old_js != 0 && IsHeapPointer(moved)) {
        const u64 new_js = Rd<u64>(moved, offsetof(Binding::GameTexture, texture));
        const s32 first = static_cast<s32>(mip);
        if (new_js != 0) {
            Core::Device::Hook::MoveTexture(AsyncQueueOf(queue), Rd<u64>(new_js, offsetof(Binding::GraphicsTexture, id)), Rd<u64>(old_js, offsetof(Binding::GraphicsTexture, id)), first < 0 ? 0u : static_cast<u32>(first));
        }
    }
    return moved | (1ull << 63); // the original ran here: its result is the hooked function's value
}

/// CopyResource(context, destination, destination subresource, source, source subresource) for two
/// dimensional textures.
u64 PS4_SYSV_ABI TagCopyResource(u64 ctx, u64 destination, u64 destination_sub, u64 source, u64 source_sub, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (ctx == 0 || !valid(destination) ||
        !valid(source) || destination == source) {
        return NothingToDo("a texture copy", ret);
    }
    TakePendingDynamicMap(); // pointer trace: this thread's in-place Map's writes before a copy that may read them
    // V3c for textures: our copy of the subresource in the frame stream. A buffer's copy goes through the engine's own buffer copy, which has its own hook.
    const u32 kind = Rd<u32>(destination, offsetof(Binding::GraphicsTexture, kind));
    if (kind >= 2 && kind <= 4 && TextureUsage(destination) == 3) { // engine API map, data paths: a copy into a staging texture (a CPU read-back of a texture)
        Core::Vkb::DevLog::Count(Core::Vkb::DevLog::Kind::CopyIntoStagingTexture);
        static std::atomic<u32> logged{0};
        if (Core::Vkb::DevLog::On() && logged.fetch_add(1) < 24) { // a developer dump (Vkb::DevLog)
            LOG_INFO(Core, "api map: CopyResource into a staging texture: caller {:#x} {}x{} format {} mips {} sub {} from texture {}x{} sub {}", Binding::GameAddressOf(ret),
                        Rd<u32>(destination, offsetof(Binding::GraphicsTexture, width)), Rd<u32>(destination, offsetof(Binding::GraphicsTexture, height)), Rd<u32>(destination, offsetof(Binding::GraphicsTexture, more_description[2])), Rd<u32>(destination, offsetof(Binding::GraphicsTexture, more_description[0])), destination_sub,
                        Rd<u32>(source, offsetof(Binding::GraphicsTexture, width)), Rd<u32>(source, offsetof(Binding::GraphicsTexture, height)), source_sub);
        }
    }
    // D4-12: the engine copies nothing when the two textures' formats differ ("Format is not same"): the format word
    // is one place earlier for a 1D texture than for 2D and 3D
    const u64 format_field = kind == 2 ? offsetof(Binding::GraphicsTexture, more_description[1]) : offsetof(Binding::GraphicsTexture, more_description[2]);
    const bool same_format = Rd<u32>(destination, format_field) == Rd<u32>(source, format_field);
    if (kind >= 2 && kind <= 4 && kind == Rd<u32>(source, offsetof(Binding::GraphicsTexture, kind)) && !same_format) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 8) {
            LOG_WARNING(Core, "api map: CopyResource between formats {} and {} (caller {:#x}): no copy, as the engine", Rd<u32>(source, format_field),
                        Rd<u32>(destination, format_field), Binding::GameAddressOf(ret));
        }
    }
    if (kind >= 2 && kind <= 4 && kind == Rd<u32>(source, offsetof(Binding::GraphicsTexture, kind)) && same_format) {
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
        if (Device::Route(
                Device::Call::CopySubresource,
                [&] { return Device::Hooks::CopySubresource(Device::GraphicsQueue, destination, static_cast<u32>(destination_sub), source, static_cast<u32>(source_sub)); }) &&
            TextureUsage(destination) == 3) {
            Core::Device::Hook::PrepareReadback(Rd<u64>(destination, offsetof(Binding::GraphicsTexture, id)), static_cast<u32>(destination_sub)); // The CPU reads it back through Map(READ)
        }
	Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::CopyTexture); // The engine's copy shader does not run
	return 1;
    }
    return kind == 1 ? 0 : NothingToDo("a texture copy", ret); // a buffer: the game's function goes on to its buffer copy
}

/// (context, destination, source): one depth target copied into another. Ours: one copy of the image, and the fields the game's function leaves.
u64 PS4_SYSV_ABI TagExCsDepthCopy(u64 ctx, u64 destination, u64 source, u64 a3, u64 a4, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (ctx == 0 || !valid(destination) ||
        !valid(source) || destination == source) {
        return NothingToDo("a depth copy", ret);
    }
    // V3c: our depth image copied (the console's raw copy of the depth and HTILE memory is not needed: our depth targets are images); the fields the function leaves
    Core::Vkb::WorkCensus::Note("depth_copy", ret); // D2 census (debug)
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
    (void)Device::Route(
        Device::Call::CopyTexture, [&] { return Device::Hooks::CopyTexture(Device::GraphicsQueue, destination, source); });
    Wr<u64>(ctx, offsetof(Binding::GraphicsContext, constant_buffer_versions), 0);
    Wr<u64>(ctx, offsetof(Binding::GraphicsContext, shader_view_versions), 0);
    Wr<u64>(ctx, offsetof(Binding::GraphicsContext, write_view_versions), 0);
    Wr<u32>(ctx, offsetof(Binding::GraphicsContext, mode_bits), 0x8000);
    Wr<u32>(destination, offsetof(Binding::GraphicsTexture, copied_word_a), Rd<u32>(source, offsetof(Binding::GraphicsTexture, copied_word_a)));
    Wr<u32>(destination, offsetof(Binding::GraphicsTexture, clear_depth), Rd<u32>(source, offsetof(Binding::GraphicsTexture, clear_depth)));
    Wr<u8>(destination, offsetof(Binding::GraphicsTexture, clear_stencil), Rd<u8>(source, offsetof(Binding::GraphicsTexture, clear_stencil)));
    Wr<u32>(destination, offsetof(Binding::GraphicsTexture, copied_word_b), Rd<u32>(source, offsetof(Binding::GraphicsTexture, copied_word_b)));
    Wr<u32>(destination, offsetof(Binding::GraphicsTexture, copied_word_c), Rd<u32>(source, offsetof(Binding::GraphicsTexture, copied_word_c)));
    return 1;
}

/// True when the `size` dwords at `source` are all the same (a fill with a pattern of equal dwords is a fill with one value).
bool SourceDwordsEqual(u64 source, u32 size) {
    if (source < 0x200000 || size == 0 || size > 64) {
        return false;
    }
    const u32 first = Rd<u32>(source);
    for (u32 k = 1; k < size; ++k) {
        if (Rd<u32>(source, k * 4) != first) {
            return false;
        }
    }
    return true;
}

/// (context, destination, dwords, source, source dwords): the game library's compute copy with wrap, a shader that
/// writes destination[i] = source[i mod size]. Every call of the game has a source of one dword: a buffer fill.
u64 PS4_SYSV_ABI TagFill(u64 ctx, u64 destination, u64 count_arg, u64 source, u64 size_arg, u64 a5, u64 ret) {
    const u32 count = static_cast<u32>(count_arg);
    const u32 size = static_cast<u32>(size_arg);
    if (count == 0) {
        return EmptyCall();
    }
    if (ctx == 0 || size == 0 || source < 0x200000 || destination == 0 || (destination & 3) != 0) {
        return NothingToDo("a fill", ret);
    }
    TakePendingMapCopies(); // the Map copies still waiting are made first
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work (its fills)
    if (SourceDwordsEqual(source, size)) {
        Core::Vkb::WorkCensus::Note("fill_one_value", ret, static_cast<u64>(count) * 4); // D2 census (debug)
        const u32 value = Rd<u32>(source);
        (void)Device::Route(
            Device::Call::FillRange, [&] { return Device::Current().FillRange(Device::GraphicsQueue, {destination, count * 4ull}, value); });
        return 1;
    }
    // V5c: a pattern of more dwords: written once and doubled (the source is read by the GPU at its place in the stream, as the engine's shader did)
    Core::Vkb::WorkCensus::Note("fill_pattern", ret, static_cast<u64>(count) * 4); // D2 census (debug)
    (void)Device::Route(
        Device::Call::FillPattern, [&] { return Device::Current().FillPattern(Device::GraphicsQueue, {destination, count * 4ull}, {source, size * 4ull}); });
    return 1;
}

} // namespace

/// L3: UpdateSubresource(context, resource, subresource, box, data) of the device context. A constant buffer is rewritten through the frame ring; a texture is tiled and copied into its own
/// memory with no Map and no other announcement, so our image is told here.
u64 PS4_SYSV_ABI TextureUpdateSubresource(u64 context, u64 resource, u64 subresource, u64 box, u64 data, u64 a5, u64 ret) {
    (void)a5;
    if (IsHeapPointer(resource)) [[unlikely]] {
        // V2f: a non-constant buffer is written in its own memory; when it is ours in device memory those bytes are copied in (after the engine's copy, which runs here)
        if (static const u64 original = Core::GuestHooks::OriginalEntry("TextureUpdateSubresource"); original != 0 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) == 1 && (Rd<u32>(resource, offsetof(Binding::GraphicsTexture, more_description[0])) & 0x4) == 0) {
            Core::Vkb::WorkCensus::Note("update_buffer", ret); // D2 census (debug)
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            const u64 memory = Rd<u64>(resource, offsetof(Binding::GraphicsTexture, memory));
            const u32 width = Rd<u32>(resource, offsetof(Binding::GraphicsTexture, width));
            u64 left = 0, right = width;
            if (box != 0) {
                left = Rd<u32>(box, offsetof(Binding::CopyBox, left)), right = std::min<u64>(Rd<u32>(box, offsetof(Binding::CopyBox, right)), width);
            }
            if (memory != 0 && right > left) {
                Core::Device::Hook::WriteBuffer(Rd<u64>(resource, offsetof(Core::Binding::GraphicsTexture, id)), memory + left, right - left);
            }
            return 1ull << 63;
        }
        // a texture, or a constant buffer: the engine's function gives that one a new block of the frame ring, which the draws find through the buffer
        if (static const u64 original = Core::GuestHooks::OriginalEntry("TextureUpdateSubresource"); original != 0) {
            const bool texture = Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) != 1;
            if (texture) {
                Core::Vkb::WorkCensus::Note("update_texture", ret, static_cast<u64>(Rd<u32>(resource, offsetof(Binding::GraphicsTexture, width))) * Rd<u32>(resource, offsetof(Binding::GraphicsTexture, height))); // D2 census (debug): bytes = texels of the top level
            }
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            if (texture) {
                Core::Device::Hook::UpdateTexture(Rd<u64>(resource, offsetof(Binding::GraphicsTexture, id)), static_cast<u32>(subresource)); // V2e / review A3: that subresource of our image gets the contents again
            } else {
                NoteUpdatedConstants(resource);
            }
            return 1ull << 63;
        }
        return 0;
    }
    return 0; // the engine's function runs (its new version is a frame-ring block the draws find through the buffer)
}

/// N2: UpdateSubresource of the compute context, the twin of the function above: a constant buffer gets a new version
/// in the frame ring (or in the context's command buffer) by a plain memcpy that nothing announced (found by the writer probe of the ring mirror shadow, 2026-11-08). The original runs here, then the
/// copy is announced (writer 3).
u64 PS4_SYSV_ABI ComputeUpdateSubresource(u64 context, u64 resource, u64 subresource, u64 box, u64 data, u64 a5, u64 ret) {
    (void)a5, (void)ret;
    if (IsHeapPointer(resource)) [[unlikely]] {
        // V2f: a non-constant buffer is written in its own memory; when it is ours in device memory those bytes are copied in (after the engine's copy, which runs here)
        if (static const u64 original = Core::GuestHooks::OriginalEntry("ComputeUpdateSubresource"); original != 0 && Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) == 1 && (Rd<u32>(resource, offsetof(Binding::GraphicsTexture, more_description[0])) & 0x4) == 0) {
            Core::Vkb::WorkCensus::Note("update_buffer", ret); // D2 census (debug)
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            const u64 memory = Rd<u64>(resource, offsetof(Binding::GraphicsTexture, memory));
            const u32 width = Rd<u32>(resource, offsetof(Binding::GraphicsTexture, width));
            u64 left = 0, right = width;
            if (box != 0) {
                left = Rd<u32>(box, offsetof(Binding::CopyBox, left)), right = std::min<u64>(Rd<u32>(box, offsetof(Binding::CopyBox, right)), width);
            }
            if (memory != 0 && right > left) {
                Core::Device::Hook::WriteBuffer(Rd<u64>(resource, offsetof(Core::Binding::GraphicsTexture, id)), memory + left, right - left);
            }
            return 1ull << 63;
        }
        // a texture, or a constant buffer: the engine's function gives that one a new block of the frame ring, which the draws find through the buffer
        if (static const u64 original = Core::GuestHooks::OriginalEntry("ComputeUpdateSubresource"); original != 0) {
            const bool texture = Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)) != 1;
            if (texture) {
                Core::Vkb::WorkCensus::Note("update_texture", ret, static_cast<u64>(Rd<u32>(resource, offsetof(Binding::GraphicsTexture, width))) * Rd<u32>(resource, offsetof(Binding::GraphicsTexture, height))); // D2 census (debug): bytes = texels of the top level
            }
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            if (texture) {
                Core::Device::Hook::UpdateTexture(Rd<u64>(resource, offsetof(Binding::GraphicsTexture, id)), static_cast<u32>(subresource)); // V2e / review A3: that subresource of our image gets the contents again
            } else {
                NoteUpdatedConstants(resource);
            }
            return 1ull << 63;
        }
        return 0;
    }
    return 0; // the engine's function runs
}

u64 FindCopyHandler(const std::string& name) {
    if (name == "texture_update_subresource") {
        return reinterpret_cast<u64>(&TextureUpdateSubresource);
    }
    if (name == "compute_update_subresource") {
        return reinterpret_cast<u64>(&ComputeUpdateSubresource);
    }
    if (name == "tag_asc_copy_resource") {
        return reinterpret_cast<u64>(&TagAscCopyResource);
    }
    if (name == "tag_asc_counter_readback") {
        return reinterpret_cast<u64>(&TagAscCounterReadback);
    }
    if (name == "tag_copy_structure_count") {
        return reinterpret_cast<u64>(&TagCopyStructureCount);
    }
    if (name == "tag_copy_resource") {
        return reinterpret_cast<u64>(&TagCopyResource);
    }
    if (name == "tag_excs_depth_copy") {
        return reinterpret_cast<u64>(&TagExCsDepthCopy);
    }
    if (name == "tag_fill") {
        return reinterpret_cast<u64>(&TagFill);
    }
    if (name == "texture_move") {
        return reinterpret_cast<u64>(&TextureMove);
    }
    if (name == "tag_dma_copy") {
        return reinterpret_cast<u64>(&TagDmaCopy);
    }
    return 0;
}

} // namespace Core::NativeDraw
