// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

/// The native back end's device layer. The engine renders through a Direct3D 11 style
/// device layer (`JsDevice`, `JsDeviceContext`); every object it creates (buffers, textures, the four kinds of views) carries a unique 64 bit id (+0x10,
/// never reused) and its Direct3D 11 description. This table holds those objects by id, filled from the creation hooks, so the back end can find what
/// a draw binds by what it is instead of by its PS4 address.
namespace Core::NativeDevice {

enum class Kind : u8 {
    Unknown = 0,
    Buffer,
    Texture1D,
    Texture2D,
    Texture3D,
    ShaderResourceView,
    UnorderedAccessView,
    RenderTargetView,
    DepthStencilView,
};

struct Object {
    u64 id{};
    u64 object{};     ///< the engine object (guest pointer); valid while `alive`
    Kind kind{};
    bool alive{};
    u32 usage{}, bind{}, misc{}, format{};
    u32 cpu_access{}; ///< D3D11 CPUAccessFlags (0x10000 write, 0x20000 read)
    u32 width{}, height{}, depth{}, mips{}, layers{};
    u32 samples{1};   ///< of a 2D texture
    VAddr address{};  ///< resources: the memory (+0x30); views: the memory of their resource
    u64 bytes{};      ///< resources: the size of the memory (+0x38 for textures, ByteWidth for buffers)
    u64 resource_id{};    ///< views: the id of the resource they look at
    Kind resource_kind{}; ///< views: the kind of that resource
    u32 stride{};         ///< buffers: StructureByteStride
    bool has_tsharp{};    ///< texture views: `tsharp` is the T# the engine made for the view when it created it (shader resource view: object +0x58, unordered access view: +0x54)
    u32 tsharp[8]{};      ///< (the view creation copies the texture's T# and edits only the mip levels and the array range; later only the address refresh changes it: F4 notes, question a)
    bool has_desc{};      ///< views: `desc` holds the first dwords of the description the view was created with (D3D11 layout: format, dimension, then the range)
    u32 desc[8]{};
};

/// The resource object after its creation returned (buffers from `CreateBuffer`, textures from their initialization)
void NoteResource(u64 object);
/// A view object after its creation returned
void NoteView(Kind kind, u64 view_object, u64 desc = 0);
/// A texture after its initialization or creation returned. Without it the table learns a texture
/// only at its first view, so a texture that never gets a view (the copy-only textures) is unknown to it: no engine create or delete event, no hook-owned exclusion.
/// It is noted here, before its initial data is announced.
void NoteTextureCreated(u64 object);
/// `AddDelayDeleteObject`: the object leaves (its id is never used again)
void NoteDelete(u64 object);

/// The live object of an id, copied (false: unknown or deleted)
[[nodiscard]] bool Lookup(u64 id, Object& out);
/// The live shader resource views (`out`) and unordered access views (`out_uav`) (engine view objects) whose resource is engine object `resource_object`
void ViewsOf(u64 resource_object, std::vector<u64>& out, std::vector<u64>& out_uav);

/// E2: a Map of buffer `id` returned `address` (`size` bytes, `type` the Direct3D map type); the buffer's data is there until its next Map
/// B4 census: a color (`depth` false) or depth target the draw renders into, at `address` of `width` x `height`

/// Hook handlers (names in the hooks file: `native_view_srv`, `native_view_uav`, `native_view_rtv`, `native_view_dsv`, `native_delay_delete`)
u64 PS4_SYSV_ABI ViewCreatedSrv(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64 ret);
u64 PS4_SYSV_ABI ViewCreatedUav(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64 ret);
u64 PS4_SYSV_ABI ViewCreatedRtv(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64 ret);
u64 PS4_SYSV_ABI ViewCreatedDsv(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64 ret);
u64 PS4_SYSV_ABI DelayDelete(u64 object, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret);
/// native-v3-writers (`TLG_DEFER_FREE=K`, hook `GomallocFree`, handler `native_gomalloc_free`): the engine's memory free (heap, address) of its GPU heaps (garlic / onion) is held for K game
/// frames so the loader cannot reuse memory a frame in flight (raster thread, up to 2 frames behind) still reads; `DrainDeferredFrees` (called at the start of every frame) frees what is due.
u64 PS4_SYSV_ABI GomallocFree(u64 heap, u64 address, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret);
void DrainDeferredFrees();
/// Hook `GomallocAlloc` (`native_gomalloc_alloc`): the engine heap's allocation (heap, size, alignment, type). It remembers the block's size (for the held free) and, when the heap runs
/// dry while frees are held, releases them (the old loader gate wait is removed: the free hold keeps a block out of the heap until the raster thread is done with it).
u64 PS4_SYSV_ABI GomallocAlloc(u64 heap, u64 size, u64 alignment, u64 type, u64 a4, u64 a5, u64 ret);
/// Hook `GomallocStats` (HeapStats, `native_gomalloc_stats`, read only): the pool statistics the game reads (free bytes in out[0]). Records the figure, the bytes the free hold keeps back and how
/// often the figure is at or below the 0x11a00000 memory-pressure threshold of `PrepareMaterial`, with and without the held bytes (free_hold.pool_stats in /native).
u64 PS4_SYSV_ABI GomallocStats(u64 pool, u64 out, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret);
/// Read only probes (hooks `MaterialPressure` / `MaterialMove`, handlers `native_material_pressure` / `native_material_move`): how often the helpers of PrepareMaterial ran and did work.
u64 PS4_SYSV_ABI MaterialPressureProbe(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret);
u64 PS4_SYSV_ABI MaterialMoveProbe(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret);
/// The game's GPU heap free space (free_hold.guest_heap): total, largest free block, free blocks; sampled by A2 (native_scene_prep.cpp) every 64 frames.
void SampleGuestHeap();
/// Hook `B0_SwapChainBeginFrame` (`native_begin_frame_tick`): runs the original (the game's delete tick), then releases the held frees the raster thread is done with.
u64 PS4_SYSV_ABI BeginFrameTick(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret);

/// Mid hooks at +6 of the game's two clear functions (ctx, view, colour; ctx, view, flags, depth, stencil): our clear of the view, in the place of the function (names in the
/// hooks file: `b11_clear_rtv`, `b11_clear_dsv`)
u64 PS4_SYSV_ABI ClearRtvEnter(Core::GuestHooks::MidContext* c);
u64 PS4_SYSV_ABI ClearDsvEnter(Core::GuestHooks::MidContext* c);

} // namespace Core::NativeDevice
