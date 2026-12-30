// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The points where the game signals or waits for a label, handed to the device layer.

#include <atomic>
#include <cstring>
#include <string>
#include <utility>
#include "arico/binding/graphics_context.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/draw_hooks.h"
#include "arico/tracker/native_vkb.h"
#include "arico/binding/game_image.h"
#include "arico/device/draw_entries.h"
#include "arico/device/fence_entries.h"
#include "arico/device/label_fence.h"
#include "arico/device/work_counters.h"

namespace Core::NativeDraw {

namespace {

/// The draw context's fence (argument: the draw context): a fence the processor can see: eight bytes of the frame's memory that hold 0x11 until the graphics card gets there and stores 0x10. The
/// game polls the address it is given.
u64 PS4_SYSV_ABI TagFenceSignal(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    using Allocate = u64(PS4_SYSV_ABI*)(u64 memory, u64 bytes, u64 alignment);
    const u64 device = Binding::GameVariable<u64>(Binding::At::GraphicsLibraryDevice);
    const u64 label = reinterpret_cast<Allocate>(Binding::InGame(Binding::At::AllocateFrameMemory))(Rd<u64>(device, offsetof(Binding::GraphicsDevice, frame_memory)), 8, 0x40);
    *reinterpret_cast<u64*>(label) = 0x11;
    Core::NativeSync::Fence fence;
    fence.address = label;
    fence.value = 0x10;
    fence.source = Core::NativeSync::Source::Immediate64;
    (void)Device::Route(
        Device::Call::Signal, [&] { return Device::Current().Signal(Device::GraphicsQueue, fence, 0); });
    return label | (1ull << 63);
}

/// The async queue's fence wait (async compute context, label address): the engine's fence wait on the async queue, the wait half of the fence API (FenceEop is the signal half): go on
/// when the 32 bit value at the label equals 0x10. The game's function only writes the packet of that wait; ours is a wait in the frame stream.
u64 PS4_SYSV_ABI TagAscWaitFence(u64 ctx, u64 label, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + Binding::AsyncContextHead)) {
        return NothingToDo("an async fence wait", ret);
    }
    const u64 awaited = (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32;
    Core::Vkb::Census::AsyncWait(awaited); // R6 census
    (void)Device::Route(
        Device::Call::Wait, [&] { return Device::Current().Wait(Device::QueueId{AsyncQueueOf(ctx)}, awaited); }); // issue 74: the async queue stops here until the label is signalled
    return 1;
}

/// RenderFrame writes the FenceEop idiom inline at two places: a label of 8 bytes from the frame ring that holds 0x11, an
/// end-of-pipe packet that stores 0x10 there, and then `(*vtable[0xb0])(fence tracker, label)`: the label is handed to a CPU side object, so these fences are read by the CPU.
/// The mid hooks sit right after the packet is written (cursor `ctx + 0x47d0` advanced, `rbx` = the draw context) and before that call; the label is in r12 (first site) or r15
/// (second site). The typed record is what the idiom says it wrote;
void NoteRenderFrameFence(u64 ctx, u64 label) {
    if (ctx == 0 || !IsHeapPointer(ctx) || !IsHeapPointer(ctx + Binding::GraphicsContextReach)) {
        return;
    }
    VkbGraphicsFence(label, 0x10, false);
}
u64 PS4_SYSV_ABI RenderFrameFenceA(Core::GuestHooks::MidContext* c) {
    NoteRenderFrameFence(c->rbx, c->r12);
    return 0;
}
u64 PS4_SYSV_ABI RenderFrameFenceB(Core::GuestHooks::MidContext* c) {
    NoteRenderFrameFence(c->rbx, c->r15);
    return 0;
}

/// SubmitAndFlip writes two end-of-pipe packets: the frame's fence value (64 bit, to the label of the frame record; r15 = label masked to 40 bits and
/// 8 byte aligned, r14 = the value, rbx = the draw context, the cursor `ctx + 0x47d0` is still at the packet) and, after the compute queue marker, an interrupt only (no data) on the
/// graphics context in r13. The mid hooks sit at the cursor update of each packet; the typed records are what the function says it wrote.
u64 PS4_SYSV_ABI FlipFrameFence(Core::GuestHooks::MidContext* c) {
    if (!IsHeapPointer(c->rbx) || !IsHeapPointer(c->rbx + Binding::GraphicsContextReach)) {
        return 0;
    }
    VkbGraphicsFence(c->r15, c->r14, false);
    return 0;
}
/// The same fence idiom (label 0x11 from AllocateFrameMemory, end-of-pipe store of 0x10, then the label is handed to a CPU side callback) written inline in three big render functions
///. The mid hooks sit at `add [rbx+0x47d0], 0x18` (rbx = the draw context, the cursor still at the packet). The label address the packet carries is
/// the label masked to 40 bits: r15 & r12 (first site, r12 is the mask), r15 & 0xfffffffff8 (second), rsi (third, already masked).
void NoteInlineFence(u64 ctx, u64 address) {
    if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + Binding::GraphicsContextReach)) {
        return;
    }
    VkbGraphicsFence(address, 0x10, false);
}
u64 PS4_SYSV_ABI InlineFenceA(Core::GuestHooks::MidContext* c) {
    NoteInlineFence(c->rbx, c->r15 & c->r12);
    return 0;
}
u64 PS4_SYSV_ABI InlineFenceB(Core::GuestHooks::MidContext* c) {
    NoteInlineFence(c->rbx, c->r15 & 0xfffffffff8ull);
    return 0;
}
u64 PS4_SYSV_ABI InlineFenceC(Core::GuestHooks::MidContext* c) {
    NoteInlineFence(c->rbx, c->rsi);
    return 0;
}
/// The engine's inline label wait (WAIT_REG_MEM, 7 dwords, function equal, mask all ones, poll 10) written by hand in many render functions: the label address is split into a masked low
/// dword and a 16 bit high part that sit in registers when the mid hook runs (right after the packet's stores, before the cursor moves); the reference value is a constant of the site.
/// Template arguments: draw context, low part and high part registers, reference.
template <u64 Core::GuestHooks::MidContext::*Ctx, u64 Core::GuestHooks::MidContext::*Lo, u64 Core::GuestHooks::MidContext::*Hi, u32 Ref>
u64 PS4_SYSV_ABI InlineWait(Core::GuestHooks::MidContext* c) {
    const u64 ctx = c->*Ctx;
    if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + Binding::GraphicsContextReach)) {
        return 0;
    }
    Core::Vkb::Census::GraphicsWait(((c->*Lo) & 0xffffffffull) | ((c->*Hi) & 0xffffull) << 32); // R6 census
    const u64 awaited = ((c->*Lo) & 0xffffffffull) | ((c->*Hi) & 0xffffull) << 32;
    (void)Device::Route(
        Device::Call::Wait, [&] { return Device::Current().Wait(Device::GraphicsQueue, awaited); }); // issue 74: the device context stops here until the label is signalled
    return 0;
}
u64 PS4_SYSV_ABI FlipInterrupt(Core::GuestHooks::MidContext* c) {
    if (!IsHeapPointer(c->r13) || !IsHeapPointer(c->r13 + Binding::GraphicsContextReach)) {
        return 0;
    }
    VkbGraphicsFence(0, 0, true, Core::NativeSync::Source::None);
    return 0;
}

/// SubmitAsyncQueue(compute context, label address): the unit the engine writes into the async compute buffer (`ctx + 0x70`) before it submits that buffer: the label dword pair is set to
/// 0x11 by the CPU, then a release memory stores 1 (64 bit) there (7 dwords), a wait for 1 (7 dwords, poll interval 10) and a CPU style write of 0x10 (64 bit, 6 dwords). The first mid hook
/// is right after the release packet's address is known (rax = the packet, r14 = the label), the second where the three packets are done (rax = the cursor): when the cursor moved by
/// exactly the three packets, the wait and the write are typed too.
thread_local bool t_unit_open = false; // the release of a unit was seen, its write has not been made
thread_local u64 t_csub_label = 0, t_csub_unit = 0;
thread_local u32 t_csub_queue = 0;
void TypedUnitRelease(u64 ctx, u64 label, u64 value, bool unit, bool shared_label = false) {
    t_unit_open = false;
    if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + Binding::AsyncContextReach)) {
        return;
    }
    // the compute context's queue: the number it got from the driver when it was made
    const u32 queue = Rd<u32>(ctx, offsetof(Binding::AsyncContext, queue));
    Core::NativeSync::Fence fence;
    fence.address = (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32;
    fence.value = value;
    fence.source = Core::NativeSync::Source::Immediate64;
    fence.interrupt = true;
    // K1: SubmitAsyncQueue's label is shared by its units (one per caller, reused every frame): this unit is now its newest
    const u64 unit_number = !shared_label ? 0 : Device::Current().BeginLabelUnit(fence.address);
    (void)Device::Route(
        Device::Call::Signal, [&] { return Device::Current().Signal(Device::QueueId{queue}, fence, unit_number); });
    if (unit) {
        t_unit_open = true; // the unit's write follows (ComputeUnitEnd)
        t_csub_label = label;
        t_csub_queue = queue;
        t_csub_unit = unit_number;
    }
}
u64 PS4_SYSV_ABI ComputeSubmitRelease(Core::GuestHooks::MidContext* c) {
    TypedUnitRelease(c->rbx, c->r14, 1, true, true);
    return 0;
}
/// WaitForAsyncCompute (the same unit, label in r12) and the async fence signal (its label NOP + the release alone, value 0x10, label in r15; AscWaitFence waits for it)
u64 PS4_SYSV_ABI FenceUnitRelease(Core::GuestHooks::MidContext* c) {
    TypedUnitRelease(c->rbx, c->r12, 1, true);
    return 0;
}
u64 PS4_SYSV_ABI FenceSignalRelease(Core::GuestHooks::MidContext* c) {
    TypedUnitRelease(c->rbx, c->r15, 0x10, false);
    return 0;
}
void ComputeUnitEnd() {
    if (std::exchange(t_unit_open, false)) {
        const u64 label = t_csub_label;
        // the unit's wait for 1 (nothing to wait for) and its CPU style write of 0x10 (64 bit)
        static const u32 data[2] = {0x10, 0};
        const u64 written = (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32;
        (void)Device::Route(
            Device::Call::WriteLabel, [&] { return Device::Current().WriteLabel(Device::QueueId{t_csub_queue}, written, data, t_csub_unit); });
    }
}
/// Same unit, as the game's compute context writes it for a fenced async dispatch (AsyncFenceEntry, unit label NOP + release + wait + write; rbx = context). The release hook is ComputeSubmitRelease.
u64 PS4_SYSV_ABI ComputeSubmitEnd(Core::GuestHooks::MidContext* c) {
    ComputeUnitEnd();
    return 0;
}
u64 PS4_SYSV_ABI AscFencedEnd(Core::GuestHooks::MidContext* c) {
    if (IsHeapPointer(c->rbx) && IsHeapPointer(c->rbx + Binding::AsyncContextHead)) {
        ComputeUnitEnd();
    }
    return 0;
}

} // namespace

u64 FindFenceHandler(const std::string& name) {
    if (name == "tag_fence") {
        return reinterpret_cast<u64>(&TagFenceSignal);
    }
    if (name == "fence_unit_release") {
        return reinterpret_cast<u64>(&FenceUnitRelease);
    }
    if (name == "fence_signal_release") {
        return reinterpret_cast<u64>(&FenceSignalRelease);
    }
    if (name == "asc_fenced_end") {
        return reinterpret_cast<u64>(&AscFencedEnd);
    }
    if (name == "compute_submit_release") {
        return reinterpret_cast<u64>(&ComputeSubmitRelease);
    }
    if (name == "compute_submit_end") {
        return reinterpret_cast<u64>(&ComputeSubmitEnd);
    }
    if (name == "flip_frame_fence") {
        return reinterpret_cast<u64>(&FlipFrameFence);
    }
    if (name == "flip_interrupt") {
        return reinterpret_cast<u64>(&FlipInterrupt);
    }
    if (name == "render_frame_fence_a") {
        return reinterpret_cast<u64>(&RenderFrameFenceA);
    }
    if (name == "render_frame_fence_b") {
        return reinterpret_cast<u64>(&RenderFrameFenceB);
    }
    {
        using C = Core::GuestHooks::MidContext;
        if (name == "inline_wait_r14_10") {
            return reinterpret_cast<u64>(&InlineWait<&C::r14, &C::rsi, &C::rdx, 0x10>);
        }
    }
    if (name == "inline_fence_a") {
        return reinterpret_cast<u64>(&InlineFenceA);
    }
    if (name == "inline_fence_b") {
        return reinterpret_cast<u64>(&InlineFenceB);
    }
    if (name == "inline_fence_c") {
        return reinterpret_cast<u64>(&InlineFenceC);
    }
    if (name == "tag_asc_wait") {
        return reinterpret_cast<u64>(&TagAscWaitFence);
    }
    return 0;
}

} // namespace Core::NativeDraw
