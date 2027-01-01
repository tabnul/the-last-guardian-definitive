// SPDX-License-Identifier: GPL-2.0-or-later
// See native_render_frame.h. Each section is written from our notes on RenderFrame and the disassembly of its
// boundaries (which registers and stack slots the code after the section reads).
//
// A4d, the dynamic resources: FrameData + 0x31ed8 lists the frame's dynamic buffers (count u32 + 0x31ee0); each one whose GPU buffer exists (entry + 0x38) is copied
// from its CPU copy once this frame (UpdateDynamicResource(GPU buffer, graphics context, entry, 1): Map write-discard, copy, stamp). At the hook
// rdi = r8 = the render device and rsi = FrameData; the code after wants r8 = the render device and r14 = the view count (FrameData + 0x29dd0).
//
// A4e, the view scan and the frame parity. The frame's views (FrameData + 0x5d0 + 0xa60 * i, i < FrameData + 0x29dd0; the view's render object at + 0x290, its kind
// at object + 0x40; its flags at view + 0xa40) are sorted: views with flag 8 are skipped; kind 0 is the main view (the last one wins), kind 2 the secondary views (up to 32,
// not with flag 0x400) that go to the stack list rsp + 0x110 (count rsp + 0xd0). For every view taken, the graphics context's two resource tables (+ 0x580, + 0x980,
// 0x400 bytes each) are cleared. Without a main view RenderFrame ends here. Then: render device + 0x8918 flips (frame parity), the frame counter at ParityCounter goes up and
// its low bit goes to ParityBit and to the context's + 0x130d8; when the resolution setting changed (render device + 0x4118 against engine core App -> + 0x48 ->
// + 0x130 -> + 0x44) the targets are released (ReleaseTargets) and the main targets made again (CreateMainTargets). At the hook r12 = the render device, r14 = the view count
// (not 0); after: rdi = rbx = r12 = the render device, r13 = r14 = the main view, r15 = 0x980.
//
// A4f, the engine's render jobs. The engine core (App) + 0xf8 owns a list of render jobs (+ 0x138, count + 0x140, lock + 0x14c). After the graphics -> async label
// (the engine's code before the hook), every job of kind 1 (job + 0x74) records itself on the async compute context (the swap chain's + 0x78 + 8 * its index + 0x38), then,
// in a second pass under the lock again, every job of kind 0 on the graphics context: the job's virtual + 0x30(job, context, FrameData). At the hook rax = the engine core;
// after: r12 = the graphics context, r14 = 0, r15 = the list owner.
//
// A4g, the auto-exposure of the default environment. The '_default_env' entity (its class id at EnvClassId, looked up once by the engine) is found in the entity table
// (NameObjects + 0x20 * id) when the entity world WorldGatheredClass exists and the entity belongs to it (+ 0x18) and is active (+ 0x16 bit 2, or the thread's bit at tls - 0x38).
// The main view's environment texture holder (DefaultEnvTexture + 0x48: [0] the luminance texture, [3] its CPU staging copy, + 0x20 the last value):
// the context copies the texture into the staging copy (virtual + 0x88) and maps it for reading (+ 0x90); the 16 x 16 floats (rows at the map's pitch) are summed in order,
// the map is closed (+ 0xc8), and the sum times the constant at ExposureScale becomes the exposure, kept below the constant at ConstOne (else 1.0) and not below 0. A failed
// map keeps the last value. The value goes into the holder (+ 0x20) and the entity (+ 0x294); rsp + 0x3c bit 0 is cleared unless flags bit 1. At the hook rcx = the
// entity world, r13 = the main view's flags (bit 0: no async label, bit 1: label wanted); after: r12 = flags & 1, r13 = flags & 2, rbx = the graphics context, r15 = the
// holder, xmm0 = the exposure.
//
// A4h, the spot shadow atlas. The main view lists its spot shadow views (count byte main + 0xa48, secondary view indices at main + 0xa44); the atlas has 4 depth slots
// (render device + 0x4168[slot], the depth-stencil views). A view keeps its slot across frames (the table at render device + 0x41f8 + 0x10 * view; -1 = none, A4c resets it
// for this frame's secondary views). In list order: a view with a slot marks it used (a 4-entry table on the stack, rsp + 0x210); a view without one takes the first free
// slot and is set up: rasterizer state (+ 0x3bf0), blend state (+ 0x3ce0, factors from BlendFactors, mask -1), depth-stencil state (+ 0x3c10), a viewport of size / scale
// centred in the slot (size render device + 0x4118, scale view data + 0xc, the view data at view + 0x2c8). Unless the view is cached (view + 0xa41 bit 0) its slot is
// cleared to depth 1, the view's constants written (ViewConstants) and its Z pass drawn (DrawZPass, pass record on the stack at rsp + 0x240: list
// view + 0x478, slot + 1, kinds 3 / 3, reverse when the data's first short is negative) when it has draws (+ 0x480), and the depth decompressed. A new view sets its slot's
// bit in the mask (render device + 0x4404) when its data's bit 10 is set. With scale > 1 four border quads fill the slot outside the shrunk viewport (full viewport, the
// border pixel shader + 0x6f8, no second shader, strip topology, each rect written into the constant buffer + 0x4610 and drawn as DrawAuto(4)), then the topology and
// the constant slots (+ 0x290 / + 0x310 = + 0x2db0) are reset. Each list position k records the view index at render device + 0x43f0 + 4k. Last, the mask gets bit
// `count` when the main view's linked view (+ 0x7a8) is flagged 0x20 (+ 0xa41) and main + 0xa49 is set. At the hook r8 = the render device; after: r8 = the render
// device, r14 = the main view, rsi = FrameData, r12 = the mask (the engine then stores it and calls RenderScene).
//
// A4i, the main view's compute list (FrameData + 0x31e78, count + 0x31e80; runs only when the main view's render object has its compute target set, object + 0x458).
// The seven GPU textures of that set (object + 0x250, [0..6], RenderDataOf, their + 0x50 views; a missing one ends the section, its stack slot at
// rsp + 0x240 + 8 i cleared) become the compute UAV slots (context + 0x2098 .. + 0x20c8), the compute shader is render device + 0x1438 (context + 0x4670). Per entry, first
// pass: its 16-byte constant block (entry + 0x278, the buffer of the holder entry + 0x288 -> + 0x38) is sent with UpdateSubresource (context virtual + 0xd0); second pass:
// its two ping-pong buffers (entry + 0x240 [entry + 0x26c] and [entry + 0x270], their views at + 0x38 -> + 0x28) are the SRV slots + 0x1980 / + 0x1988, the constant
// buffer slot + 0x550, and one DispatchWithFence of (entry + 0x268 + 255) / 256 groups. Then the slots are cleared. An entry whose holder or buffer views are not made yet
// leaves the whole section to the engine (it creates them at first use). At the hook rdi = rbx = the render device, r14 = the main view, r15 = FrameData, r12 = the
// main view + 0x290 (stored to rsp + 0xc0 by the displaced instruction); the code after wants rdi, r14, r15.
//
// A4j, the environment texture ping-pong: the main view's default environment (DefaultEnvTexture of its render object) has two textures
// (+ 0x28, + 0x30); the frame counter's low bit (render device + 0x3c0) picks which is this frame's (render device + 0x3b0) and which last frame's (+ 0x3a8). At the hook
// rbx = the render device, r12 = the main view + 0x290; after: rdi = the render device.
//
// A4k, the occlusion query results and the delayed releases. The render device keeps three frames of pending queries (render device + 0x10980
// + 0x18 * f: records, count s32 + 8, capacity + 0xc, allocator id + 0x10; f = render device + 0x10978, moved one on, mod 3, at the top). Each record: the query object
// (+ 0), its owner (+ 8), the owner's id (+ 0x10). The result of each is read with the query's GetData (virtual + 0x28(query, context, 1-byte result on the stack at
// rsp + 0x240, size 1, flags 0)) until it answers 0 (ready); the owner's node with that id (owner + 0x68 + 8 * (id & 7), a chain through node + 0x10, both id words at
// node + 0 must match) gets state 1 (visible) or 2 (occluded) at node + 8; the id's reference (NameReferences + 0x20 * id) drops, and the engine frees the id (NameFree)
// when it was the last; the record goes to the free pool (render device + 0x10960: pointer, count + 8, capacity + 0xc, allocator id + 0x10, grown like the engine's arrays:
// + max(count / 2 + 1, up to 0x80000), at most 0x1fffffff). The frame's list is emptied and its storage shrunk to nothing (the allocator table Allocators, virtual + 0x20
// allocate, + 0x28 reallocate; a block's allocator id at block - 0xe). Then the delayed release list of that frame (+ 0x109c8 + 0x18 * f): each object not already marked
// dead (0xdeadc0de at + 8) drops one reference (+ 8); the last one marks it dead and destroys it (virtual + 0x10) when the thread may (its flag at tls - 0x48, tls from
// rsp + 0x40), else hands it to the engine's deferred delete (DeferredDelete). That list is emptied and shrunk too. At the hook the render device is at rsp + 0x50; after:
// r8 = rbx = the render device.
//
// A4a, the light records (RenderFrame's first block after the dynamic resource updates). The engine keeps a table of light sources (pointers at LightTable, count at
// LightCount, both under the spin lock LightLock that the scene's threads take to add lights). Each frame the render thread maps the light buffer (render device + 0x4058,
// write-discard, 64 bytes a light) and writes one record per light:
//   +0x00 the light's +0x28        +0x04 0
//   +0x08 / +0x0c its +0x2c / +0x30 +0x10 0
//   +0x14 / +0x18 / +0x1c the colour: bytes +0x36 / +0x35 / +0x34 times the intensity (+0x38 float) times 1 / 255 (the constant at ColourScale)
//   +0x20 / +0x24 / +0x28 its +0x3c / +0x40 / +0x44   +0x2c its +0x4c   +0x30 its +0x48   +0x34 / +0x38 its +0x50 / +0x54   +0x3c 0
// The count is read under the lock, the lock is let go for the Map, and taken again while the records are written. The code after the section reads the render device,
// its graphics context and the light buffer from the stack slots rsp + 0x50 / + 0xc0 / + 0xb8 and expects r12 = 1.
//
// A4c, the constants of the secondary views (the views of type 2 the view scan collected, up to 32, on the stack at rsp + 0x110, count at rsp + 0xd0). The render device
// maps its secondary view buffer (+ 0x3ff8, write-discard) and gives each view 0x240 bytes: the engine's view constant writer (ViewConstantsWriter, from the view's + 0x2c8) fills
// them; the table at render device + 0x41f0 (0x10 a view) keeps the view, -1 (no shadow slot yet) and the view's offset in 16-byte units (0x24 a view); + 0x3ff0 ends
// as the units used. At the hook r14 = the render device, rbx = FrameData; the code after wants r8 = the render device and rbx = FrameData.
//
// A4b, the history for motion vectors. Every drawable part of a batch (batch + 0x58, 0x38 bytes a part, count u16 at batch + 0x64) points at its transform object
// (part + 0x28). Once per frame each object seen in a view's batch lists moves its transform slots one frame on: the object keeps the frame it was last updated in
// (+0xcc), the current slot (+0xc8, the index of this frame's transform, written later by the scene; -1 when none), the last slot with its frame (+0xd0 / +0xd4) and the
// slot before (+0xd8 / +0xdc). With F the new frame number (the engine's frame counter at FrameCounter plus one):
//   previous = last if last's frame is F - 2, else none (+0xd8 = -1, +0xdc = 0);
//   last = (current, F - 1) if the object was updated in frame F - 1, else none (+0xd0 = -1, +0xd4 = 0);
//   +0xcc = F, current = -1.
// The lists of a view (FrameData + 0x860 + 0xa60 * view, view count FrameData + 0x29dd0) are the 21 at view + 0xa48 + 0x18 * k and six more at k = 24, 25, 27, 28, 31,
// 32 (pointer, count u32 at + 8). An object in several lists is moved once (the frame check), so the order does not matter. At the hook r8 = the render device,
// rbx = FrameData, r12 = the frame counter; the code after reads the render device from rsp + 0x50 and keeps rbx and r12; r11 = F.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "base/log.h"
#include "arico/binding/frame_stack.h"
#include "arico/binding/allocator.h"
#include "arico/binding/batch.h"
#include "arico/binding/call_instruction.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/constant_buffer.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/light_volume.h"
#include "arico/binding/modifiers.h"
#include "arico/binding/post_targets.h"
#include "arico/binding/render_device.h"
#include "arico/binding/render_texture.h"
#include "arico/binding/render_view.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/tile_targets.h"
#include "arico/device/device.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/game_image.h"
#include "arico/device/label_fence.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/object_functions.h"
#include "arico/frame/native_render_frame.h"
#include "arico/device/frame_features.h"
#include "arico/device/frame_stream.h"
#include "arico/device/game_screen.h"
#include "arico/frame/native_render_scene.h"
#include "arico/frame/native_scene_draw.h"
#include "arico/diag/native_test_delay.h"
#include "arico/device/native_presenter.h"
#include "arico/device/drawing_thread.h"
#include "arico/diag/trims.h"

namespace Core::NativeRenderFrame {
using namespace Core::Binding;
namespace {

using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::W;

/// The engine's spin locks: a 32-bit word, 0 free, 1 held (taken with lock cmpxchg on the engine's side too).
struct SpinLock {
    std::atomic_ref<u32> word;
    explicit SpinLock(u64 address) : word(*reinterpret_cast<u32*>(address)) {}
    void Take() {
        for (u32 expected = 0; !word.compare_exchange_weak(expected, 1); expected = 0) {
            std::this_thread::yield();
        }
    }
    void Give() {
        u32 held = 1;
        word.compare_exchange_strong(held, 0);
    }
};

using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64);

std::atomic<u64> light_frames{0}, light_records{0}, light_map_failed{0};
std::atomic<u64> motion_frames{0}, motion_objects{0};
std::atomic<u64> secondary_frames{0}, secondary_views{0}, secondary_map_failed{0};
std::atomic<u64> dynamic_frames{0}, dynamic_updates{0};
std::atomic<u64> dynamic_counted{0}, dynamic_bytes{0}, dynamic_same{0}, dynamic_same_bytes{0};
/// (test, TLG_TRIMS 128) the sizes of the uploads of the dynamic resources, and which of them hold what they held the last time (RenderDev_UpdateDynamicResource copies
/// width times height bytes from the CPU copy at entry + 0x50). Render thread only.
void NoteDynamic(u64 entry, u64 gpu) {
    static std::unordered_map<u64, std::vector<u8>> last;
    const u64 shape = R<u64>(entry + offsetof(GpuBufferObject, kind)); // kind in the low half, stride in the high
    const u64 size = static_cast<u64>(static_cast<u32>(shape >> 32) * R<u32>(entry + offsetof(GpuBufferObject, used_count)));
    const u8* source = reinterpret_cast<const u8*>(R<u64>(entry + offsetof(GpuBufferObject, memory)));
    if (static_cast<u32>(shape) - 1 > 1 || size == 0 || source == nullptr || R<u64>(Global(At::RenderDevice)) == 0 ||
        R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, frame_counter)) == R<u64>(gpu + offsetof(MappedBufferHolder, upload_frame))) {
        return; // (nothing is uploaded)
    }
    dynamic_counted.fetch_add(1, std::memory_order_relaxed);
    dynamic_bytes.fetch_add(size, std::memory_order_relaxed);
    std::vector<u8>& before = last[entry];
    if (before.size() == size && std::memcmp(before.data(), source, size) == 0) {
        dynamic_same.fetch_add(1, std::memory_order_relaxed);
        dynamic_same_bytes.fetch_add(size, std::memory_order_relaxed);
    } else {
        before.assign(source, source + size);
    }
}
std::atomic<u64> job_frames{0}, jobs_async{0}, jobs_graphics{0};
std::atomic<u64> env_frames{0};
std::atomic<u64> query_frames{0}, query_results{0}, query_visible{0}, query_waits{0}, released_objects_rf{0};
using AllocFn = u64(PS4_SYSV_ABI*)(u64, u64, u64, u32);
using ReallocFn = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32);
using GetDataFn = s32(PS4_SYSV_ABI*)(u64, u64, u64, u32, u32);
std::atomic<u64> list_frames{0}, list_entries{0}, list_engine_frames{0}, list_missing_texture{0};
using DispatchFn = void(PS4_SYSV_ABI*)(u64, u32, u32, u32);
std::atomic<u64> atlas_frames{0}, atlas_new_views{0}, atlas_cached_views{0}, atlas_zpasses{0}, atlas_border_quads{0}, atlas_full{0};
using ClearDepthFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u32, float);
using ViewConstantsFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u32, float);
using UpdateSubresourceFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32);
using DrawAutoFn = void(PS4_SYSV_ABI*)(u64, u32, u32);
std::atomic<u64> exposure_frames{0}, exposure_map_failed{0}, exposure_no_entity{0};
std::atomic<u32> exposure_last{0};
using EnvFn = u64(PS4_SYSV_ABI*)(u64, u64);
using CopyFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
using MapReadFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u64);
using UnmapFn = void(PS4_SYSV_ABI*)(u64, u64, u32);
using JobFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
std::atomic<u64> scan_frames{0}, scan_without_main{0}, scan_secondary{0}, scan_resolution_changes{0};

using Call0 = void(PS4_SYSV_ABI*)(u64);

using UpdateFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u32);

using Call2 = void(PS4_SYSV_ABI*)(u64, u64);
using Call1 = void(PS4_SYSV_ABI*)(u64);

constexpr u32 MotionLists[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 24, 25, 27, 28, 31, 32};

void WriteLight(u64 record, u64 light, float scale) {
    const float intensity = scale * R<float>(light + offsetof(LightSource, intensity));
    W<u32>(record + offsetof(LightSourceRecord, head_words[0]), R<u32>(light + offsetof(LightSource, position_words[0])));
    W<u32>(record + offsetof(LightSourceRecord, head_words[1]), 0);
    W<u32>(record + offsetof(LightSourceRecord, head_words[2]), R<u32>(light + offsetof(LightSource, position_words[1])));
    W<u32>(record + offsetof(LightSourceRecord, head_words[3]), R<u32>(light + offsetof(LightSource, position_words[2])));
    W<u32>(record + offsetof(LightSourceRecord, head_words[4]), 0);
    W<float>(record + offsetof(LightSourceRecord, colour[0]), intensity * static_cast<float>(R<u8>(light + offsetof(LightSource, colour[2]))));
    W<float>(record + offsetof(LightSourceRecord, colour[1]), intensity * static_cast<float>(R<u8>(light + offsetof(LightSource, colour[1]))));
    W<float>(record + offsetof(LightSourceRecord, colour[2]), intensity * static_cast<float>(R<u8>(light + offsetof(LightSource, colour[0]))));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[0]), R<u32>(light + offsetof(LightSource, value_words[0])));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[1]), R<u32>(light + offsetof(LightSource, value_words[1])));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[2]), R<u32>(light + offsetof(LightSource, value_words[2])));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[3]), R<u32>(light + offsetof(LightSource, value_words[4])));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[4]), R<u32>(light + offsetof(LightSource, value_words[3])));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[5]), R<u32>(light + offsetof(LightSource, value_words[5])));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[6]), R<u32>(light + offsetof(LightSource, value_words[6])));
    W<u32>(record + offsetof(LightSourceRecord, tail_words[7]), 0);
}

} // namespace

u64 PS4_SYSV_ABI LightRecords(GuestHooks::MidContext* c) {
    const u64 rd = c->r8, sp = c->rsp;
    const u64 ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context)), buffer = R<u64>(rd + offsetof(Binding::RenderDevice, light_source_buffer));
    W<u64>(sp + offsetof(FrameStack, render_device), rd);
    W<u64>(sp + offsetof(FrameStack, shared_words[8]), ctx);
    W<u64>(sp + offsetof(FrameStack, shared_words[6]), buffer);

    SpinLock lock{Global(At::LightLock)};
    lock.Take();
    const u32 count = R<u32>(Global(At::LightCount));
    lock.Give();
    const s32 mapped = reinterpret_cast<MapFn>(Global(At::DeviceContextMap))(ctx, buffer, 0, 4, 1, count << 6, sp + offsetof(FrameStack, mapped_or_mode[0]));
    if (mapped >= 0) {
        const u64 data = R<u64>(sp + offsetof(FrameStack, mapped_or_mode[0]));
        const float scale = R<float>(Global(At::ColourScale));
        lock.Take();
        u32 i = 0;
        for (; i < R<u32>(Global(At::LightCount)); ++i) {
            WriteLight(data + sizeof(LightSourceRecord) * i, R<u64>(Global(At::LightTable) + 8ull * i), scale);
        }
        lock.Give();
        light_records.fetch_add(i, std::memory_order_relaxed);
    } else {
        light_map_failed.fetch_add(1, std::memory_order_relaxed);
    }
    c->r12 = 1;
    light_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::FrameLightRecordsEnd);
}

u64 PS4_SYSV_ABI DynamicResources(GuestHooks::MidContext* c) {
    const u64 rd = c->r8, frame_data = c->rsi;
    Core::Device::Markers().RenderStart(frame_data);
    const u32 count = R<u32>(frame_data + offsetof(FrameData, dynamic_buffers.count));
    const u64 list = R<u64>(frame_data + offsetof(FrameData, dynamic_buffers.data));
    u64 updated = 0;
    for (u32 i = 0; i < count; ++i) {
        const u64 entry = R<u64>(list + 8ull * i);
        if (const u64 gpu = R<u64>(entry + offsetof(GpuBufferObject, buffer)); gpu != 0) {
            if (Core::Trims::On(Core::Trims::FlatCheck)) [[unlikely]] {
                NoteDynamic(entry, gpu);
            }
            reinterpret_cast<UpdateFn>(Global(At::UpdateDynamicResource))(gpu, R<u64>(rd + offsetof(Binding::RenderDevice, context)), entry, 1);
            ++updated;
        }
    }
    c->r8 = rd;
    c->r14 = R<u32>(frame_data + offsetof(FrameData, view_count));
    dynamic_frames.fetch_add(1, std::memory_order_relaxed);
    dynamic_updates.fetch_add(updated, std::memory_order_relaxed);
    return Global(At::DynamicResourcesEnd);
}

// ===== A4 rest (2026-11-30): dynamic textures, first-frame targets + default environment check, the two graphics -> async labels =====
namespace {
std::atomic<u64> dyntex_frames{0}, dyntex_filled{0}, dyntex_dropped{0};
std::atomic<u64> target_frames{0}, target_rebuilds{0}, target_display_mode{0}, target_display_failed{0}, env_missing{0};
std::atomic<u64> label_a{0}, label_b{0}, instance_runs{0}, tail_frames{0};
// decoupling prototype (ExtraFrames): the last tick's RenderScene arguments, kept by RenderFrame's tail for the render thread's gap
u64 x_rd = 0, x_fd = 0, x_main = 0;
u32 x_flag = 0;
bool x_release_pending = false;
std::atomic<u64> x_presents{0}, x_present_failed{0}, x_gaps_used{0}, x_gaps_empty{0}, x_presenter_waits{0};
std::atomic<s32> x_last_index{-1};
// camera extrapolation for the extra frames: the main view's camera matrix (record + 0x210, 16 floats) and + 0x200 (4) of the last two ticks
struct CamSample {
    float m[16]{};
    float p[4]{};
    u64 ns = 0;
    bool valid = false;
};
CamSample x_cam_prev, x_cam_cur;
bool x_main_ok = false, x_main_current = false;
std::atomic<u64> x_cam_refills{0}, x_cam_cuts{0}, x_cam_no_view{0}, x_cam_frac_milli{0};
std::atomic<u64> x_obj_runs{0}, x_obj_blocks{0}, x_obj_none{0}; ///< TLG_EXTRA_FRAMES_OBJECTS: extra frames with object blocks made again, the blocks, frames with none
u64 XNowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool XCamOn() { // TLG_EXTRA_FRAMES_STILL=1 (/test_delay?extra_still=1): the extra frames repeat the tick's camera (the first prototype)
    return Core::TestDelay::ExtraStill() != 1;
}
using Call4 = void(PS4_SYSV_ABI*)(u64, u64, u64, u64);
using New1 = u64(PS4_SYSV_ABI*)(u64);
using TargetInitFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64);
using LabelAllocFn = u64(PS4_SYSV_ABI*)(u64, u64, u64);

/// A counted engine object (32-bit count at + 8) released the engine's way (count - 1; the last one destroys it, virtual + 0x10; the
/// dead mark 0xdeadc0de skips it) and its slot left alone.
void ReleaseCounted(u64 o) {
    NativeGuest::Release(o);
}
/// ReleasedRemove: the dynamic texture `i` taken out of the engine's list (data + 0, count + 8): the last one moves into its place (the
/// moved one gains a reference, the removed one loses one), the last slot is cleared (its reference dropped) and the count goes down.
void RemoveDynTexture(u64 list, u32 i) {
    const u32 count = R<u32>(list + offsetof(GameArray, count));
    const u64 data = R<u64>(list);
    if (count - 1 > i) {
        const u64 last = R<u64>(data + 8ull * (count - 1));
        const u64 removed = std::atomic_ref<u64>(*reinterpret_cast<u64*>(data + 8ull * i)).exchange(last);
        if (last != removed) {
            if (last != 0 && R<u32>(last + offsetof(CountedObject, references)) != 0xdeadc0deu) {
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(last + offsetof(CountedObject, references))).fetch_add(1);
            }
            ReleaseCounted(removed);
        }
    }
    const u64 slot = R<u64>(list) + 8ull * (R<u32>(list + offsetof(GameArray, count)) - 1);
    if (const u64 o = R<u64>(slot); o != 0) {
        W<u64>(slot, 0);
        ReleaseCounted(o);
    }
    W<u32>(list + offsetof(GameArray, count), R<u32>(list + offsetof(GameArray, count)) - 1);
}
/// An engine array of 8-byte entries at `a` (data, count + 8, capacity + 0xc, allocator index + 0x10) sized for `capacity` entries.
void Reserve8(u64 a, u32 capacity) {
    W<u32>(a + offsetof(GameArray, capacity), capacity);
    const u64 old = R<u64>(a);
    if (old == 0) {
        const u64 alloc = R<u64>(Global(At::Allocators) + 8ull * R<u32>(a + offsetof(GameArray, allocator)));
        W<u64>(a, reinterpret_cast<AllocFn>(NativeGuest::Vcall(alloc, offsetof(AllocatorFunctions, allocate)))(alloc, u64{capacity} << 3, 8, 1));
    } else {
        const u64 alloc = R<u64>(Global(At::Allocators) + 8ull * NativeGuest::AllocatorIndexOf(old));
        W<u64>(a, reinterpret_cast<ReallocFn>(NativeGuest::Vcall(alloc, offsetof(AllocatorFunctions, resize)))(alloc, old, u64{capacity} << 3, 8, 1));
    }
}
/// the engine's dynamic textures (list DynTextures, count + 8, under the lock + 0x14) copied into `out`; a texture whose
/// last reference is the list's (count 1) and that is marked for removal (+ 0x16 bit 1) is taken out of the list instead.
void GatherDynTextures(u64 out) {
    SpinLock lock(Global(At::DynTexturesLock));
    lock.Take();
    const u64 list = Global(At::DynTextures);
    if (R<u32>(out + offsetof(GameArray, capacity)) < R<u32>(list + offsetof(GameArray, count))) {
        Reserve8(out, R<u32>(list + offsetof(GameArray, count)));
    }
    for (s32 i = 0; i < R<s32>(list + offsetof(GameArray, count)); ++i) {
        const u64 t = R<u64>(R<u64>(list) + 8ull * static_cast<u32>(i));
        if (R<u32>(t + offsetof(DynamicTexture, references)) == 1 && (R<u8>(t + offsetof(DynamicTexture, state_bits)) & 2) != 0) {
            RemoveDynTexture(list, static_cast<u32>(i));
            dyntex_dropped.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a4rest_dyntex_removal", "dynamic texture {:#x} removed (only the list held it)", t);
            --i;
            continue;
        }
        const u32 n = R<u32>(out + offsetof(GameArray, count));
        W<u32>(out + offsetof(GameArray, count), n + 1);
        if (n + 1 > R<u32>(out + offsetof(GameArray, capacity))) {
            const u32 grow = std::min((n + 1) / 2 + 1, 0x80000u) + n + 1;
            Reserve8(out, std::min(grow, 0x1fffffffu));
        }
        W<u64>(R<u64>(out) + 8ull * n, t);
    }
    lock.Give();
}
} // namespace

/// Mid hook FrameLightRecordsEnd (after the light records): the frame's dynamic textures. The engine's list is copied (dropping textures only the
/// list still holds) into the array on the stack at rsp + 0x240 (allocator: the thread's, tls - 0x40 -> + 0x18); each texture marked
/// for filling (+ 0x16 bit 1) that has its fill source (+ 0x38) is filled (DynTextureFill, the backend's DynTextureFill); the graphics
/// context waits for compute (WaitForCompute); the array is freed. rsp + 0x40 keeps the thread block for later sections. After: r12 = the
/// render device, r14 (the view count) untouched.
u64 PS4_SYSV_ABI DynamicTextures(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, rd = R<u64>(sp + offsetof(FrameStack, render_device)), tcb = NativeGuest::GuestTcb();
    W<u64>(sp + offsetof(FrameStack, thread_block), tcb);
    const u64 out = sp + offsetof(FrameStack, shared_block[0]);
    W<u64>(out, 0);
    W<u64>(out + offsetof(GameArray, count), 0);
    const u64 thread_alloc = R<u64>(NativeGuest::ThreadAllocatorPlace(tcb));
    W<u32>(out + offsetof(GameArray, allocator), thread_alloc != 0 ? R<u32>(thread_alloc + offsetof(HeapAllocator, table_index)) : 0);
    W<u32>(out + offsetof(GameArray, lock), 0);
    GatherDynTextures(out);
    const u64 data = R<u64>(out);
    const u32 n = R<u32>(out + offsetof(GameArray, count));
    u64 filled = 0;
    for (u32 i = 0; i < n; ++i) {
        const u64 t = R<u64>(data + 8ull * i);
        if ((R<u8>(t + offsetof(DynamicTexture, state_bits)) & 2) != 0 && R<u64>(t + offsetof(DynamicTexture, fill_source)) != 0) {
            reinterpret_cast<Call2>(Global(At::DynTextureFill))(R<u64>(t + offsetof(DynamicTexture, fill_source)), t);
            ++filled;
        }
    }
    reinterpret_cast<Call1>(Global(At::WaitForCompute))(R<u64>(rd + offsetof(Binding::RenderDevice, context)));
    NativeGuest::FreeBlock(data);
    c->r12 = c->rax = rd;
    dyntex_frames.fetch_add(1, std::memory_order_relaxed);
    dyntex_filled.fetch_add(filled, std::memory_order_relaxed);
    return Global(At::DynTexturesEnd);
}

namespace {
/// A display target slot of the render device emptied (count - 1, non-atomic as the engine; at 1 or below the wrapper's virtual + 8).
void DropTarget(u64 slot) {
    if (const u64 o = R<u64>(slot); o != 0) {
        const s32 refs = R<s32>(o + offsetof(RenderTexture, references));
        W<s32>(o + offsetof(RenderTexture, references), refs - 1);
        if (refs <= 1) {
            reinterpret_cast<Call1>(NativeGuest::Vcall(o, offsetof(ObjectFunctions, destroy_and_free)))(o);
        }
        W<u64>(slot, 0);
    }
}
/// A render target wrapper (0x68 bytes, vtable CloudObjectFunctions) put in `slot`, its texture made (TargetInit: w x h, bind flags `bind`, format
/// `format`, `samples`) and its render-target view (0x98 bytes: vtables GraphicsViewBaseFunctions -> GraphicsObjectFunctions -> SampledViewFunctions, the next view id, the
/// device's live-view count, the texture referenced, the view kind and format, 8 bytes of the engine's stack at rsp + 0x240 in the
/// description's unused words; ViewDescriptionInit) kept at wrapper + 0x60.
void MakeTarget(u64 slot, u32 w, u32 h, u32 bind, u32 format, u32 samples, u32 kind, u64 sp) {
    const u64 o = reinterpret_cast<New1>(Global(At::OperatorNew))(sizeof(RenderTexture));
    reinterpret_cast<Call1>(Global(At::LightBufferConstruct))(o);
    std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, cleared_words)), 0, 0x10);
    W<u64>(o + offsetof(RenderTexture, height), 0);
    std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, texture)), 0, offsetof(RenderTexture, target_view) - offsetof(RenderTexture, texture));
    W<u64>(o, Global(At::CloudObjectFunctions));
    W<u64>(o + offsetof(RenderTexture, target_view), 0);
    W<u64>(slot, o);
    reinterpret_cast<TargetInitFn>(Global(At::TargetInit))(o, w, h, 0, 1, bind, format, format, 0, samples, 1, 0, 0);
    const u64 tex = R<u64>(o + offsetof(RenderTexture, texture));
    const u64 v = reinterpret_cast<New1>(Global(At::OperatorNew))(sizeof(GraphicsView));
    W<u64>(v, Global(At::GraphicsViewBaseFunctions));
    W<u64>(v + offsetof(GraphicsView, references), 1);
    W<u32>(v + offsetof(GraphicsView, kind), 0x16);
    W<u64>(v + offsetof(GraphicsView, id), std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(At::GraphicsObjectIds))).fetch_add(1));
    W<u64>(v, Global(At::GraphicsObjectFunctions));
    W<u64>(v + offsetof(GraphicsView, owner_link), 0);
    W<u64>(v + offsetof(GraphicsView, unset_word), 0xffffffff00000000ull);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, live_views))).fetch_add(1);
    std::memset(reinterpret_cast<void*>(v + offsetof(GraphicsView, texture)), 0, 0x10);
    W<u64>(v, Global(At::SampledViewFunctions));
    W<u64>(v + offsetof(GraphicsView, texture), tex);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(tex + offsetof(GraphicsTexture, references))).fetch_add(1);
    W<u64>(v + offsetof(GraphicsView, format), (u64{kind} << 32) | format);
    W<u32>(v + offsetof(GraphicsView, first_layer), 0);
    W<u64>(v + offsetof(GraphicsView, more_format[0]), R<u64>(sp + offsetof(FrameStack, shared_block[0])));
    reinterpret_cast<Call1>(Global(At::ViewDescriptionInit))(v);
    W<u64>(o + offsetof(RenderTexture, target_view), v);
}
/// The display mode for the HDR setting (render device + 0x18a51): the swap chain's buffers get the pixel format (HDR 0x88740000, else
/// 0x88000000; pitch from the first buffer's + 0x80 bits 13-26, + 1; the display size words of DisplaySize) and the output mode is set
/// again (any mode, HDR: byte 6 = 0xc). The engine asserts on a failure; ours logs it.
void DisplayMode(u64 rd, u64 sp, bool hdr, u64 display) {
    target_display_mode.fetch_add(1, std::memory_order_relaxed);
    const u64 sc = R<u64>(rd + offsetof(Binding::RenderDevice, swap_chain));
    const u64 attr = sp + offsetof(FrameStack, display_attributes[0]), mode = sp + offsetof(FrameStack, mapped_or_mode[0]);
    const u32 pitch = ((R<u32>(R<u64>(sc + offsetof(SwapChain, images[0].texture)) + offsetof(GraphicsTexture, texture_descriptor[4])) >> 0xd) & 0x3fff) + 1;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32, u32, u32)>(Global(At::SetBufferAttribute))(
        attr, hdr ? 0x88740000u : 0x88000000u, 0, 0, static_cast<u32>((display >> 32) & 0xffff), static_cast<u32>(display >> 48), pitch);
    if (reinterpret_cast<s32(PS4_SYSV_ABI*)(u32, u32, u64)>(Global(At::SubmitChangeBufferAttribute))(R<u32>(sc + offsetof(SwapChain, video_handle)), 0, attr) < 0) {
        target_display_failed.fetch_add(1, std::memory_order_relaxed);
        LOG_ERROR(Render, "A4 RenderFrame: the display buffer attribute change failed (HDR {})", hdr);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32)>(Global(At::ModeSetAny))(mode, 0x20);
    if (hdr) {
        W<u8>(mode + offsetof(Binding::DisplayMode, range_byte), 0xc);
    }
    if (reinterpret_cast<s32(PS4_SYSV_ABI*)(u32, u32, u64, u32, u32, u32)>(Global(At::ConfigureOutputMode))(R<u32>(sc + offsetof(SwapChain, video_handle)), 0, mode, 0, 0x20,
                                                                                                         0x10) < 0) {
        target_display_failed.fetch_add(1, std::memory_order_relaxed);
        LOG_ERROR(Render, "A4 RenderFrame: the display output mode change failed (HDR {})", hdr);
    }
}
/// The first frame, or an HDR change (+ 0x18a52 against + 0x18a51) or a rebuild request (+ 0x18a53): the display mode when HDR changed,
/// the main view's size and the default environment's resize (EnvResize) to the display size, the swap chain's current buffers
/// (+ 0x2f0 / + 0x2f8, the one two on + 0x300; each one referenced), and the display targets made again: two at the display size
/// (format 0x22), two multisampled (format 0x2a, 2 samples) and four at twice the width (format 0x1a) when the display is doubled
/// (DoubleWidth). FrameData + 0x31ea8 = 2.
void RebuildTargets(u64 rd, u64 main, u64 sp, u64 frame_data) {
    target_rebuilds.fetch_add(1, std::memory_order_relaxed);
    W<u8>(Global(At::FirstFrameFlag), 1);
    W<u8>(rd + offsetof(Binding::RenderDevice, rebuild_wanted), 0);
    const u64 display = R<u64>(Global(At::DisplaySize));
    const u32 w = display & 0xffff, h = (display >> 16) & 0xffff;
    const u8 hdr = R<u8>(rd + offsetof(Binding::RenderDevice, hdr_output));
    if (R<u8>(rd + offsetof(Binding::RenderDevice, hdr_active)) != hdr) {
        TLG_C_PATH("a4rest_display_mode", "display mode change (HDR {})", hdr);
        DisplayMode(rd, sp, hdr != 0, display);
        W<u8>(rd + offsetof(Binding::RenderDevice, hdr_active), R<u8>(rd + offsetof(Binding::RenderDevice, hdr_output)));
    }
    W<u64>(sp + offsetof(FrameStack, main_view), main);
    W<u32>(sp + offsetof(FrameStack, shared_words[8]), w);
    W<u32>(sp + offsetof(FrameStack, shared_words[6]), h);
    const u64 object = R<u64>(main + offsetof(RenderView, output));
    W<u32>(object + offsetof(ViewOutput, width), w);
    W<u32>(object + offsetof(ViewOutput, height), h);
    const u64 env = reinterpret_cast<EnvFn>(Global(At::DefaultEnvTexture))(rd, R<u64>(main + offsetof(RenderView, output)));
    reinterpret_cast<Call4>(Global(At::EnvResize))(env, w, h, R<u32>(env + offsetof(TileTargets, setup_flags)));
    const u64 sc = R<u64>(rd + offsetof(Binding::RenderDevice, swap_chain));
    const auto take = [](u64 dst, u64 buffer) {
        W<u64>(dst, buffer);
        std::atomic_ref<u64>(*reinterpret_cast<u64*>(buffer + offsetof(GraphicsTexture, references))).fetch_add(1);
    };
    take(rd + offsetof(Binding::RenderDevice, back_buffer_texture), R<u64>(sc + offsetof(SwapChain, images[0].texture) + sizeof(SwapImage) * R<u32>(sc + offsetof(SwapChain, image_index))));
    take(rd + offsetof(Binding::RenderDevice, back_buffer_view), R<u64>(sc + offsetof(SwapChain, images[0].view) + sizeof(SwapImage) * R<u32>(sc + offsetof(SwapChain, image_index))));
    take(rd + offsetof(Binding::RenderDevice, other_back_buffer_view), R<u64>(sc + offsetof(SwapChain, images[0].shader_view) + sizeof(SwapImage) * ((R<u32>(sc + offsetof(SwapChain, image_index)) + 2) % 3)));
    W<u64>(rd + offsetof(Binding::RenderDevice, lit_export_view), 0);
    DropTarget(rd + offsetof(Binding::RenderDevice, velocity_targets));
    MakeTarget(rd + offsetof(Binding::RenderDevice, velocity_targets), w, h, 0x28, 0x22, 1, 4, sp);
    DropTarget(rd + offsetof(Binding::RenderDevice, velocity_targets[1]));
    MakeTarget(rd + offsetof(Binding::RenderDevice, velocity_targets[1]), w, h, 0x28, 0x22, 1, 4, sp);
    DropTarget(rd + offsetof(Binding::RenderDevice, checkerboard_targets));
    DropTarget(rd + offsetof(Binding::RenderDevice, checkerboard_targets[1]));
    const bool doubled = R<u16>(Global(At::DoubleWidth)) != 0;
    if (doubled) {
        MakeTarget(rd + offsetof(Binding::RenderDevice, checkerboard_targets), w, h, 0x28, 0x2a, 2, 6, sp);
        MakeTarget(rd + offsetof(Binding::RenderDevice, checkerboard_targets[1]), w, h, 0x28, 0x2a, 2, 6, sp);
    }
    for (u32 slot = u32{offsetof(Binding::RenderDevice, double_width_targets[0])}; slot <= u32{offsetof(Binding::RenderDevice, double_width_targets[3])}; slot += 8) {
        DropTarget(rd + slot);
    }
    if (doubled) {
        W<u32>(sp + offsetof(FrameStack, shared_words[8]), w * 2);
        for (u32 slot = u32{offsetof(Binding::RenderDevice, double_width_targets[0])}; slot <= u32{offsetof(Binding::RenderDevice, double_width_targets[3])}; slot += 8) {
            MakeTarget(rd + slot, w * 2, h, 0xa8, 0x1a, 1, 4, sp);
        }
    }
    W<u32>(sp + offsetof(FrameStack, targets_ready), 0);
    W<u32>(frame_data + offsetof(FrameData, camera_cut), 2);
}
} // namespace

/// After the view scan (chained from ViewScan; its end cannot take a hook): the first-frame / HDR target block, else rsp + 0x3c
/// = 1; then the main view's default environment is looked up (the engine prints "%p" when it is missing; ours counts it). Continues
/// at EnvCheckEnd (A4j) with rbx = rdi = the render device, r12 = the main view + 0x290, r13 = r14 = the main view, r15 = FrameData.
u64 TargetsAndEnv(GuestHooks::MidContext* c, u64 rd, u64 main) {
    const u64 sp = c->rsp, frame_data = R<u64>(sp + offsetof(FrameStack, frame_data));
    target_frames.fetch_add(1, std::memory_order_relaxed);
    const u16 state = R<u16>(rd + offsetof(Binding::RenderDevice, hdr_active));
    if ((R<u8>(Global(At::FirstFrameFlag)) & 1) != 0 && static_cast<u8>(state) == R<u8>(rd + offsetof(Binding::RenderDevice, hdr_output)) && state <= 0xff) {
        W<u32>(sp + offsetof(FrameStack, targets_ready), (state & 0xff00u) | 1);
    } else {
        RebuildTargets(rd, main, sp, frame_data);
    }
    if (reinterpret_cast<EnvFn>(Global(At::DefaultEnvTexture))(rd, R<u64>(main + offsetof(RenderView, output))) == 0) {
        env_missing.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a4rest_env_missing", "default environment missing");
    }
    c->rbx = c->rdi = rd;
    c->r12 = main + offsetof(RenderView, output);
    c->r13 = c->r14 = main;
    c->r15 = frame_data;
    return Global(At::EnvCheckEnd);
}

namespace {
/// The graphics -> async label (the engine's FenceEop idiom): a label (8 bytes, 0x40 aligned, from the Js device's frame ring) holding 0x11,
/// the backend's end-of-pipe store of 0x10 on the graphics queue (the engine writes a command for it into its own command buffer; Arico does not
/// read it, so it is not written), and the async context's wait for it (virtual + 0xb0). Only under the Vulkan backend.
void AsyncWaitsGraphics(u64 rd) {
    const u64 sc = R<u64>(rd + offsetof(Binding::RenderDevice, swap_chain));
    const u64 async_ctx = R<u64>(sc + offsetof(SwapChain, async_contexts[0]) + 8ull * R<u32>(sc + offsetof(SwapChain, context_index)));
    const u64 wait = NativeGuest::Vcall(async_ctx, offsetof(ContextFunctions, wait_for_label));
    const u64 label = reinterpret_cast<LabelAllocFn>(Global(At::AllocateFrameMemory))(R<u64>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, frame_memory)), 8, 0x40);
    W<u64>(label, 0x11);
    NativeDraw::GraphicsLabelFence(label & 0xfffffffff8ull);
    reinterpret_cast<Call2>(wait)(async_ctx, label);
}
} // namespace

/// Mid hook ComputeListEnd (after the compute list): the first graphics -> async label, before the engine's render jobs. Stores FrameData
/// (r15) and the main view (r14) to rsp + 0xc8 / + 0x48 as the engine does; after: rax = the engine core (A4f).
u64 PS4_SYSV_ABI LabelBeforeJobs(GuestHooks::MidContext* c) {
    W<u64>(c->rsp + offsetof(FrameStack, frame_data), c->r15);
    W<u64>(c->rsp + offsetof(FrameStack, main_view), c->r14);
    AsyncWaitsGraphics(c->rdi);
    c->rax = R<u64>(Global(At::App));
    label_a.fetch_add(1, std::memory_order_relaxed);
    return Global(At::LabelAEnd);
}

/// The function the engine's own call at InstanceBufferCall goes to: InstanceBufferCompute (InstancingLoopStart), or the stub probe.c put there (the bind guard,
/// TLG_BIND_GUARD, which runs before it). LabelInstancesWait leaves past that call, so it has to take the same way.
u64 InstanceBufferTarget() {
    const u64 site = Global(At::InstanceBufferCall);
    if (R<u8>(site) != CallInstruction::Operation) {
        return Global(At::InstancingLoopStart);
    }
    return site + CallInstruction::Size + static_cast<u64>(static_cast<s64>(R<s32>(site + CallInstruction::DistanceAt)));
}

/// Mid hook AutoExposureEnd (after the auto-exposure): the second label when the main view wants it (r12 = its "no label" bit clear and
/// rsp + 0x3c's low byte set), the instance buffer compute (InstancingLoopStart on render device + 0x2070 with FrameData) and the graphics
/// context's compute wait. After: rbx = FrameData, r14 = rcx = the render device (A4c).
u64 PS4_SYSV_ABI LabelInstancesWait(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, rd = R<u64>(sp + offsetof(FrameStack, render_device)), frame_data = R<u64>(sp + offsetof(FrameStack, frame_data));
    if (static_cast<u32>(c->r12) == 0 && R<u8>(sp + offsetof(FrameStack, targets_ready)) != 0) {
        AsyncWaitsGraphics(rd);
        label_b.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<Call2>(InstanceBufferTarget())(rd + offsetof(Binding::RenderDevice, instance_buffer_state), frame_data);
    reinterpret_cast<Call1>(Global(At::WaitForCompute))(R<u64>(rd + offsetof(Binding::RenderDevice, context)));
    c->rbx = frame_data;
    c->r14 = c->rcx = rd;
    instance_runs.fetch_add(1, std::memory_order_relaxed);
    return Global(At::LabelBEnd);
}

u64 PS4_SYSV_ABI ViewScan(GuestHooks::MidContext* c) {
    const u64 rd = c->r12, sp = c->rsp;
    const u64 frame_data = R<u64>(sp + offsetof(FrameStack, frame_data));
    const u32 views = static_cast<u32>(c->r14);
    u64 main = 0;
    u32 secondary = 0;
    bool cleared = false;
    for (u32 i = 0; i < views; ++i) {
        const u64 view = frame_data + offsetof(FrameData, views) + sizeof(RenderView) * i;
        const u32 flags = R<u32>(view + offsetof(RenderView, view_flags));
        if ((flags & 8) != 0) {
            continue;
        }
        const u32 kind = R<u32>(R<u64>(view + offsetof(RenderView, output)) + offsetof(ViewOutput, view_kind));
        if (kind == 2) {
            if (secondary < 32 && (flags & 0x400) == 0) {
                W<u64>(sp + offsetof(FrameStack, secondary_views[0]) + 8ull * secondary, view);
                ++secondary;
            }
        } else if (kind == 0) {
            main = view;
        }
        if (!cleared) {
            const u64 ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(GraphicsContext::pixel_shader_views));
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, vertex_shader_views)), 0, sizeof(GraphicsContext::vertex_shader_views));
            cleared = true;
        }
    }
    W<u64>(sp + offsetof(FrameStack, secondary_count), secondary);
    c->r13 = c->r14 = main;
    c->r15 = 0x980;
    c->r12 = rd;
    scan_frames.fetch_add(1, std::memory_order_relaxed);
    scan_secondary.fetch_add(secondary, std::memory_order_relaxed);
    if (main == 0) {
        scan_without_main.fetch_add(1, std::memory_order_relaxed);
        return Global(At::RenderFrameEnd);
    }
    W<u8>(rd + offsetof(Binding::RenderDevice, velocity_index), R<u8>(rd + offsetof(Binding::RenderDevice, velocity_index)) ^ 1);
    const u32 parity = R<u32>(Global(At::ParityCounter)) + 1;
    W<u32>(Global(At::ParityCounter), parity);
    W<u32>(Global(At::ParityBit), parity & 1);
    W<u32>(R<u64>(rd + offsetof(Binding::RenderDevice, context)) + offsetof(GraphicsContext, frame_parity), parity & 1);
    const u32 resolution = R<u32>(R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics)) + offsetof(Binding::RenderDevice, settings)) + offsetof(DeviceSettings, shadow_map_size));
    if (R<u32>(rd + offsetof(Binding::RenderDevice, small_targets[1].shadow_map_size)) != resolution) {
        W<u32>(rd + offsetof(Binding::RenderDevice, small_targets[1].shadow_map_size), resolution);
        reinterpret_cast<Call0>(Global(At::ReleaseTargets))(rd);
        reinterpret_cast<Call0>(Global(At::CreateMainTargets))(rd);
        scan_resolution_changes.fetch_add(1, std::memory_order_relaxed);
    }
    return TargetsAndEnv(c, rd, main);
}

namespace {
/// A reference-counted engine object (64-bit count at + 8, released through virtual + 0x10).
void ReleaseRef(u64 object) {
    if (object != 0 && std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
        reinterpret_cast<Call1>(NativeGuest::Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    }
}
void Viewport(u64 ctx, float x, float y, float w, float h) {
    W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].x), x);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].y), y);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), w);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), h);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000);
    W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
}
void Topology(u64 ctx, u32 topology) {
    if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != topology) {
        W<u32>(ctx + offsetof(GraphicsContext, topology), topology);
        W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
    }
}
void BorderQuad(u64 rd, float a, float b, float c, float d) {
    TLG_C_PATH_EXPECTED("a4h_border_quad", "spot shadow atlas border quad");
    W<float>(rd + offsetof(Binding::RenderDevice, quad_constants[0]), a);
    W<float>(rd + offsetof(Binding::RenderDevice, quad_constants[1]), b);
    W<float>(rd + offsetof(Binding::RenderDevice, quad_constants[2]), c);
    W<float>(rd + offsetof(Binding::RenderDevice, quad_constants[3]), d);
    const u64 ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
    reinterpret_cast<UpdateSubresourceFn>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, R<u64>(rd + offsetof(Binding::RenderDevice, quad_constant_buffer)), 0, 0, rd + offsetof(Binding::RenderDevice, quad_constants), 0, 0);
    W<u64>(R<u64>(rd + offsetof(Binding::RenderDevice, context)) + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(Binding::RenderDevice, quad_constant_buffer)));
    reinterpret_cast<DrawAutoFn>(Global(At::DrawVertices))(R<u64>(rd + offsetof(Binding::RenderDevice, context)), 4, 0);
}
} // namespace

namespace {
/// The engine's growable arrays: { u64 data, u32 count, u32 capacity, u32 allocator id }. Resize the storage to `capacity` elements of 8 bytes.
void ArrayStorage(u64 array, u32 capacity) {
    const u64 data = R<u64>(array);
    u64 result;
    if (data == 0) {
        const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * R<u32>(array + offsetof(GameArray, allocator)));
        result = reinterpret_cast<AllocFn>(NativeGuest::Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, 8ull * capacity, 8, 1);
    } else {
        const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * NativeGuest::AllocatorIndexOf(data));
        result = reinterpret_cast<ReallocFn>(NativeGuest::Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, data, 8ull * capacity, 8, 1);
    }
    W<u64>(array, result);
}
void ArrayPush(u64 array, u64 value) {
    const u32 count = R<u32>(array + offsetof(GameArray, count));
    W<u32>(array + offsetof(GameArray, count), count + 1);
    if (R<u32>(array + offsetof(GameArray, capacity)) < count + 1) {
        const u32 grow = std::min<u32>((count + 1) / 2 + 1, 0x80000);
        const u32 capacity = std::min<u32>(grow + count + 1, 0x1fffffff);
        W<u32>(array + offsetof(GameArray, capacity), capacity);
        ArrayStorage(array, capacity);
    }
    W<u64>(R<u64>(array) + 8ull * count, value);
}
void ArrayEmpty(u64 array) {
    W<u32>(array + offsetof(GameArray, count), 0);
    if (R<u32>(array + offsetof(GameArray, capacity)) != 0) {
        W<u32>(array + offsetof(GameArray, capacity), 0);
        ArrayStorage(array, 0);
    }
}
} // namespace

u64 PS4_SYSV_ABI QueryResults(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, rd = R<u64>(sp + offsetof(FrameStack, render_device));
    const u32 frame = (R<u32>(rd + offsetof(Binding::RenderDevice, query_frame)) + 1) % 3;
    W<u32>(rd + offsetof(Binding::RenderDevice, query_frame), frame);
    const u64 pending = rd + offsetof(Binding::RenderDevice, pending_queries) + sizeof(GameArray) * frame;
    u64 results = 0, visible = 0, waits = 0;
    for (s32 i = 0; i < R<s32>(pending + offsetof(GameArray, count)); ++i) {
        const u64 record = R<u64>(R<u64>(pending) + 8ull * i);
        for (;;) {
            u64 query;
            while ((query = R<u64>(record)) == 0) {
            }
            const s32 busy = reinterpret_cast<GetDataFn>(NativeGuest::Vcall(query, offsetof(QueryFunctions, get_result)))(query, R<u64>(rd + offsetof(Binding::RenderDevice, context)), sp + offsetof(FrameStack, shared_block[0]), 1, 0);
            if (busy == 0) {
                break;
            }
            ++waits;
        }
        const u32 id = R<u32>(record + offsetof(PendingQuery, id));
        for (u64 node = R<u64>(R<u64>(record + offsetof(PendingQuery, owner)) + offsetof(QueryOwner, chains) + 8ull * (id & 7)); node != 0; node = R<u64>(node + offsetof(QueryAnswer, next))) {
            if (R<u32>(node) == id && R<u32>(node + offsetof(QueryAnswer, second_id)) == id) {
                const bool seen = R<u8>(sp + offsetof(FrameStack, shared_block[0])) != 0;
                W<u32>(node + offsetof(QueryAnswer, state), seen ? 1 : 2);
                visible += seen;
                break;
            }
        }
        if (id != 0) {
            if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameReferences) + sizeof(NameEntry) * id)).fetch_sub(1) == 1) {
                reinterpret_cast<Call1>(Global(At::NameFree))(R<u32>(record + offsetof(PendingQuery, id)));
            }
            W<u32>(record + offsetof(PendingQuery, id), 0);
        }
        ArrayPush(rd + offsetof(Binding::RenderDevice, free_queries), R<u64>(R<u64>(rd + offsetof(Binding::RenderDevice, pending_queries[0].data) + sizeof(GameArray) * R<u32>(rd + offsetof(Binding::RenderDevice, query_frame))) + 8ull * i));
        ++results;
    }
    ArrayEmpty(pending);
    const u64 releases = rd + offsetof(Binding::RenderDevice, delayed_releases) + sizeof(GameArray) * R<u32>(rd + offsetof(Binding::RenderDevice, query_frame));
    u64 released = 0;
    for (u32 i = 0; i < R<u32>(releases + offsetof(GameArray, count)); ++i) {
        const u64 object = R<u64>(R<u64>(releases) + 8ull * i);
        if (R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
            continue;
        }
        std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
        if (refs.fetch_sub(1) != 1) {
            continue;
        }
        if (NativeGuest::ThreadDestroys(R<u64>(sp + offsetof(FrameStack, thread_block)))) {
            refs.store(0xdeadc0deu);
            reinterpret_cast<Call1>(NativeGuest::Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
        } else {
            reinterpret_cast<Call1>(Global(At::DeferredDelete))(object);
        }
        ++released;
    }
    ArrayEmpty(releases);
    c->r8 = c->rbx = rd;
    query_frames.fetch_add(1, std::memory_order_relaxed);
    query_results.fetch_add(results, std::memory_order_relaxed);
    query_visible.fetch_add(visible, std::memory_order_relaxed);
    query_waits.fetch_add(waits, std::memory_order_relaxed);
    released_objects_rf.fetch_add(released, std::memory_order_relaxed);
    return Global(At::QueryResultsEnd);
}

u64 PS4_SYSV_ABI EnvPingPong(GuestHooks::MidContext* c) {
    const u64 rd = c->rbx;
    const u64 env = reinterpret_cast<EnvFn>(Global(At::DefaultEnvTexture))(rd, R<u64>(c->r12));
    const bool odd = (R<u8>(rd + offsetof(Binding::RenderDevice, frame_counter)) & 1) != 0;
    W<u64>(rd + offsetof(Binding::RenderDevice, depth_copy), R<u64>(env + (odd ? offsetof(TileTargets, depth_targets[0]) : offsetof(TileTargets, depth_targets[1]))));
    W<u64>(rd + offsetof(Binding::RenderDevice, scene_depth), R<u64>(env + (odd ? offsetof(TileTargets, depth_targets[1]) : offsetof(TileTargets, depth_targets[0]))));
    c->rdi = rd;
    env_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::EnvPingPongEnd);
}

u64 PS4_SYSV_ABI ComputeList(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, rd = c->rdi, main = c->r14, frame_data = c->r15;
    const u64 set = R<u64>(main + offsetof(ViewOutput, compute_targets));
    if (R<u32>(frame_data + offsetof(FrameData, compute_items.count)) == 0 || set == 0) {
        W<u64>(sp + offsetof(FrameStack, shared_words[8]), c->r12);
        return Global(At::ComputeListEnd);
    }
    const u64 list = R<u64>(frame_data + offsetof(FrameData, compute_items.data));
    TLG_C_PATH_EXPECTED("a4i_compute_list", "main-view compute list: {} entries", R<u32>(frame_data + offsetof(FrameData, compute_items.count)));
    for (u32 i = 0; i < R<u32>(frame_data + offsetof(FrameData, compute_items.count)); ++i) {
        const u64 entry = R<u64>(list + 8ull * i);
        const u64 holder = R<u64>(entry + offsetof(ComputeItem, constant_holder));
        const u64 a = R<u64>(entry + offsetof(ComputeItem, buffers[0]) + 8ll * R<s32>(entry + offsetof(ComputeItem, first_index)));
        const u64 b = R<u64>(entry + offsetof(ComputeItem, buffers[0]) + 8ll * R<s32>(entry + offsetof(ComputeItem, second_index)));
        if (holder == 0 || R<u64>(holder + offsetof(ConstantHolder, block)) == 0 || R<u64>(a + offsetof(GpuBufferObject, buffer)) == 0 || R<u64>(b + offsetof(GpuBufferObject, buffer)) == 0) {
            list_engine_frames.fetch_add(1, std::memory_order_relaxed);
            return 0; // first use: the engine makes the objects
        }
    }
    W<u64>(sp + offsetof(FrameStack, shared_words[8]), c->r12);
    u64 uav[7];
    const u64 textures = R<u64>(set + offsetof(ComputeTargets, textures));
    for (u32 i = 0; i < 7; ++i) {
        const u64 texture = reinterpret_cast<EnvFn>(Global(At::RenderDataOf))(rd, R<u64>(textures + 8ull * i));
        uav[i] = texture != 0 ? R<u64>(texture + offsetof(GpuTexture, write_view)) : 0;
        W<u64>(sp + offsetof(FrameStack, shared_block[0]) + 8ull * i, uav[i]);
        if (uav[i] == 0) {
            list_missing_texture.fetch_add(1, std::memory_order_relaxed);
            return Global(At::ComputeListEnd);
        }
    }
    u64 ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
    for (u32 i = 0; i < 7; ++i) {
        W<u64>(ctx + offsetof(GraphicsContext, compute_write_views[0]) + 8ull * i, uav[i]);
    }
    W<u64>(ctx + offsetof(GraphicsContext, compute_shader), R<u64>(rd + offsetof(Binding::RenderDevice, compute_shaders[67].shader)));
    for (u32 i = 0; i < R<u32>(frame_data + offsetof(FrameData, compute_items.count)); ++i) {
        const u64 entry = R<u64>(list + 8ull * i);
        const u64 block = R<u64>(R<u64>(entry + offsetof(ComputeItem, constant_holder)) + offsetof(ConstantHolder, block));
        ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
        reinterpret_cast<UpdateSubresourceFn>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, R<u64>(block + offsetof(ConstantBlock, buffer)), 0, 0, R<u64>(block), 0, 0);
    }
    u32 entries = 0;
    for (u32 i = 0; i < R<u32>(frame_data + offsetof(FrameData, compute_items.count)); ++i, ++entries) {
        const u64 entry = R<u64>(list + 8ull * i);
        const u64 a = R<u64>(R<u64>(entry + offsetof(ComputeItem, buffers[0]) + 8ll * R<s32>(entry + offsetof(ComputeItem, first_index))) + offsetof(GpuBufferObject, buffer));
        const u64 b = R<u64>(R<u64>(entry + offsetof(ComputeItem, buffers[0]) + 8ll * R<s32>(entry + offsetof(ComputeItem, second_index))) + offsetof(GpuBufferObject, buffer));
        ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
        W<u64>(ctx + offsetof(GraphicsContext, compute_shader_views[0]), R<u64>(a + offsetof(MappedBufferHolder, input_view)));
        W<u64>(ctx + offsetof(GraphicsContext, compute_shader_views[1]), R<u64>(b + offsetof(MappedBufferHolder, input_view)));
        W<u64>(ctx + offsetof(GraphicsContext, compute_constant_buffers[10]), R<u64>(R<u64>(R<u64>(entry + offsetof(ComputeItem, constant_holder)) + offsetof(ConstantHolder, block)) + offsetof(ConstantBlock, buffer)));
        const s32 count = R<s32>(entry + offsetof(ComputeItem, count));
        reinterpret_cast<DispatchFn>(Global(At::DispatchWithFence))(R<u64>(rd + offsetof(Binding::RenderDevice, context)), static_cast<u32>((count + 0xff) / 0x100), 1, 1);
    }
    ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
    W<u64>(ctx + offsetof(GraphicsContext, compute_constant_buffers[10]), 0);
    std::memset(reinterpret_cast<void*>(sp + offsetof(FrameStack, shared_block[0])), 0, sizeof(u64) * 7);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, compute_write_views[3])), 0, sizeof(u64) * 4);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, compute_write_views)), 0, sizeof(u64) * 4);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, compute_shader_views)), 0, 0x10);
    list_frames.fetch_add(1, std::memory_order_relaxed);
    list_entries.fetch_add(entries, std::memory_order_relaxed);
    return Global(At::ComputeListEnd);
}

u64 PS4_SYSV_ABI ShadowAtlas(GuestHooks::MidContext* c) {
    const u64 rd = c->r8, sp = c->rsp;
    const u64 main = R<u64>(sp + offsetof(FrameStack, main_view)), frame_data = R<u64>(sp + offsetof(FrameStack, frame_data));
    NativeRenderScene::PostBeforeShadows(rd, main, (R<u8>(sp + offsetof(FrameStack, targets_ready)) ^ 1u) & 0xff);
    std::memset(reinterpret_cast<void*>(rd + offsetof(Binding::RenderDevice, shadowed_light_ids)), 0, 0x10);
    const u32 count = R<u8>(main + offsetof(RenderView, shadowed_light_count));
    W<u32>(rd + offsetof(Binding::RenderDevice, shadowed_light_count), count);
    const u64 used = sp + offsetof(FrameStack, display_attributes[0]); // the free-slot table of this frame (4 x u32)
    std::memset(reinterpret_cast<void*>(used), 0, 0x10);
    u32 mask = 0;
    const float one = R<float>(Global(At::ConstOne)), half = R<float>(Global(At::ConstHalf));
    for (u32 k = 0; k < R<u32>(rd + offsetof(Binding::RenderDevice, shadowed_light_count)); ++k) {
        const u32 index = R<u8>(main + offsetof(RenderView, light_view_index[0]) + k);
        const u64 entry = rd + offsetof(Binding::RenderDevice, shadowed_lights) + sizeof(ShadowedLight) * index;
        const u32 cached_slot = R<u32>(entry + offsetof(ShadowedLight, atlas_slot));
        if (cached_slot != 0xffffffffu) {
            W<u32>(used + 4ull * cached_slot, 1);
            atlas_cached_views.fetch_add(1, std::memory_order_relaxed);
        } else {
            u32 slot = 0;
            while (slot < 4 && R<u32>(used + 4ull * slot) != 0) {
                ++slot;
            }
            if (slot == 4) {
                atlas_full.fetch_add(1, std::memory_order_relaxed);
            } else {
                const u64 view = R<u64>(entry);
                W<u32>(used + 4ull * slot, 1);
                const u64 data = R<u64>(view + offsetof(RenderView, lights.data));
                const u32 data_flags = R<u32>(data);
                W<u32>(entry + offsetof(ShadowedLight, atlas_slot), slot);
                u64 ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
                if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(rd + offsetof(Binding::RenderDevice, rasterizer_states[0]))) {
                    W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), R<u64>(rd + offsetof(Binding::RenderDevice, rasterizer_states[0])));
                    W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
                }
                W<u64>(ctx + offsetof(GraphicsContext, blend_state), R<u64>(rd + offsetof(Binding::RenderDevice, blend_states[7])));
                std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, blend_factors)), reinterpret_cast<const void*>(Global(At::BlendFactors)), 0x10);
                W<u32>(ctx + offsetof(GraphicsContext, sample_mask), 0xffffffffu);
                W<u8>(ctx + offsetof(GraphicsContext, blend_changed), 1);
                W<u64>(ctx + offsetof(GraphicsContext, depth_stencil_state), R<u64>(rd + offsetof(Binding::RenderDevice, depth_stencil_states[0])));
                W<u32>(ctx + offsetof(GraphicsContext, stencil_reference), 0);
                W<u8>(ctx + offsetof(GraphicsContext, depth_stencil_changed), 1);
                const float size = static_cast<float>(R<u32>(rd + offsetof(Binding::RenderDevice, small_targets[1].shadow_map_size)));
                const float shrunk = size / R<float>(data + offsetof(LightVolume, shadow_shrink));
                const float offset = (size - shrunk) * half;
                Viewport(ctx, offset, offset, shrunk, shrunk);
                if ((R<u32>(view + offsetof(RenderView, view_flags)) & 0x100) == 0) {
                    const u64 dsv = R<u64>(rd + offsetof(Binding::RenderDevice, shadow_slot_views[0]) + 8ull * slot);
                    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_count)), 0, TargetListSize);
                    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
                    W<u64>(ctx + offsetof(GraphicsContext, depth_view), dsv);
                    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
                    reinterpret_cast<ClearDepthFn>(Global(At::ClearDepthStencil))(R<u64>(rd + offsetof(Binding::RenderDevice, context)), dsv, 1, 0, one);
                    if (R<u32>(view + offsetof(RenderView, draw_lists[0].count)) != 0) {
                        reinterpret_cast<ViewConstantsFn>(Global(At::ViewConstants))(rd + offsetof(Binding::RenderDevice, frame_constants), R<u64>(rd + offsetof(Binding::RenderDevice, context)), view, 0, R<float>(data + offsetof(LightVolume, lod_value)));
                        const u64 pass = sp + offsetof(FrameStack, shared_block[0]);
                        W<u64>(pass + offsetof(DrawListPass, list), view + offsetof(RenderView, draw_lists));
                        W<u32>(pass + offsetof(DrawListPass, kind), slot + 1);
                        W<u8>(pass + offsetof(DrawListPass, is_cached), 0);
                        W<u8>(pass + offsetof(DrawListPass, shadow_only), 0);
                        W<u32>(pass + offsetof(DrawListPass, first_draw), 3);
                        W<u8>(pass + offsetof(DrawListPass, skip_state), 0);
                        W<u32>(pass + offsetof(DrawListPass, shadow_mask), 0);
                        W<u8>(pass + offsetof(DrawListPass, keep_order), 0);
                        W<u8>(pass + offsetof(DrawListPass, is_reversed), R<s16>(data) < 0 ? 1 : 0);
                        W<u32>(pass + offsetof(DrawListPass, mode), 3);
                        W<u64>(pass + offsetof(DrawListPass, view), view);
                        reinterpret_cast<Call2>(Global(At::DrawZPass))(rd, pass);
                        atlas_zpasses.fetch_add(1, std::memory_order_relaxed);
                    }
                    reinterpret_cast<Call2>(Global(At::DecompressDepth))(R<u64>(rd + offsetof(Binding::RenderDevice, context)), R<u64>(dsv + offsetof(GraphicsView, texture)));
                }
                if ((data_flags & 0x400) != 0) {
                    mask |= 1u << slot;
                }
                const float scale = R<float>(data + offsetof(LightVolume, shadow_shrink));
                if (scale > one) {
                    ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
                    const u32 size_u = R<u32>(rd + offsetof(Binding::RenderDevice, small_targets[1].shadow_map_size));
                    Viewport(ctx, 0.0f, 0.0f, static_cast<float>(size_u), static_cast<float>(size_u));
                    const float inv = one / scale;
                    const float pixel = one / static_cast<float>(size_u);
                    const float h = inv * half;
                    const u64 shader = R<u64>(rd + offsetof(Binding::RenderDevice, vertex_shaders[48].shader));
                    if (R<u64>(ctx + offsetof(GraphicsContext, vertex_shader)) != shader) {
                        ReleaseRef(R<u64>(ctx + offsetof(GraphicsContext, vertex_shader)));
                        W<u64>(ctx + offsetof(GraphicsContext, vertex_shader), shader);
                        if (shader != 0) {
                            std::atomic_ref<s64>(*reinterpret_cast<s64*>(shader + offsetof(GraphicsObject, references))).fetch_add(1);
                        }
                        W<u8>(ctx + offsetof(GraphicsContext, changed_shaders), R<u8>(ctx + offsetof(GraphicsContext, changed_shaders)) | 1);
                        ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
                    }
                    const float a = half - h;
                    const float hp = pixel * half;
                    if (const u64 other = R<u64>(ctx + offsetof(GraphicsContext, pixel_shader)); other != 0) {
                        ReleaseRef(other);
                        W<u64>(ctx + offsetof(GraphicsContext, pixel_shader), 0);
                        W<u8>(ctx + offsetof(GraphicsContext, changed_shaders), R<u8>(ctx + offsetof(GraphicsContext, changed_shaders)) | 2);
                        ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
                    }
                    const float span = inv - pixel;
                    const float start = hp + a;
                    const float p4 = pixel * R<float>(Global(At::ConstFour));
                    const float p8 = pixel * R<float>(Global(At::ConstEight));
                    Topology(ctx, 5);
                    const float e = start + span, b = start - p4, cc = span + p8;
                    W<float>(sp + offsetof(FrameStack, shared_words[4]), p4);
                    W<float>(sp + offsetof(FrameStack, shared_words[0]), e);
                    W<float>(sp + offsetof(FrameStack, shared_words[2]), b);
                    W<float>(sp + offsetof(FrameStack, shared_words[6]), cc);
                    BorderQuad(rd, b, b, cc, p4);
                    BorderQuad(rd, b, e, cc, p4);
                    BorderQuad(rd, b, b, p4, cc);
                    BorderQuad(rd, e, b, p4, cc);
                    ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
                    Topology(ctx, 4);
                    W<u64>(ctx + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(Binding::RenderDevice, colour_constant_buffer)));
                    W<u64>(ctx + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(rd + offsetof(Binding::RenderDevice, colour_constant_buffer)));
                    atlas_border_quads.fetch_add(4, std::memory_order_relaxed);
                }
                atlas_new_views.fetch_add(1, std::memory_order_relaxed);
            }
        }
        W<u32>(rd + offsetof(Binding::RenderDevice, shadowed_light_ids[0]) + 4ull * k, index);
    }
    const u32 final_count = R<u32>(rd + offsetof(Binding::RenderDevice, shadowed_light_count));
    if (R<u8>(main + offsetof(RenderView, cascade_count)) != 0 && (R<u32>(R<u64>(main + offsetof(RenderView, cascade_views[0])) + offsetof(RenderView, view_flags)) & 0x2000) != 0) {
        mask |= 1u << (final_count & 31);
    }
    c->r8 = rd;
    c->r14 = main;
    c->rsi = frame_data;
    c->r12 = mask;
    atlas_frames.fetch_add(1, std::memory_order_relaxed);
    // RenderFrame's tail (up to RenderFrameEnd): the shadow mask stored, then RenderScene (RenderSceneCall, A6b) with the render device,
    // FrameData, the main view and "not the first-frame rebuild" (rsp + 0x3c low byte, inverted).
    W<u32>(rd + offsetof(Binding::RenderDevice, shadow_slot_mask), mask);
    const u32 rebuild_flag = (R<u8>(c->rsp + offsetof(FrameStack, targets_ready)) ^ 1u) & 0xff;
    const bool twin = Core::TestDelay::Twin();
    const bool extras = !twin && Core::TestDelay::ExtraFrames() != 0;
    NativeRenderScene::SetDeferConsume(twin || extras); // decoupling stage 1: the tick's consumed lists are released by its last image only
    NativeRenderScene::SetCollectConsume(extras);      // prototype: kept, released after the tick's extra frames (ExtraFrames)
    if (extras) {
        x_rd = rd, x_fd = frame_data, x_main = main, x_flag = rebuild_flag, x_release_pending = true;
        // the main view's record in the frame data (view slots at + 0x5d0, 0xa60 each): its camera this tick, for the extra frames' extrapolation
        x_main_ok = main >= frame_data + offsetof(FrameData, views) && (main - frame_data - offsetof(FrameData, views)) % sizeof(RenderView) == 0 && R<u64>(main + offsetof(RenderView, output)) != 0 && R<u64>(main + offsetof(RenderView, camera)) != 0;
        x_main_current = x_main_ok && R<u64>(frame_data + offsetof(FrameData, current_view)) == main;
        if (x_main_ok) {
            x_cam_prev = x_cam_cur;
            std::memcpy(x_cam_cur.m, reinterpret_cast<const void*>(main + offsetof(RenderView, camera_matrix)), 64);
            std::memcpy(x_cam_cur.p, reinterpret_cast<const void*>(main + offsetof(RenderView, plain_projection[0xc])), 16);
            x_cam_cur.ns = XNowNs();
            x_cam_cur.valid = std::fabs(x_cam_cur.m[15] - 1.0f) < 1e-3f; // an affine camera matrix only
        } else {
            x_cam_cur.valid = false;
        }
    }
    Core::TestDelay::TwinImage(twin ? 0u : ~0u);
    Core::TestDelay::XtickBegin(frame_data); // stage 2 cross-tick probe
    Core::Device::Stream().TestTickCopy();         // stage 2 bound: a copy per tick of the tick outputs images read (test only, off)
    Core::TestDelay::XtickScene(true);
    Core::TestDelay::XCensusKind(extras ? 0 : -1);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::RenderSceneCall))(rd, frame_data, main, rebuild_flag);
    Core::TestDelay::XCensusKind(-1);
    Core::TestDelay::NoteImage();
    NativeRenderScene::SetDeferConsume(false);
    NativeRenderScene::SetCollectConsume(false);
    // redesign twin bound (test only, /test_delay?twin=1): the scene of this same simulation state rendered a second time (RenderScene only: RenderFrame's
    // per-frame updates A4a-k, BeginRecording's queries and the flip stay once). Measures whether the render path (render thread, recorders, GPU) can
    // produce images faster than the coupled cadence: images a second = 2 x presents. Visual history (temporal resolve, fog, GPU particles) runs twice.
    if (twin) [[unlikely]] {
        NativeRenderScene::SetExtraImage(true);
        Core::TestDelay::TwinImage(1);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::RenderSceneCall))(rd, frame_data, main, rebuild_flag);
        NativeRenderScene::SetExtraImage(false);
        Core::TestDelay::TwinImage(~0u);
        Core::TestDelay::NoteTwin();
        Core::TestDelay::NoteImage();
    }
    Core::TestDelay::XtickScene(false);
    Core::TestDelay::XtickEnd();
    tail_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::RenderFrameEnd);
}

u64 PS4_SYSV_ABI ExtraFrames(GuestHooks::MidContext* c) {
    const auto finish = [] {
        if (x_release_pending) {
            NativeRenderScene::ReleaseCollected();
            x_release_pending = false;
        }
        x_fd = 0;
    };
    const u32 max = Core::TestDelay::ExtraFrames();
    if (max == 0 || x_fd == 0 || c->r14 != x_fd || c->r15 == 0) {
        finish();
        return 0;
    }
    const u64 device = c->r15;
    u32 done = 0;
    while (done < max && R<u64>(Global(At::RequestSlot)) == 0) {
        if (Core::NativePresenter::Pending() > 1) { // the presenter is behind: no frame piles up
            x_presenter_waits.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
            continue;
        }
        const u64 chain = R<u64>(device + offsetof(Binding::RenderDevice, swap_chain));
        const u64 context = chain != 0 ? R<u64>(chain + offsetof(SwapChain, contexts[0]) + 8ull * R<u32>(chain + offsetof(SwapChain, context_index))) : 0;
        if (context == 0) {
            break;
        }
        // SubmitAndFlip's BeginFrame already rotated the swap chain to the next context (chain + 0x38, ring of 3); RenderScene picks per-context
        // objects through it (the async context of the first post stage, swap chain + 0x78 [+ 0x38], ...), so the extra frame runs with the tick's context index
        // again (2026-12-02: without it every extra frame lost the haze, +18 % brighter) and draws into the tick's back buffer, the one shown here
        const u32 chain_idx_now = R<u32>(chain + offsetof(SwapChain, context_index));
        const u32 tick_idx = (chain_idx_now + 2) % 3;
        const u64 tick_context = R<u64>(chain + offsetof(SwapChain, contexts[0]) + 8ull * tick_idx);
        if (tick_context == 0) {
            break;
        }
        W<u32>(chain + offsetof(SwapChain, context_index), tick_idx);
        const s32 index = static_cast<s32>(R<u32>(tick_context + offsetof(GraphicsContext, back_buffer_index)));
        // the camera moved on: the main view rebuilt from the camera extrapolated to now (last two ticks), restored after the frame
        alignas(16) static u8 saved_rec[sizeof(RenderView)];
        alignas(16) static u8 saved_block[sizeof(FogBlockData)];
        bool refilled = false;
        if (XCamOn() && x_main_ok && x_cam_cur.valid && x_cam_prev.valid && x_cam_cur.ns > x_cam_prev.ns) {
            const float tick = static_cast<float>(x_cam_cur.ns - x_cam_prev.ns);
            const float f = std::clamp(static_cast<float>(XNowNs() - x_cam_cur.ns) / tick, 0.0f, 1.0f);
            float m[16], p[4];
            bool cut = false;
            for (int k = 0; k < 16; ++k) {
                const float d = x_cam_cur.m[k] - x_cam_prev.m[k];
                if (k < 12 && k % 4 != 3) {
                    cut |= std::fabs(d) > 0.35f; // a rotation jump (camera cut): no extrapolation
                }
                m[k] = x_cam_cur.m[k] + f * d;
            }
            const auto len3 = [](const float* a) { return std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); };
            const float dr[3] = {x_cam_cur.m[12] - x_cam_prev.m[12], x_cam_cur.m[13] - x_cam_prev.m[13], x_cam_cur.m[14] - x_cam_prev.m[14]};
            const float dc[3] = {x_cam_cur.m[3] - x_cam_prev.m[3], x_cam_cur.m[7] - x_cam_prev.m[7], x_cam_cur.m[11] - x_cam_prev.m[11]};
            cut |= len3(dr) > 3.0f || len3(dc) > 3.0f; // a position jump
            for (int k = 0; k < 4; ++k) {
                p[k] = x_cam_cur.p[k] + f * (x_cam_cur.p[k] - x_cam_prev.p[k]);
            }
            if (cut) {
                x_cam_cuts.fetch_add(1, std::memory_order_relaxed);
            } else {
                // the rotation part back to orthonormal rows (Gram-Schmidt), each row at its length this tick
                float* r0 = m;
                float* r1 = m + 4;
                float* r2 = m + 8;
                const float l0 = len3(x_cam_cur.m), l1 = len3(x_cam_cur.m + 4), l2 = len3(x_cam_cur.m + 8);
                const float n0 = len3(r0);
                if (n0 > 1e-6f && l0 > 1e-6f && l1 > 1e-6f && l2 > 1e-6f) {
                    const float u0[3] = {r0[0] / n0, r0[1] / n0, r0[2] / n0};
                    const float d01 = u0[0] * r1[0] + u0[1] * r1[1] + u0[2] * r1[2];
                    float u1[3] = {r1[0] - d01 * u0[0], r1[1] - d01 * u0[1], r1[2] - d01 * u0[2]};
                    const float n1 = len3(u1);
                    if (n1 > 1e-6f) {
                        u1[0] /= n1, u1[1] /= n1, u1[2] /= n1;
                        float u2[3] = {u0[1] * u1[2] - u0[2] * u1[1], u0[2] * u1[0] - u0[0] * u1[2], u0[0] * u1[1] - u0[1] * u1[0]};
                        if (u2[0] * x_cam_cur.m[8] + u2[1] * x_cam_cur.m[9] + u2[2] * x_cam_cur.m[10] < 0.f) { // the tick's handedness
                            u2[0] = -u2[0], u2[1] = -u2[1], u2[2] = -u2[2];
                        }
                        for (int k = 0; k < 3; ++k) {
                            r0[k] = u0[k] * l0, r1[k] = u1[k] * l1, r2[k] = u2[k] * l2;
                        }
                    }
                }
                std::memcpy(saved_rec, reinterpret_cast<const void*>(x_main), sizeof(saved_rec));
                if (x_main_current) {
                    std::memcpy(saved_block, reinterpret_cast<const void*>(R<u64>(x_fd + offsetof(FrameData, view_values))), sizeof(saved_block));
                }
                refilled = NativeSceneDraw::RefillView(x_fd, x_main, m, p, x_main_current);
                if (refilled) {
                    x_cam_refills.fetch_add(1, std::memory_order_relaxed);
                    x_cam_frac_milli.fetch_add(static_cast<u64>(f * 1000.0f), std::memory_order_relaxed);
                }
            }
        } else if (XCamOn()) {
            x_cam_no_view.fetch_add(1, std::memory_order_relaxed);
        }
        // the objects: their constant blocks hold the tick's camera (model x view, x projection): made again from the main view as it is now (refilled above), and
        // with TLG_EXTRA_FRAMES_OBJECTS=2 each model matrix moved on by the same fraction of a tick; put back with the view after the recorders
        static std::vector<NativeSceneDraw::SavedBlock> saved_objects;
        if (Core::TestDelay::ExtraObjects() != 0 && x_main_ok) {
            float of = 0.0f;
            if (x_cam_cur.ns != 0 && x_cam_prev.ns != 0 && x_cam_cur.ns > x_cam_prev.ns) {
                of = std::clamp(static_cast<float>(XNowNs() - x_cam_cur.ns) / static_cast<float>(x_cam_cur.ns - x_cam_prev.ns), 0.0f, 1.0f);
            }
            const u32 made = NativeSceneDraw::RefillObjects(x_fd, x_main, of, Core::TestDelay::ExtraObjects() >= 2, saved_objects);
            (made != 0 ? x_obj_runs : x_obj_none).fetch_add(1, std::memory_order_relaxed);
            x_obj_blocks.fetch_add(made, std::memory_order_relaxed);
        }
        NativeRenderScene::SetExtraImage(true);
        NativeRenderScene::SetDeferConsume(true);
        Core::TestDelay::XCensusKind(1);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::RenderSceneCall))(x_rd, x_fd, x_main, x_flag);
        Core::TestDelay::XCensusKind(-1);
        W<u32>(chain + offsetof(SwapChain, context_index), chain_idx_now); // the next frame's context again
        NativeRenderScene::SetDeferConsume(false);
        NativeRenderScene::SetExtraImage(false);
        const auto restore = [&] { // the tick's own view back (the frame data stays the tick's)
            NativeSceneDraw::RestoreObjects(saved_objects);
            if (refilled) {
                std::memcpy(reinterpret_cast<void*>(x_main), saved_rec, sizeof(saved_rec));
                if (x_main_current) {
                    std::memcpy(reinterpret_cast<void*>(R<u64>(x_fd + offsetof(FrameData, view_values))), saved_block, sizeof(saved_block));
                }
                refilled = false;
            }
        };
        if (Core::TestDelay::ExtraStill() == 2) {
            restore();
        }
        Core::TestDelay::NoteImage();
        (void)Device::Route(
            Device::Call::Submit, [&] { return Device::Current().Submit(Device::GraphicsQueue, 0); });
        Core::Device::Stream().WaitRecorded();
        restore(); // after the recorders: they read the view's guest memory when they record
        if (Core::Device::Screen().ShowAgain(index)) {
            x_presents.fetch_add(1, std::memory_order_relaxed);
        } else {
            x_present_failed.fetch_add(1, std::memory_order_relaxed);
        }
        x_last_index.store(index, std::memory_order_relaxed);
        ++done;
    }
    (done == 0 ? x_gaps_empty : x_gaps_used).fetch_add(1, std::memory_order_relaxed);
    finish();
    return 0;
}

u64 PS4_SYSV_ABI AutoExposure(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, rd = R<u64>(sp + offsetof(FrameStack, render_device)), world = c->rcx;
    const u32 flags = static_cast<u32>(c->r13);
    u64 entity = 0;
    if (world != 0) {
        const u64 e = R<u64>(Global(At::NameObjects) + sizeof(NameEntry) * R<u32>(Global(At::EnvClassId)));
        if (e != 0 && ((R<u16>(e + offsetof(SceneNode, state_bits)) & 4) != 0 || NativeGuest::ThreadLoads(R<u64>(sp + offsetof(FrameStack, thread_block)))) && R<u64>(e + offsetof(SceneNode, class_record)) == world) {
            entity = e;
        }
    }
    if (entity == 0) {
        exposure_no_entity.fetch_add(1, std::memory_order_relaxed);
        return 0; // the engine's code (it writes through the null entity: never seen)
    }
    W<u64>(sp + offsetof(FrameStack, shared_words[6]), entity);
    const u64 env = reinterpret_cast<EnvFn>(Global(At::DefaultEnvTexture))(rd, R<u64>(R<u64>(sp + offsetof(FrameStack, shared_words[8]))));
    const u64 holder = R<u64>(env + offsetof(TileTargets, post));
    const u64 ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
    const u64 staging = R<u64>(holder + offsetof(PostTargets, exposure.staging_copy));
    reinterpret_cast<CopyFn>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, copy_buffer)))(ctx, staging, R<u64>(holder));
    u32 value;
    if (reinterpret_cast<MapReadFn>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, map_for_reading)))(ctx, staging, 0, 1, 0, sp + offsetof(FrameStack, shared_block[0])) >= 0) {
        const u64 data = R<u64>(sp + offsetof(FrameStack, shared_block[0]));
        const u32 pitch = R<u32>(sp + offsetof(FrameStack, shared_block[1]));
        float sum = 0.0f;
        for (u32 row = 0, offset = 0; row < 16; ++row, offset += pitch) {
            const u64 at = data + (offset & 0xfffffffcu);
            for (u32 i = 0; i < 16; ++i) {
                sum += R<float>(at + 4 * i);
            }
        }
        W<float>(sp + offsetof(FrameStack, shared_words[8]), sum);
        reinterpret_cast<UnmapFn>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, unmap)))(ctx, staging, 0);
        const float exposure = sum * R<float>(Global(At::ExposureScale));
        float result = 1.0f;
        if (R<float>(Global(At::ConstOne)) > exposure) {
            result = exposure;
        }
        if (0.0f > exposure) {
            result = 0.0f;
        }
        std::memcpy(&value, &result, 4);
        W<u32>(holder + offsetof(PostTargets, exposure.exposure), value);
    } else {
        value = R<u32>(holder + offsetof(PostTargets, exposure.exposure));
        exposure_map_failed.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(entity + offsetof(EnvironmentObject, exposure), value);
    u32 keep = R<u32>(sp + offsetof(FrameStack, targets_ready));
    if ((flags & 2) == 0) {
        keep &= ~0xffu; // the low byte AND (flags bit 1)
    }
    W<u32>(sp + offsetof(FrameStack, targets_ready), keep);
    std::memset(c->ymm[0], 0, sizeof(c->ymm[0]));
    std::memcpy(c->ymm[0], &value, 4);
    c->r12 = flags & 1;
    c->r13 = flags & 2;
    c->rbx = ctx;
    c->r14 = 0;
    c->r15 = holder;
    exposure_last.store(value, std::memory_order_relaxed);
    exposure_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(At::AutoExposureEnd);
}

u64 PS4_SYSV_ABI RenderJobs(GuestHooks::MidContext* c) {
    const u64 sp = c->rsp, rd = R<u64>(sp + offsetof(FrameStack, render_device)), frame_data = R<u64>(sp + offsetof(FrameStack, frame_data));
    const u64 owner = R<u64>(c->rax + offsetof(GameApp, modifier_manager));
    const u64 swap = R<u64>(rd + offsetof(Binding::RenderDevice, swap_chain));
    const u64 async_ctx = R<u64>(swap + offsetof(SwapChain, async_contexts[0]) + 8ull * R<u32>(swap + offsetof(SwapChain, context_index)));
    const u64 graphics_ctx = R<u64>(rd + offsetof(Binding::RenderDevice, context));
    SpinLock lock{owner + offsetof(ModifierManager, modifiers.objects.lock)};
    u64 counts[2]{};
    for (const u32 kind : {1u, 0u}) {
        const u64 context = kind == 1 ? async_ctx : graphics_ctx;
        lock.Take();
        const u64 list = R<u64>(owner + offsetof(ModifierManager, modifiers.objects.data));
        const u32 count = R<u32>(owner + offsetof(ModifierManager, modifiers.objects.count));
        for (u32 i = 0; i < count; ++i) {
            const u64 job = R<u64>(list + 8ull * i);
            if (R<u32>(job + offsetof(RenderJob, queue_kind)) == kind) {
                reinterpret_cast<JobFn>(NativeGuest::Vcall(job, offsetof(RenderJobFunctions, run)))(job, context, frame_data);
                ++counts[kind];
            }
        }
        lock.Give();
    }
    c->r12 = graphics_ctx;
    c->r14 = 0;
    c->r15 = owner;
    job_frames.fetch_add(1, std::memory_order_relaxed);
    jobs_async.fetch_add(counts[1], std::memory_order_relaxed);
    jobs_graphics.fetch_add(counts[0], std::memory_order_relaxed);
    return Global(At::RenderJobsEnd);
}

u64 PS4_SYSV_ABI SecondaryViews(GuestHooks::MidContext* c) {
    const u64 rd = c->r14, sp = c->rsp;
    const u32 count = R<u32>(sp + offsetof(FrameStack, secondary_count));
    W<u32>(rd + offsetof(Binding::RenderDevice, decal_vertex_count), 0);
    if (count != 0) {
        const s32 mapped = reinterpret_cast<MapFn>(Global(At::DeviceContextMap))(R<u64>(rd + offsetof(Binding::RenderDevice, context)), R<u64>(rd + offsetof(Binding::RenderDevice, light_volume_vertices)), 0, 4, 0, 0, sp + offsetof(FrameStack, shared_block[0]));
        const u64 data = mapped >= 0 ? R<u64>(sp + offsetof(FrameStack, shared_block[0])) : 0;
        if (mapped < 0) {
            secondary_map_failed.fetch_add(1, std::memory_order_relaxed);
        }
        if (data != 0) {
            for (u32 i = 0; i < count; ++i) {
                const u64 view = R<u64>(sp + offsetof(FrameStack, secondary_views[0]) + 8ull * i);
                const u64 entry = rd + offsetof(Binding::RenderDevice, shadowed_lights) + sizeof(ShadowedLight) * i;
                W<u64>(entry, view);
                W<u32>(entry + offsetof(ShadowedLight, atlas_slot), 0xffffffffu);
                W<u32>(entry + offsetof(ShadowedLight, first_vertex), 0x24 * i);
                reinterpret_cast<Call2>(Global(At::ViewConstantsWriter))(data + sizeof(VolumeVertices) * i, R<u64>(view + offsetof(RenderView, lights.data)));
            }
            W<u32>(rd + offsetof(Binding::RenderDevice, decal_vertex_count), 0x24 * count);
            secondary_views.fetch_add(count, std::memory_order_relaxed);
        }
    }
    c->r8 = rd;
    secondary_frames.fetch_add(1, std::memory_order_relaxed);
    c->r12 = R<u32>(Global(At::FrameCounter)); // the engine's next instruction (SecondaryViewsEnd), then A4b's hook
    return Global(At::AfterSecondaryViewsEnd);
}

u64 PS4_SYSV_ABI MotionHistory(GuestHooks::MidContext* c) {
    Core::Device::NoteDrawingThread();
    const u64 rd = c->r8, frame_data = c->rbx, sp = c->rsp;
    W<u64>(sp + offsetof(FrameStack, render_device), rd); // the displaced instruction
    const u32 last_frame = static_cast<u32>(c->r12), frame = last_frame + 1;
    W<u32>(Global(At::FrameCounter), frame);
    const u32 views = R<u32>(frame_data + offsetof(FrameData, view_count));
    u64 moved = 0;
    // Nearly all of this loop is waiting for memory: batch, its parts, their objects. Each is fetched some batches ahead (a fetch of a wrong address does nothing; the words read
    // here early are read by the loop itself a moment later)
    const bool ahead = Core::Trims::On(Core::Trims::Ahead);
    const auto fetch = [](u64 address) { _mm_prefetch(reinterpret_cast<const char*>(address), _MM_HINT_T0); };
    for (u32 v = 0; v < views; ++v) {
        const u64 view = frame_data + sizeof(RenderView) * v;
        for (const u32 k : MotionLists) {
            const u64 list = view + offsetof(FrameData, views[0].draw_lists[0]) + sizeof(GameArray) * k;
            const u64 batches = R<u64>(list);
            const u32 count = R<u32>(list + offsetof(GameArray, count));
            for (u32 b = 0; b < count; ++b) {
                const u64 batch = R<u64>(batches + 8ull * b);
                if (ahead) {
                    if (b + 9 < count) {
                        fetch(R<u64>(batches + 8ull * (b + 9)) + offsetof(BatchHead, parts));
                    }
                    if (b + 6 < count) {
                        fetch(R<u64>(R<u64>(batches + 8ull * (b + 6)) + offsetof(BatchHead, parts)) + offsetof(InstanceRecord, part_data));
                    }
                    if (b + 3 < count) {
                        if (const u64 next = R<u64>(batches + 8ull * (b + 3)); R<u16>(next + offsetof(BatchHead, part_count)) != 0) {
                            fetch(R<u64>(R<u64>(next + offsetof(BatchHead, parts)) + offsetof(InstanceRecord, part_data)) + offsetof(TransformHistory, current_slot));
                        }
                    }
                }
                const u64 parts = R<u64>(batch + offsetof(BatchHead, parts));
                for (u32 i = 0; i < R<u16>(batch + offsetof(BatchHead, part_count)); ++i) {
                    const u64 obj = R<u64>(parts + sizeof(InstanceRecord) * i + offsetof(InstanceRecord, part_data));
                    if (obj == 0 || R<u32>(obj + offsetof(TransformHistory, frame)) == frame) {
                        continue;
                    }
                    if (R<u32>(obj + offsetof(TransformHistory, last_frame)) == last_frame - 1) {
                        W<u64>(obj + offsetof(TransformHistory, previous_slot), R<u64>(obj + offsetof(TransformHistory, last_slot)));
                    } else {
                        W<u32>(obj + offsetof(TransformHistory, previous_frame), 0);
                        W<u32>(obj + offsetof(TransformHistory, previous_slot), 0xffffffffu);
                    }
                    W<u64>(obj + offsetof(TransformHistory, last_slot), R<u32>(obj + offsetof(TransformHistory, frame)) == last_frame ? R<u64>(obj + offsetof(TransformHistory, current_slot)) : 0xffffffffull);
                    W<u32>(obj + offsetof(TransformHistory, frame), frame);
                    W<u32>(obj + offsetof(TransformHistory, current_slot), 0xffffffffu);
                    ++moved;
                }
            }
        }
    }
    c->r11 = frame;
    motion_frames.fetch_add(1, std::memory_order_relaxed);
    motion_objects.fetch_add(moved, std::memory_order_relaxed);
    return Global(At::MotionHistoryEnd);
}

nlohmann::json Report() {
    return {{"legacy", false},
            {"a4a_light_records", {{"frames", light_frames.load()}, {"records", light_records.load()}, {"map_failed", light_map_failed.load()}}},
            {"a4b_motion_history", {{"frames", motion_frames.load()}, {"objects_moved", motion_objects.load()}}},
            {"a4k_query_results", {{"frames", query_frames.load()}, {"results", query_results.load()}, {"visible", query_visible.load()}, {"getdata_waits", query_waits.load()},
                                   {"delayed_releases", released_objects_rf.load()}}},
            {"a4j_env_ping_pong", {{"frames", env_frames.load()}}},
            {"a4i_compute_list", {{"frames", list_frames.load()}, {"entries", list_entries.load()}, {"engine_frames", list_engine_frames.load()},
                                  {"missing_texture", list_missing_texture.load()}}},
            {"a4h_shadow_atlas", {{"frames", atlas_frames.load()}, {"new_views", atlas_new_views.load()}, {"cached_views", atlas_cached_views.load()},
                                  {"z_passes", atlas_zpasses.load()}, {"border_quads", atlas_border_quads.load()}, {"atlas_full", atlas_full.load()}}},
            {"a4g_auto_exposure", {{"frames", exposure_frames.load()}, {"map_failed", exposure_map_failed.load()}, {"no_entity", exposure_no_entity.load()},
                                   {"last_value", [] { const u32 v = exposure_last.load(); float f; std::memcpy(&f, &v, 4); return f; }()}}},
            {"a4f_render_jobs", {{"frames", job_frames.load()}, {"async", jobs_async.load()}, {"graphics", jobs_graphics.load()}}},
            {"a4e_view_scan", {{"frames", scan_frames.load()}, {"without_main_view", scan_without_main.load()}, {"secondary_views", scan_secondary.load()},
                               {"resolution_changes", scan_resolution_changes.load()}}},
            {"a4d_dynamic_resources", {{"frames", dynamic_frames.load()}, {"updates", dynamic_updates.load()}, {"counted", dynamic_counted.load()}, {"bytes", dynamic_bytes.load()}, {"as_the_last_time", dynamic_same.load()}, {"as_the_last_time_bytes", dynamic_same_bytes.load()}}},
            {"a4c_secondary_views", {{"frames", secondary_frames.load()}, {"views", secondary_views.load()}, {"map_failed", secondary_map_failed.load()}}},
            {"rest_dynamic_textures", {{"frames", dyntex_frames.load()}, {"filled", dyntex_filled.load()}, {"dropped", dyntex_dropped.load()}}},
            {"rest_targets", {{"frames", target_frames.load()}, {"rebuilds", target_rebuilds.load()}, {"display_mode", target_display_mode.load()},
                              {"display_failed", target_display_failed.load()}, {"env_missing", env_missing.load()}}},
            {"rest_labels", {{"before_jobs", label_a.load()}, {"after_exposure", label_b.load()}, {"instance_runs", instance_runs.load()}}},
            {"rest_tail_render_scene", tail_frames.load()},
            {"extra_frames", {{"presents", x_presents.load()}, {"present_failed", x_present_failed.load()}, {"gaps_used", x_gaps_used.load()}, {"gaps_empty", x_gaps_empty.load()}, {"presenter_waits", x_presenter_waits.load()}, {"last_index", x_last_index.load()}, {"camera_refills", x_cam_refills.load()}, {"camera_cuts", x_cam_cuts.load()}, {"camera_no_view", x_cam_no_view.load()}, {"camera_frac_milli_sum", x_cam_frac_milli.load()}, {"object_refill_frames", x_obj_runs.load()}, {"object_blocks", x_obj_blocks.load()}, {"object_none", x_obj_none.load()}}}};
}

} // namespace Core::NativeRenderFrame
