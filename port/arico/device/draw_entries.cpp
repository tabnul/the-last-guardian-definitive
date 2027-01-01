// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's draw and dispatch calls end here: each hook handler reads what the call was given and hands it to the device layer.

#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <tuple>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include "arico/binding/graphics_view.h"
#include "arico/binding/shader_binary.h"
#include "arico/binding/site_stacks.h"
#include "arico/binding/graphics_context.h"
#include "arico/device/contents.h"
#include "base/log.h"
#include "arico/diag/native_debug_server.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/draw_hooks.h"
#include "arico/device/fetch_maker.h"
#include "arico/device/hook_calls.h"
#include "arico/frame/native_pass_loops.h"
#include "arico/frame/native_site_gen.h"
#include "arico/tracker/native_vkb.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/device/driver_work.h"
#include "arico/vk/native_vkb_graphics.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/diag/native_vkb_work_census.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/device/draw_entries.h"
#include "arico/device/draw_side_effects.h"
#include "arico/device/map_copies.h"
#include "arico/device/map_entries.h"
#include "arico/device/work_counters.h"

namespace Core::NativeDraw {

thread_local bool generator_issuing = false;

namespace Vkb {

Core::Trims::Tally async_dispatches{0};
Core::Trims::Tally instance_resets{0}; ///< draws whose instance count the engine's entry write set back to 1
void Publish() {
    // At most once a second (every 4,096th call was about 70 times a second, each building this whole report on the render thread)
    thread_local u64 calls = 0; // per thread: one shared counter bounced between the render and the async threads
    static std::atomic<u64> last_ns{0};
    if ((calls++ & 4095) != 0) {
        return;
    }
    const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now_ns - last_ns.load(std::memory_order_relaxed) < 1'000'000'000ull) {
        return;
    }
    last_ns.store(now_ns, std::memory_order_relaxed);
    PublishNow();
}
void PublishNow() {
    {
        const Device::DriverWork::Counts driver_work = Device::DriverWork::Total();
        Core::DebugServer::Publish("vkb", {{"draws", draws.load()}, {"inline_draws", inline_draws.load()}, {"draws_instance_count_set_to_1", instance_resets.load()}, {"dispatches", dispatches.load()},
                                           {"indirect_dispatches", indirect_dispatches.load()}, {"async_dispatches", async_dispatches.load()},
                                           {"dynamic_maps_taken_at_work", MapsTakenAtWork()}, {"fetch_objects_made", Device::FetchObjectsMade()},
                                           {"driver_work", {{"calls", driver_work.calls}, {"made_by_our_own_copy", driver_work.done_by_us}, {"not_drawn", driver_work.lost}}},
                                           {"compute", Core::Vkb::Compute::Report()}, {"graphics", Core::Vkb::Graphics::Report()},
                                           {"work_census", Core::Vkb::WorkCensus::Report()}, {"engine_calls_skipped", Core::Vkb::EngineCallsSkipped()},
                                           {"dev_log", Core::Vkb::DevLog::Report()}});
    }
    Core::DebugServer::Publish("vkb_objects", Core::Vkb::ObjectsReport());
}
u64 TakeDraw(u64 ctx, u64 a1, u64 a2, u64 a3, u32 kind, bool inline_draw) {
    if (auto& state = ContextStateOf(ctx); state.target_pointers != TargetPointers(ctx)) {
        state.target_pointers = TargetPointers(ctx);
        ApplyTargetSideEffects(ctx);
    }
    Publish();
    if (inline_draw) {
        inline_draws.fetch_add(1, std::memory_order_relaxed);
        TakePendingDynamicMap(); // pointer trace: as for every draw
	// The decal loop's inlined auto draw was taken over and never drawn. It is drawn now, like any auto draw (its instance count is the loop's,
	// already in the context).
	draws.fetch_add(1, std::memory_order_relaxed);
	const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
	(void)Device::Route(Device::Call::Draw, [&] { return Device::Hooks::Draw(ctx, ResolveDevice().device, kind, a1, a2, a3); });
        PrepareDrawSideEffects(ctx);
        Wr<u32>(ctx, offsetof(Binding::GraphicsContext, draws), Rd<u32>(ctx, offsetof(Binding::GraphicsContext, draws)) + 1);
        Wr<u32>(ctx, offsetof(Binding::GraphicsContext, drawn_vertices), Rd<u32>(ctx, offsetof(Binding::GraphicsContext, drawn_vertices)) + Rd<u32>(ctx, offsetof(Binding::GraphicsContext, instance_count)) * static_cast<u32>(a1));
        return 0x8000000000000000ull; // PrepareDraw returns false: the caller does not draw
    }
    Device::EnsureFetchObject(ctx);
    // the hooked draw functions set the instance count to 1 at their entry, before they draw; the hook sits at that
    // entry, so the write comes first here. Without it a draw took the count the decal loop's inlined draw left (11 to 43: one 4K full-screen pass drawn that many times).
    if (kind != 2 && Rd<u32>(ctx, offsetof(Binding::GraphicsContext, instance_count)) != 1) {
        Wr<u32>(ctx, offsetof(Binding::GraphicsContext, instance_count), 1);
        instance_resets.fetch_add(1, std::memory_order_relaxed);
    }
    draws.fetch_add(1, std::memory_order_relaxed);
    TakePendingDynamicMap(); // pointer trace: this thread's in-place Map's writes before the draw that may read them
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
    (void)Device::Route(Device::Call::Draw, [&] { return Device::Hooks::Draw(ctx, ResolveDevice().device, kind, a1, a2, a3); }); // V4: our pipeline for the bound shaders and state
    ExecSideEffects(ctx, kind, a1, a2, a3);
    return 1;
}
/// P1 (parallel passes, TLG_VKB_PAR_ZPASS): an indexed draw of a pass made on another thread from a private copy of the device context (`ctx`). What TakeDraw does for an
/// indexed draw, without what belongs to the engine's thread: the target side effects (the engine's thread made them when it handed the pass over), the per-context state
/// table, the census.
Core::Trims::Tally worker_draws{0};
void TakeDrawWorker(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    Device::EnsureFetchObject(ctx);
    if (kind != 2 && Rd<u32>(ctx, offsetof(Binding::GraphicsContext, instance_count)) != 1) {
        Wr<u32>(ctx, offsetof(Binding::GraphicsContext, instance_count), 1);
    }
    draws.fetch_add(1, std::memory_order_relaxed);
    worker_draws.fetch_add(1, std::memory_order_relaxed);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // a pass of the device context, made on another thread
    (void)Device::Route(Device::Call::Draw, [&] { return Device::Hooks::Draw(ctx, ResolveDevice().device, kind, a1, a2, a3); });
    ExecSideEffects(ctx, kind, a1, a2, a3);
}
void NoteTargetsHandedOver(u64 ctx) {
    ApplyTargetSideEffects(ctx);
    TakePendingDynamicMap(); // P2: this thread's in-place Map is taken before the pass it may feed (as its first draw here would take it)
}
/// A dispatch of the device context (direct, fenced: the fence is an in-stream scratch label, see TagDispatchFenced; or indirect).
u64 TakeDispatch(u64 ctx, u64 x, u64 y, u64 z, bool indirect, u64 args_address = 0) {
    (indirect ? indirect_dispatches : dispatches).fetch_add(1, std::memory_order_relaxed);
    Publish();
    TakePendingDynamicMap(); // pointer trace: this thread's in-place Map's writes before the dispatch that may read them
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
    (void)Device::Route(
        Device::Call::Dispatch, [&] { return Device::Hooks::Dispatch(ctx, static_cast<u32>(x), static_cast<u32>(y), static_cast<u32>(z), args_address); }); // V3: our pipeline, bound and recorded
    if (Rd<u64>(ctx, offsetof(Binding::GraphicsContext, compute_shader)) != 0) {
        ComputeSideEffects(ctx);
    }
    Wr<u32>(ctx, offsetof(Binding::GraphicsContext, dispatches), Rd<u32>(ctx, offsetof(Binding::GraphicsContext, dispatches)) + 1);
    if (!indirect) {
        Wr<u32>(ctx, offsetof(Binding::GraphicsContext, dispatched_groups), Rd<u32>(ctx, offsetof(Binding::GraphicsContext, dispatched_groups)) + static_cast<u32>(x) * static_cast<u32>(y) * static_cast<u32>(z));
    }
    return 1;
}

} // namespace Vkb

namespace {

/// A draw of the device context, from its hook (`kind` 0 indexed, 1 auto, 2 indirect): the draw path draws it.
u64 Tag(u64 ctx, u64 a1, u64 a2, u64 a3, u64 ret, u32 kind, bool inline_draw = false) {
    if (ctx == 0) {
	return NothingToDo("a draw", ret);
    }
    Core::Vkb::WorkCensus::Note(inline_draw ? "draw_inline" : kind == 0 ? "draw_indexed" : kind == 1 ? "draw_auto" : "draw_indirect", ret); // D2 census (debug)
    return Vkb::TakeDraw(ctx, a1, a2, a3, kind, inline_draw);
}

u64 PS4_SYSV_ABI TagIndexed(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (NativePassLoops::engine_recording) { // A5b verify: the engine's draw
        if (NativePassLoops::EngineDraw(ctx, 0, a1 & 0xffffffffu, a2 & 0xffffffffu, a3 & 0xffffffffu)) {
            return 1ull << 63;
        }
    }
    return Tag(ctx, a1, a2, a3, ret, 0);
}

/// A dispatch wrapper (x, y, z thread groups).
u64 TagCompute(u64 ctx, u64 x, u64 y, u64 z, u64 ret) {
    if (ctx == 0) {
        return NothingToDo("a dispatch", ret);
    }
    if (static_cast<u32>(x) == 0) {
        return EmptyCall(); // the game rounds a count of 0 items up to 0 groups
    }
    Core::Vkb::WorkCensus::Note("dispatch", ret); // D2 census (debug)
    return Vkb::TakeDispatch(ctx, x, y, z, false);
}

/// A dispatch (context, argument buffer, offset) whose group counts are read from the argument buffer when it runs.
u64 PS4_SYSV_ABI TagDispatchIndirect(u64 ctx, u64 buffer, u64 offset, u64 a3, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (ctx == 0 || !valid(buffer) ||
        Rd<u64>(ctx, offsetof(Binding::GraphicsContext, compute_shader)) == 0) {
        return NothingToDo("an indirect dispatch", ret);
    }
    const u64 args = Rd<u64>(buffer, offsetof(Binding::GraphicsTexture, memory)) & 0xfffffffff8ull;
    return Vkb::TakeDispatch(ctx, 0, 0, 0, true, args != 0 ? args + offset : 0);
}

} // namespace

/// Issue 74: the game queue of an async compute context: its own queue number; UnknownQueue when it cannot be read
u32 AsyncQueueOf(u64 jcc) {
    if (!IsHeapPointer(jcc) || !IsHeapPointer(jcc + offsetof(Binding::AsyncContext, queue))) {
        return Core::Vkb::UnknownQueue;
    }
    const u32 queue = Rd<u32>(jcc, offsetof(Binding::AsyncContext, queue));
    return queue >= 1 && queue <= 64 ? queue : Core::Vkb::UnknownQueue;
}

/// ProbeFaceCopy just copied this thread's probe face as an image; the engine's copy of the same face that follows has nothing left to do.
thread_local bool t_probe_face_copied = false;

namespace {
/// The game's buffer copy (writer, destination, source, bytes), done by ours.
u64 TagCsCopy(u64 writer, u64 destination, u64 source, u64 bytes, u64 ret) {
    if (writer == 0) {
        return NothingToDo("a buffer copy", ret);
    }
    Core::Vkb::WorkCensus::Note("cs_copy", ret, bytes); // D2 census (debug)
    if (KeepMapCopy(destination, source, bytes, ret)) { // (first: a second Map does not end the filling of the first one's block)
        return 1;
    }
    TakePendingDynamicMap(); // before a buffer copy that may read this thread's mapped buffer
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
    (void)Device::Route(
        Device::Call::CopyRange,
        [&] { return std::exchange(t_probe_face_copied, false) ? Device::Result::Nothing : Device::Current().CopyRange(Device::GraphicsQueue, destination, {source, bytes}); }); // V3c for buffers: our copy in the frame stream (the engine's copy shader and its packets are skipped)
    return 1;
}

u64 PS4_SYSV_ABI TagAscCsCopy(u64 jcc, u64 destination, u64 source, u64 bytes_arg, u64 a4, u64 a5, u64 ret) {
    const u64 bytes = bytes_arg & 0xffffffff;
    if (jcc == 0 || Rd<u8>(jcc, offsetof(Binding::AsyncContext, active)) == 0 || bytes == 0 ||
        bytes > (1ull << 30) || destination == 0 || source == 0) {
        return NothingToDo("an async buffer copy", ret);
    }
    TakePendingMapCopies(); // the Map copies still waiting are made first
    Core::Vkb::WorkCensus::Note("async_cs_copy", ret, bytes); // D2 census (debug)
    const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
    // the game's move of a buffer to another place: its holder points at the new buffer as soon as this returns
    if (ret == Binding::InGame(Binding::At::AfterBufferMoveCopy) && Core::Device::Hook::MoveRange(destination, source, bytes)) {
        return 1;
    }
    (void)Device::Route(
        Device::Call::CopyRange, [&] { return Device::Current().CopyRange(Device::QueueId{AsyncQueueOf(jcc)}, destination, {source, bytes}); }); // our copy in the frame stream
    return 1;
}
/// Probe cubes into the cube array: a hook just before the game's copy of one mip of one face. A stack slot of the caller points at the cube array's descriptor, r15 at the
/// descriptor in the probe's view, r14 = the mip, r12 = the face, r13 + r12 = the layer of the cube array.
u64 PS4_SYSV_ABI ProbeFaceCopy(Core::GuestHooks::MidContext* c) {
    if (c->r15 < offsetof(Binding::ShaderView, descriptor) || c->rbp < Binding::ProbeCopyArraySlot) {
        return 0;
    }
    const u64 dst_tsharp = Rd<u64>(c->rbp - Binding::ProbeCopyArraySlot);
    const u64 view = c->r15 - offsetof(Binding::ShaderView, descriptor);
    if (!IsHeapPointer(dst_tsharp) || !IsHeapPointer(view)) {
        return 0;
    }
    const u64 dst_texture = dst_tsharp - offsetof(Binding::GraphicsTexture, texture_descriptor);
    const u64 src_texture = Rd<u64>(view, offsetof(Binding::GraphicsView, texture));
    if (src_texture == 0) {
        return 0;
    }
    const u32 face = static_cast<u32>(c->r12), mip = static_cast<u32>(c->r14), layer = static_cast<u32>(c->r13 + c->r12);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the copy that follows is the device context's
    t_probe_face_copied = Device::Route(
        Device::Call::CopyTextureLayer, [&] { return Device::Hooks::CopyTextureLayer(Device::GraphicsQueue, dst_texture, layer, src_texture, face, mip); });
    return 0; // the engine's copy runs (its guest memory stays the same as our image)
}

u64 PS4_SYSV_ABI TagCsCopyHandler(u64 writer, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return TagCsCopy(writer, a1, a2, a3 & 0xffffffff, ret);
}

/// What a dispatch of the async context leaves in the game's own objects: last-use stamps, the two fields of a buffer view the engine rewrites, the append /
/// consume counter range and the constant buffer cache.
void AscSideEffects(u64 jcc, u64 x, u64 y, u64 z) {
    const u64 cs_obj = Rd<u64>(jcc, offsetof(Binding::AsyncContext, compute_shader));
    const u64 offs = cs_obj + Binding::AsyncShaderPlacesStart;
    const u32 stamp = Rd<u32>(jcc, offsetof(Binding::AsyncContext, frame_stamp));
    Wr<u32>(cs_obj, offsetof(Binding::GraphicsShader, frame_stamp), stamp);
    for (u32 mask = Rd<u32>(cs_obj, offsetof(Binding::GraphicsShader, constant_buffers_used)), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            const u64 buffer = Rd<u64>(jcc, offsetof(Binding::AsyncContext, constant_buffers) + index * 8);
            Wr<u64>(jcc, offsetof(Binding::AsyncContext, constant_buffer_versions) + index * 8, Rd<u64>(buffer, offsetof(Binding::GraphicsTexture, version)));
            Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, frame_stamp), stamp);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, offsetof(Binding::GraphicsShader, views_used)), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, offsetof(Binding::AsyncContext, compute_inputs) + index * 8);
            if (const u32 kind = Rd<u32>(view, offsetof(Binding::GraphicsView, dimension)); kind == 0xb || kind == 1) {
                Wr<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor[3]), (Rd<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor[3])) & 0xc7ffffffu) | 0x18000000u);
                Wr<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor[1]), (Rd<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor[1])) & 0xffff0fffu) | 0xb000u);
            }
            Wr<u32>(view, offsetof(Binding::GraphicsView, frame_stamp), stamp);
            Wr<u32>(Rd<u64>(view, offsetof(Binding::GraphicsView, texture)), offsetof(Binding::GraphicsTexture, frame_stamp), stamp);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, offsetof(Binding::GraphicsShader, write_views_used)), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, offsetof(Binding::AsyncContext, compute_outputs) + index * 8);
            if (Rd<u32>(view, offsetof(Binding::GraphicsView, dimension)) == 1 && (Rd<u8>(view, offsetof(Binding::GraphicsView, more_format[4])) & 2) != 0) {
                Wr<u32>(jcc, offsetof(Binding::AsyncContext, output_start_counts) + index * 4, 0xffffffffu);
                Wr<u32>(view, offsetof(Binding::GpuOutputView, counter_slot), index);
                if (Rd<u8>(offs, offsetof(Binding::AsyncShaderPlaces, counter_range_register)) != 0xff) {
                    Wr<u32>(jcc, offsetof(Binding::AsyncContext, counter_range), Rd<u32>(jcc, offsetof(Binding::AsyncContext, counter_base)) << 16 | 0x10);
                }
            }
            Wr<u32>(Rd<u64>(view, offsetof(Binding::GraphicsView, texture)), offsetof(Binding::GraphicsTexture, frame_stamp), stamp);
        }
    }
    Wr<u32>(jcc, offsetof(Binding::AsyncContext, dispatches), Rd<u32>(jcc, offsetof(Binding::AsyncContext, dispatches)) + 1);
    Wr<u32>(jcc, offsetof(Binding::AsyncContext, dispatched_groups), Rd<u32>(jcc, offsetof(Binding::AsyncContext, dispatched_groups)) + static_cast<u32>(x) * static_cast<u32>(y) * static_cast<u32>(z));
}

/// Dispatch of the async compute context.
u64 TagAsc(u64 jcc, u64 x, u64 y, u64 z, u64 ret) {
    if (jcc == 0) {
        return NothingToDo("an async dispatch", ret);
    }
    if (x == 0 || y == 0 || z == 0) {
        return EmptyCall();
    }
    Core::Vkb::WorkCensus::Note("dispatch_async", ret); // D2 census (debug)
    Vkb::async_dispatches.fetch_add(1, std::memory_order_relaxed);
    Vkb::Publish();
    if (Rd<u8>(jcc, offsetof(Binding::AsyncContext, active)) != 0) {
        TakePendingMapCopies(); // the Map copies still waiting are made first
        const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
        (void)Device::Route(
            Device::Call::Dispatch,
            [&] { return Device::Hooks::DispatchAsync({AsyncQueueOf(jcc)}, jcc, static_cast<u32>(x), static_cast<u32>(y), static_cast<u32>(z)); }); // V3a part 2: before the side effects (they clear the counter inits)
    }
    AscSideEffects(jcc, x, y, z);
    return 1;
}

/// (context, mode): the draw context's mode switch between graphics (0) and compute (0x8000) work. The game's
/// function waits for the work before it and sets the fields below. Our work runs in order, so only the fields are set. The other modes (dispatch draw, tessellation and geometry stage sets) are never used by
/// the game; one would be told in the log.
u64 PS4_SYSV_ABI TagModeSwitch(u64 ctx, u64 mode, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0) {
        return NothingToDo("a mode switch", ret);
    }
    const u32 current = Rd<u32>(ctx, offsetof(Binding::GraphicsContext, mode_bits));
    const u32 wanted = static_cast<u32>(mode);
    if (current == wanted) {
        return 1; // the game's function returns at once
    }
    if ((current != 0 && current != 0x8000) || (wanted != 0 && wanted != 0x8000)) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan, "mode switch from {:#x} to {:#x} at {:#x}: a mode the game is not known to use", current, wanted, Binding::GameAddressOf(ret));
        }
    }
    if (Rd<u8>(ctx, offsetof(Binding::GraphicsContext, cleared_byte)) != 0 || Rd<u32>(ctx, offsetof(Binding::GraphicsContext, mode_parity)) != Rd<u32>(ctx, offsetof(Binding::GraphicsContext, frame_parity))) {
        Wr<u32>(ctx, offsetof(Binding::GraphicsContext, mode_parity), Rd<u32>(ctx, offsetof(Binding::GraphicsContext, frame_parity)));
        Wr<u8>(ctx, offsetof(Binding::GraphicsContext, cleared_byte), 0);
    }
    Wr<u32>(ctx, offsetof(Binding::GraphicsContext, mode_bits_again), wanted);
    Wr<u8>(ctx, offsetof(Binding::GraphicsContext, set_byte), 1);
    Wr<u32>(ctx, offsetof(Binding::GraphicsContext, mode_bits), wanted);
    Live().mode_switch_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// (async compute context): a barrier inside the queue. Our work of a queue runs in order, so it is not needed.
u64 PS4_SYSV_ABI TagAscBarrier(u64 jcc, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (jcc == 0) {
        return NothingToDo("an async barrier", ret);
    }
    Live().asc_barrier_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
/// The decompression of a target; nothing of ours keeps one compressed
u64 PS4_SYSV_ABI MeasureTargetEliminate(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0) {
	return NothingToDo("a target decompression", ret);
    }
    Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::TargetEliminate);
    return 1;
}

/// The game library's depth / stencil clear quad (command buffer, depth target); our clear is made at the engine's clear call
u64 PS4_SYSV_ABI MeasureClearQuad(u64 dcb, u64 target, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (dcb == 0) {
        return NothingToDo("a clear quad", ret);
    }
    Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::ClearQuad);
    return 1;
}

/// (command buffer, depth target, value): the clear of a depth target's HTILE surface, memory nothing of ours reads
u64 PS4_SYSV_ABI MeasureHtileClear(u64 dcb, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (dcb == 0) {
        return NothingToDo("a clear of depth tiles", ret);
    }
    Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::HtileClear);
    return 1;
}
u64 PS4_SYSV_ABI TagAscDispatch(u64 jcc, u64 x, u64 y, u64 z, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    return TagAsc(jcc, x & 0xffffffff, y & 0xffffffff, z & 0xffffffff, ret);
}
u64 PS4_SYSV_ABI TagDispatch(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    return TagCompute(ctx, a1, a2, a3, ret);
}
/// The fenced dispatch wrapper adds a scratch label that the dispatch writes at its end and a wait on it, which only orders the dispatch against later
/// commands: our own barriers do that.
u64 PS4_SYSV_ABI TagDispatchFenced(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    return TagCompute(ctx, a1, a2, a3, ret);
}
u64 PS4_SYSV_ABI TagIndirect(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return Tag(ctx, a1, a2, a3, ret, 2);
}
/// PrepareDraw(ctx, 0, 1): its callers are the draw functions (hooked at their own entry) and one inlined copy of the auto
/// draw in a render pass function, which is where this hook acts.
/// The hook's work for the inlined auto draw of the decal loop: the draw is taken over (result with bit 63: PrepareDraw returns false, the caller does not
/// draw), or 0 (the game's PrepareDraw runs). A verify pass of the decal generator sees the engine loop's draw here.
u64 InlineAutoPrepare(u64 ctx, u32 count, u64 ret) {
    if (ctx != 0 && InlineAutoDrawTagged(count)) {
	return Tag(ctx, count, 0, 0, ret, 1, true);
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareDrawHook(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    const VAddr base = ImageBase();
    if (ctx != 0 && base != 0 && ret == Binding::InGame(Binding::At::AfterDecalLoopAutoDraw)) {
        // the vertex count sits in the caller's frame ([rsp + 0x108], stored just before the call)
        const u32 count = StackArgument<u32>(caller_rsp, 33);
        if (InlineAutoDrawTagged(count)) {
            return InlineAutoPrepare(ctx, count, ret);
        }
    }
    return 0;
}

u64 PS4_SYSV_ABI TagAuto(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (NativePassLoops::engine_recording) { // A5b verify: the engine's draw
        if (NativePassLoops::EngineDraw(ctx, 1, a1 & 0xffffffffu, a2 & 0xffffffffu, 0)) {
            return 1ull << 63;
        }
    }
    return Tag(ctx, a1, a2, a3, ret, 1);
}

} // namespace

/// (device context): the game's wait until compute work is done: nothing to write, our barriers do it.
u64 PS4_SYSV_ABI SkipWaitComputeDone(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0) {
        return NothingToDo("a wait for compute", ret);
    }
    Live().barrier_calls_skipped.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

void IssueIndirectDraw(u64 ctx, u64 buffer, u64 offset, u64 call_site) {
    // the draw a pass loop makes at its call site (return address `call_site`), through the draw hook
    generator_issuing = true;
    (void)TagIndirect(ctx, buffer, offset, 0, 0, 0, Binding::InGame(call_site));
    generator_issuing = false;
}

void IssueWorkerDraw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    Vkb::TakeDrawWorker(ctx, kind, a1, a2, a3);
}
void HandOverTargets(u64 ctx) {
    Vkb::NoteTargetsHandedOver(ctx);
}
nlohmann::json WorkerDrawStats() {
    return {{"worker_draws", Vkb::worker_draws.load()}};
}
void IssueIndexedDraw(u64 ctx, u64 count, u64 first, u64 call_site, u64 a4, u64 a3) {
    // the draw a pass loop makes at its call site (return address `call_site`; a4 is its fifth argument: the depth loop passes 1, the G-buffer loop 0), so the draw hook sees the same call site
    // as for a draw of the engine's own loop
    generator_issuing = true;
    (void)TagIndexed(ctx, count, first, a3, a4, 0, Binding::InGame(call_site));
    generator_issuing = false;
}

bool InlineAutoDrawTagged(u32 count) {
    return ImageBase() != 0 && count != 0 && count < 0x1000000;
}
void IssueDispatch(u64 ctx, u64 x, u64 y, u64 z, bool fenced, u64 call_site, bool async) {
    const u64 site = Binding::InGame(call_site);
    generator_issuing = true;
    (void)(async ? TagAscDispatch(ctx, x, y, z, 0, 0, site) : fenced ? TagDispatchFenced(ctx, x, y, z, 0, 0, site) : TagDispatch(ctx, x, y, z, 0, 0, site));
    generator_issuing = false;
}

void IssueDispatchIndirect(u64 ctx, u64 buffer, u64 offset, u64 call_site) {
    generator_issuing = true;
    (void)TagDispatchIndirect(ctx, buffer, offset, 0, 0, 0, Binding::InGame(call_site));
    generator_issuing = false;
}

void IssueInlineAutoDraw(u64 ctx, u32 count, u64 call_site) {
    const u64 site = Binding::InGame(call_site);
    generator_issuing = true;
    (void)InlineAutoPrepare(ctx, count, site);
    generator_issuing = false;
}

u64 FindDrawHandler(const std::string& name) {
    if (name == "skip_wait_compute_done") {
        return reinterpret_cast<u64>(&SkipWaitComputeDone);
    }
    if (name == "tag_cs_copy") {
        return reinterpret_cast<u64>(&TagCsCopyHandler);
    }
    if (name == "tag_mode_switch") {
        return reinterpret_cast<u64>(&TagModeSwitch);
    }
    if (name == "tag_asc_barrier") {
        return reinterpret_cast<u64>(&TagAscBarrier);
    }
    if (name == "measure_target_eliminate") {
        return reinterpret_cast<u64>(&MeasureTargetEliminate);
    }
    if (name == "measure_clear_quad") {
        return reinterpret_cast<u64>(&MeasureClearQuad);
    }
    if (name == "tag_dispatch_indirect") {
        return reinterpret_cast<u64>(&TagDispatchIndirect);
    }
    if (name == "tag_asc_cs_copy") {
        return reinterpret_cast<u64>(&TagAscCsCopy);
    }
    if (name == "measure_htile_clear") {
        return reinterpret_cast<u64>(&MeasureHtileClear);
    }
    if (name == "tag_prepare_draw") {
        return reinterpret_cast<u64>(&PrepareDrawHook);
    }
    if (name == "tag_asc_dispatch") {
        return reinterpret_cast<u64>(&TagAscDispatch);
    }
    if (name == "tag_dispatch") {
        return reinterpret_cast<u64>(&TagDispatch);
    }
    if (name == "tag_dispatch_fenced") {
        return reinterpret_cast<u64>(&TagDispatchFenced);
    }
    if (name == "tag_indirect") {
        return reinterpret_cast<u64>(&TagIndirect);
    }
    if (name == "tag_indexed") {
        return reinterpret_cast<u64>(&TagIndexed);
    }
    if (name == "tag_auto") {
        return reinterpret_cast<u64>(&TagAuto);
    }
    if (name == "probe_face_copy") {
        return reinterpret_cast<u64>(&ProbeFaceCopy);
    }
    return 0;
}

} // namespace Core::NativeDraw
