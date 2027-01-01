// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <absl/container/btree_map.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <tuple>
#include <vector>

#include <fmt/format.h>

#include "base/log.h"
#include "base/folders.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/gpu_heap.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_state.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/render_device.h"
#include "arico/device/describe.h"
#include "arico/device/device.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/diag/switch_reader.h"
#include "base/threads.h"
#include "base/guest_memory.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/native_memory.h"
#include "arico/device/hook_calls.h"
#include "arico/device/long_lived_constants.h"
#include "arico/binding/game_image.h"
#include "arico/diag/native_log.h"
#include "arico/diag/native_invariant.h"
#include "arico/device/native_image_desc.h"
#include "arico/device/native_device.h"
#include "arico/device/work_counters.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/diag/native_debug_server.h"
#include "arico/tracker/native_vkb.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/device/native_sync.h"
#include "arico/device/native_frame_gate.h"
#include "arico/diag/native_tsharp_watch.h"

namespace Core::NativeDevice {

namespace At = Binding::At;

namespace {

using NativeDraw::GuestFunction6;
using NativeDraw::Rd;

std::shared_mutex table_mutex;
std::unordered_map<u64, Object> by_id;
std::unordered_map<u64, u64> id_by_object;
/// live resources by their memory: what the walks by address need, kept inline (the raster thread walks this for every announcement and upload; a hash
/// lookup per entry was the hottest code of the raster thread, 2026-10-30 profile)
struct AddrEntry {
    u64 id;
    VAddr end;
    Kind kind;
    u32 usage, cpu_access;
};
absl::btree_map<VAddr, AddrEntry> resource_by_address; // a B-tree: the walks by memory (BuffersIn, TexturesIn, ResourceAt) were a cache miss per level of a node tree

std::atomic<u64> resources_noted{0}, views_noted{0}, deletes_noted{0}, deletes_unknown{0}, bad_reads{0};
/// Textures at their creation
enum Tac : u32 {
    TacCreated,         ///< textures read after their creation returned
    TacBadRead,         ///< ... unreadable then
    TacAlreadyKnown,    ///< ... already in the table (the id seen before)
    TacInserted,        ///< real mode: noted in the table at creation
    TacLaterViewed,     ///< shadow: not in the table at creation, got a view later (the real mode notes them earlier)
    TacDeletedUnviewed, ///< shadow: deleted without ever getting a view (the real mode gives them an engine delete event)
    TacBufferOverlap,   ///< created over a live buffer's memory (the real mode excludes such a buffer from the hook-owned class)
    TacHookMember,      ///< ... over a hook-owned member
    TacReadDiffers,     ///< the creation read differs from the read at the first view (CREATION_READ_DIFFERS_MUST_BE_0; textures that are not dynamic)
    TacReadDiffersDyn,  ///< ... of a dynamic texture (its memory may move with a Map before its first view)
    TacReinit,          ///< The object was already in the table, alive, under another id (the engine initialized a live texture object again)
    TacCount_
};
std::array<std::atomic<u64>, TacCount_> tac{};
std::mutex tac_mutex;
std::unordered_map<u64, Object> tac_pending;       ///< shadow: id -> the creation read, until a view or the delete
std::unordered_map<u64, u64> tac_pending_by_object; ///< shadow: object -> id
/// AddDelayDeleteObject (native-v3-writers): the game's own delay (frames until the object is freed) by age of the object's stamp, and the extra delay TLG_DELETE_DELAY adds
std::atomic<u64> delay_by_age[6]{}, delay_added{0};
std::atomic<u64> deferred_count{0}, deferred_released{0}, deferred_forced{0}, deferred_max_pending{0};
std::array<std::atomic<u64>, 9> live_by_kind{};

/// A resource object's fields: id +0x10, memory +0x30, kind (high dword of +0x120), the
/// Direct3D 11 description at +0x180
bool ReadResourceObject(u64 object, Object& out) {
    if (object == 0) {
        return false;
    }
    out = {};
    out.object = object;
    out.id = Rd<u64>(object, offsetof(Binding::GraphicsTexture, id));
    out.address = Rd<u64>(object, offsetof(Binding::GraphicsTexture, memory));
    const u32 kind = static_cast<u32>(Rd<u64>(object, offsetof(Binding::GraphicsTexture, before_kind)) >> 32);
    const auto d = [&](u32 index) { return Rd<u32>(object, offsetof(Binding::GraphicsTexture, width) + index * 4); };
    switch (kind) {
    case 1: // ByteWidth, Usage, BindFlags, CPUAccessFlags, MiscFlags, StructureByteStride
        out.kind = Kind::Buffer;
        out.width = d(0), out.usage = d(1), out.bind = d(2), out.cpu_access = d(3), out.misc = d(4), out.stride = d(5);
        out.bytes = out.width;
        break;
    case 2: // Width, MipLevels, ArraySize, Format, Usage, BindFlags
        out.kind = Kind::Texture1D;
        out.width = d(0), out.height = 1, out.depth = 1, out.mips = d(1), out.layers = d(2), out.format = d(3), out.usage = d(4), out.bind = d(5), out.cpu_access = d(6);
        break;
    case 3: // Width, Height, MipLevels, ArraySize, Format, SampleCount, SampleQuality, Usage, BindFlags
        out.kind = Kind::Texture2D;
        out.width = d(0), out.height = d(1), out.depth = 1, out.mips = d(2), out.layers = d(3), out.format = d(4), out.usage = d(7), out.bind = d(8), out.cpu_access = d(9);
        out.samples = d(5);
        break;
    case 4: // Width, Height, Depth, MipLevels, Format, Usage, BindFlags
        out.kind = Kind::Texture3D;
        out.width = d(0), out.height = d(1), out.depth = d(2), out.mips = d(3), out.layers = 1, out.format = d(4), out.usage = d(5), out.bind = d(6), out.cpu_access = d(7);
        break;
    default:
        return false;
    }
    if (out.kind != Kind::Buffer) {
        out.bytes = Rd<u64>(object, offsetof(Binding::GraphicsTexture, memory_size));
    }
    out.alive = true;
    return out.id != 0;
}

void Insert(const Object& object) {
    std::unique_lock lock{table_mutex};
    if (const auto it = by_id.find(object.id); it != by_id.end()) {
        if (it->second.alive) {
            live_by_kind[static_cast<u32>(it->second.kind)].fetch_sub(1, std::memory_order_relaxed);
        }
        id_by_object.erase(it->second.object);
    }
    if (const auto old = by_id.find(object.id); old != by_id.end() && old->second.address != object.address) {
        if (const auto at = resource_by_address.find(old->second.address); at != resource_by_address.end() && at->second.id == object.id) {
            resource_by_address.erase(at);
        }
    }
    by_id[object.id] = object;
    id_by_object[object.object] = object.id;
    if (object.kind >= Kind::Buffer && object.kind <= Kind::Texture3D && object.address != 0) {
        const u64 bytes = object.kind == Kind::Buffer ? std::max<u64>(object.bytes, 1) : object.bytes;
        resource_by_address[object.address] = AddrEntry{object.id, object.address + bytes, object.kind, object.usage, object.cpu_access};
    }
    live_by_kind[static_cast<u32>(object.kind)].fetch_add(1, std::memory_order_relaxed);
}

/// The fields a creation read and a view-time read of the same texture must agree on
bool SameRead(const Object& a, const Object& b) {
    return a.id == b.id && a.object == b.object && a.kind == b.kind && a.address == b.address && a.bytes == b.bytes && a.width == b.width && a.height == b.height &&
           a.depth == b.depth && a.mips == b.mips && a.layers == b.layers && a.format == b.format && a.usage == b.usage && a.bind == b.bind && a.cpu_access == b.cpu_access;
}

template <Kind ViewKind>
u64 ViewCreated(const char* hook_name, u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5) {
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry(hook_name);
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0; // run the original in place
    }
    const u64 result = reinterpret_cast<GuestFunction6>(original)(resource, desc, out, a3, a4, a5);
    if (out != 0 && static_cast<u32>(result) == 0) {
        const u64 view = Rd<u64>(out);
        if (view != 0) {
            NoteView(ViewKind, view, desc);
        }
    }
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

} // namespace

void NoteResource(u64 object) {
    Object entry;
    if (!ReadResourceObject(object, entry)) {
        bad_reads.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    resources_noted.fetch_add(1, std::memory_order_relaxed);
    Insert(entry);
    if (entry.kind == Kind::Buffer) {
        const Core::Device::BufferDescription buffer = Core::Device::DescribeBuffer(entry);
        Core::Device::Route(Core::Device::Call::CreateBuffer, [&] { return Core::Device::Current().CreateBuffer(buffer); });
    }
}

void NoteView(Kind kind, u64 view_object, u64 desc) {
    if (view_object == 0) {
        return;
    }
    Object view;
    view.object = view_object;
    view.id = Rd<u64>(view_object, offsetof(Binding::GraphicsView, id));
    view.kind = kind;
    view.alive = true;
    Object resource;
    const u64 resource_object = Rd<u64>(view_object, offsetof(Binding::GraphicsView, texture));
    if (view.id == 0 || !ReadResourceObject(resource_object, resource)) {
        bad_reads.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    view.resource_id = resource.id;
    view.resource_kind = resource.kind;
    if (desc != 0) {
        view.has_desc = true;
        std::memcpy(view.desc, reinterpret_cast<const void*>(desc), sizeof(view.desc));
    }
    if ((kind == Kind::ShaderResourceView || kind == Kind::UnorderedAccessView) && resource.kind >= Kind::Texture1D && resource.kind <= Kind::Texture3D) {
        view.has_tsharp = true;
        std::memcpy(view.tsharp, reinterpret_cast<const void*>(view_object + (kind == Kind::ShaderResourceView ? offsetof(Binding::ShaderView, descriptor) : offsetof(Binding::GpuOutputView, descriptor))), sizeof(view.tsharp));
        if (kind == Kind::ShaderResourceView && NativeTsharpWatch::On()) {
            NativeTsharpWatch::Arm(view_object, view_object + offsetof(Binding::ShaderView, descriptor[8]), resource.width, resource.height); // the T# height dword (diagnostic, F4 question a)
        }
    }
    view.address = resource.address;
    view.bytes = resource.bytes;
    view.width = resource.width, view.height = resource.height, view.depth = resource.depth, view.mips = resource.mips, view.layers = resource.layers;
    view.format = resource.format, view.usage = resource.usage, view.bind = resource.bind, view.misc = resource.misc;
    views_noted.fetch_add(1, std::memory_order_relaxed);
    Insert(view);
    if (resource.kind != Kind::Buffer) {
        // the interface wants a texture before its view: one whose creation was not seen is described here
        bool known;
        {
            std::shared_lock lock{table_mutex};
            known = by_id.contains(resource.id);
        }
        if (!known) {
            Core::Device::Route(Core::Device::Call::CreateTexture, [&] { return Core::Device::Current().CreateTexture(Core::Device::DescribeTexture(resource)); });
        }
    }
    // V2: our image view (and the image, if the texture's creation was not seen)
    const Core::Device::ViewDescription described = Core::Device::DescribeView(view);
    Core::Device::Route(Core::Device::Call::CreateView, [&] { return Core::Device::Current().CreateView(described); });
    {
        std::scoped_lock lock{tac_mutex};
        if (const auto it = tac_pending.find(resource.id); it != tac_pending.end()) {
            tac[TacLaterViewed].fetch_add(1, std::memory_order_relaxed);
            if (!SameRead(it->second, resource)) {
                tac[resource.usage == 2 ? TacReadDiffersDyn : TacReadDiffers].fetch_add(1, std::memory_order_relaxed);
            }
            tac_pending_by_object.erase(it->second.object);
            tac_pending.erase(it);
        }
    }
    {
        // the resource itself is known from here on as well (textures are read once their initialization returned; their view creation comes after; or at their creation)
        std::shared_lock lock{table_mutex};
        if (by_id.contains(resource.id)) {
            return;
        }
    }
    Insert(resource);
}

void NoteTextureCreated(u64 object) {
    if (object == 0) {
        return;
    }
    Object entry;
    if (!ReadResourceObject(object, entry) || entry.kind < Kind::Texture1D || entry.kind > Kind::Texture3D) {
        tac[TacBadRead].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    tac[TacCreated].fetch_add(1, std::memory_order_relaxed);
    {
        std::shared_lock lock{table_mutex};
        if (const auto o = id_by_object.find(object); o != id_by_object.end() && o->second != entry.id) {
            if (const auto old = by_id.find(o->second); old != by_id.end() && old->second.alive) {
                tac[TacReinit].fetch_add(1, std::memory_order_relaxed);
                static std::atomic<u32> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 12) {
                    LOG_WARNING(Render_Vulkan, "texture at creation: object {:#x} initialized again: was id {} {:#x}+{:#x} {}x{} mips {} format {} usage {}, now id {} {:#x}+{:#x} {}x{} mips {} format {} usage {}",
                                object, old->second.id, old->second.address, old->second.bytes, old->second.width, old->second.height, old->second.mips, old->second.format,
                                old->second.usage, entry.id, entry.address, entry.bytes, entry.width, entry.height, entry.mips, entry.format, entry.usage);
                }
            }
        }
        if (by_id.contains(entry.id)) {
            tac[TacAlreadyKnown].fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (entry.address != 0 && entry.bytes != 0) {
            // what the hook-owned exclusion of Insert would find
            const VAddr end = entry.address + entry.bytes;
            auto it = resource_by_address.lower_bound(end);
            u32 below = 0;
            bool overlap = false;
            while (it != resource_by_address.begin() && below < 16) {
                --it;
                if (it->first < entry.address) {
                    ++below;
                }
                overlap |= it->second.kind == Kind::Buffer && it->second.end > entry.address;
            }
            if (overlap) {
                tac[TacBufferOverlap].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    {
        // both modes: the creation read waits for the first view (the guard) or the delete
        std::scoped_lock lock{tac_mutex};
        if (tac_pending.size() < 400000) {
            tac_pending[entry.id] = entry;
            tac_pending_by_object[entry.object] = entry.id;
        }
    }
    resources_noted.fetch_add(1, std::memory_order_relaxed);
    tac[TacInserted].fetch_add(1, std::memory_order_relaxed);
    Insert(entry);
    // V2: our image
    const Core::Device::TextureDescription texture = Core::Device::DescribeTexture(entry);
    Core::Device::Route(Core::Device::Call::CreateTexture, [&] { return Core::Device::Current().CreateTexture(texture); });
}

void NoteDelete(u64 object) {
    if (object == 0) {
        return;
    }
    Core::NativeDraw::ForgetLongLived(object);
    {
        std::scoped_lock lock{tac_mutex};
        if (const auto it = tac_pending_by_object.find(object); it != tac_pending_by_object.end()) {
            tac[TacDeletedUnviewed].fetch_add(1, std::memory_order_relaxed);
            tac_pending.erase(it->second);
            tac_pending_by_object.erase(it);
        }
    }
    deletes_noted.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock{table_mutex};
    const auto it = id_by_object.find(object);
    if (it == id_by_object.end()) {
        deletes_unknown.fetch_add(1, std::memory_order_relaxed);
        {
            // a state object: this table does not hold those, the draw path does
            const u64 id = Rd<u64>(object, offsetof(Binding::GraphicsStateHeader, id));
            Core::Device::ForgetAnnounced(id);
            Core::Device::Route(Core::Device::Call::Destroy, [&] { return Core::Device::Current().Destroy(id); });
        }
        return;
    }
    // V2: our object goes three submits later
    const u64 id = it->second;
    Core::Device::Route(Core::Device::Call::Destroy, [&] { return Core::Device::Current().Destroy(id); });
    if (const auto entry = by_id.find(it->second); entry != by_id.end() && entry->second.alive) {
        entry->second.alive = false;
        live_by_kind[static_cast<u32>(entry->second.kind)].fetch_sub(1, std::memory_order_relaxed);
        const Object& gone = entry->second;
        if (const auto at = resource_by_address.find(gone.address); at != resource_by_address.end() && at->second.id == gone.id) {
            resource_by_address.erase(at); // a deleted resource leaves the map by memory (the walks below would count it)
        }
    }
    id_by_object.erase(it);
}

bool Lookup(u64 id, Object& out) {
    std::shared_lock lock{table_mutex};
    const auto it = by_id.find(id);
    if (it == by_id.end() || !it->second.alive) {
        return false;
    }
    out = it->second;
    return true;
}

void ViewsOf(u64 resource_object, std::vector<u64>& out, std::vector<u64>& out_uav) {
    std::shared_lock lock{table_mutex};
    const auto rid = id_by_object.find(resource_object);
    if (rid == id_by_object.end()) {
        return;
    }
    for (const auto& [id, o] : by_id) {
        if (o.alive && o.resource_id == rid->second && o.object != 0) {
            if (o.kind == Kind::ShaderResourceView) {
                out.push_back(o.object);
            } else if (o.kind == Kind::UnorderedAccessView) {
                out_uav.push_back(o.object);
            }
        }
    }
}

/// Note 76: where a clear skipped at its mid hook continues: `pop r15; pop rbp; ret` (41 5f 5d c3), anywhere in the eboot's code. Both clears are hooked right after their
/// `push rbp; mov rbp, rsp; push r15`, so these three instructions return from the clear at once. Found once, near ClearRenderTargetView; 0 if not found (the clear then runs).
u64 PopFrameReturn() {
    static const u64 at = [] {
        const u64 base = Core::GuestHooks::EbootBase();
        if (base == 0) {
            return u64{0};
        }
        const u8* p = reinterpret_cast<const u8*>(Binding::InGame(At::ClearRtv));
        for (u64 i = 0; i + 4 <= 0x40000; ++i) {
            if (p[i] == 0x41 && p[i + 1] == 0x5f && p[i + 2] == 0x5d && p[i + 3] == 0xc3) {
                return reinterpret_cast<u64>(p + i);
            }
        }
        return u64{0};
    }();
    return at;
}

/// Note 76: the game's own clear (its clear quad, HTILE clear, packets, the descriptor cache of its shaders) is not run: the clear is ours, made at the entry.
u64 SkipClear(Core::Vkb::EngineCall call) {
    Core::Vkb::NoteEngineCallSkipped(call);
    return PopFrameReturn();
}

u64 PS4_SYSV_ABI ClearRtvEnter(Core::GuestHooks::MidContext* c) {
    if (c->rsi != 0 && c->rdx != 0) {
        if (!Core::Vkb::ViewKnown(Rd<u64>(c->rsi, offsetof(Binding::GraphicsView, id)))) {
            NoteView(Kind::RenderTargetView, c->rsi, c->rsi + offsetof(Binding::GraphicsView, format)); // a view the creation hooks did not see (its description at + 0x40)
        }
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's clear
        (void)Device::Route(
            Device::Call::ClearColor, [&] { return Device::Hooks::ClearColor(c->rsi, c->rdx); }); // V4: our clear in the frame stream
    }
    return SkipClear(Core::Vkb::EngineCall::ClearRtv);
}

u64 PS4_SYSV_ABI ClearDsvEnter(Core::GuestHooks::MidContext* c) {
    if (c->rsi != 0) {
        if (!Core::Vkb::ViewKnown(Rd<u64>(c->rsi, offsetof(Binding::GraphicsView, id)))) {
            NoteView(Kind::DepthStencilView, c->rsi, c->rsi + offsetof(Binding::GraphicsView, format));
        }
        float clear_depth_value;
        std::memcpy(&clear_depth_value, c->ymm[0], sizeof(clear_depth_value));
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's clear
        (void)Device::Route(
            Device::Call::ClearDepthStencil, [&] { return Device::Hooks::ClearDepthStencil(c->rsi, static_cast<u32>(c->rdx), clear_depth_value, static_cast<u32>(c->rcx & 0xff)); }); // V4: our clear
    }
    return SkipClear(Core::Vkb::EngineCall::ClearDsv);
}

nlohmann::json FreeHoldReport();

u64 PS4_SYSV_ABI ViewCreatedSrv(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64) {
    return ViewCreated<Kind::ShaderResourceView>("NativeViewSrv", resource, desc, out, a3, a4, a5);
}
/// The game's function for a view that shaders write through divides the buffer's size by the element size of the view's format when
/// the buffer is neither structured (flag 0x40) nor raw (flag 0x20). A format
/// with no element size there (UNKNOWN, as a structured view would have) faults the game (seen three times in the heaviest save, during a load). Such a call is logged with
/// everything known about it and made with R32_UINT instead, which our backend does not use for buffer UAVs (bound by the engine object).
std::atomic<u64> uav_zero_size_guarded{0};
u32 EngineElementBytes(u32 dxgi) {
    if (Core::NativeDraw::ImageBase() == 0 || dxgi >= 0x80) {
        return 1; // unknown: let the engine decide
    }
    const u32 data_format = Rd<u32>(Binding::InGame(At::VertexFormatTable), dxgi * sizeof(u32)) & 0xff;
    return data_format <= 0x3c ? Rd<u32>(Binding::InGame(At::DataFormatBits), data_format * sizeof(u32)) >> 3 : 0;
}
u64 PS4_SYSV_ABI ViewCreatedUav(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (desc != 0 && resource != 0 && IsHeapPointer(resource) && Rd<u32>(desc, offsetof(Binding::ViewDescription, dimension)) == 1 && (Rd<u32>(resource, offsetof(Binding::GraphicsTexture, more_description[2])) & 0x60) == 0 &&
        EngineElementBytes(Rd<u32>(desc, offsetof(Binding::ViewDescription, format))) == 0) {
        bool known = false, alive = false;
        u64 id = 0;
        {
            std::shared_lock lock{table_mutex};
            if (const auto it = id_by_object.find(resource); it != id_by_object.end()) {
                known = true;
                id = it->second;
                const auto entry = by_id.find(id);
                alive = entry != by_id.end() && entry->second.alive;
            }
        }
        const u64 n = uav_zero_size_guarded.fetch_add(1, std::memory_order_relaxed);
        if (n < 16) {
            TLG_LOG(GPU, Warn,
                    "buffer UAV with no element size (the engine would divide by zero): caller {:#x} thread {} resource {:#x} id {} (ours: known {} alive {}) kind {} "
                    "desc +0x180..+0x194 {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}; view desc format {} dim {} first {} count {} flags {:#x}; made as R32_UINT",
                    Binding::GameAddressOf(ret), Base::NameOfThisThread(), resource, Rd<u64>(resource, offsetof(Binding::GraphicsTexture, id)), known ? 1 : 0, alive ? 1 : 0,
                    Rd<u32>(resource, offsetof(Binding::GraphicsTexture, kind)), Rd<u32>(resource, offsetof(Binding::GraphicsTexture, width)), Rd<u32>(resource, offsetof(Binding::GraphicsTexture, height)), Rd<u32>(resource, offsetof(Binding::GraphicsTexture, more_description[0])), Rd<u32>(resource, offsetof(Binding::GraphicsTexture, more_description[1])), Rd<u32>(resource, offsetof(Binding::GraphicsTexture, more_description[2])),
                    Rd<u32>(resource, offsetof(Binding::GraphicsTexture, more_description[3])), Rd<u32>(desc, offsetof(Binding::ViewDescription, format)), Rd<u32>(desc, offsetof(Binding::ViewDescription, dimension)), Rd<u32>(desc, offsetof(Binding::ViewDescription, range[0])), Rd<u32>(desc, offsetof(Binding::ViewDescription, range[1])), Rd<u32>(desc, offsetof(Binding::ViewDescription, range[2])));
        }
        thread_local std::array<u32, 8> patched{};
        std::memcpy(patched.data(), reinterpret_cast<const void*>(desc), sizeof(patched));
        patched[0] = 42; // DXGI_FORMAT_R32_UINT
        return ViewCreated<Kind::UnorderedAccessView>("NativeViewUav", resource, reinterpret_cast<u64>(patched.data()), out, a3, a4, a5);
    }
    return ViewCreated<Kind::UnorderedAccessView>("NativeViewUav", resource, desc, out, a3, a4, a5);
}
u64 PS4_SYSV_ABI ViewCreatedRtv(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64) {
    return ViewCreated<Kind::RenderTargetView>("NativeViewRtv", resource, desc, out, a3, a4, a5);
}
u64 PS4_SYSV_ABI ViewCreatedDsv(u64 resource, u64 desc, u64 out, u64 a3, u64 a4, u64 a5, u64) {
    return ViewCreated<Kind::DepthStencilView>("NativeViewDsv", resource, desc, out, a3, a4, a5);
}

u64 PS4_SYSV_ABI DelayDelete(u64 object, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64) {
    NoteDelete(object);
    // native-v3-writers: the game frees an object `3 - age` frames after its last stamp (age = frame - [object + 0x2c]), 0 frames when it was stamped this frame or more than 3 frames ago; the freed memory
    // is then reused by the next resource while the raster thread (up to 2 frames behind the game) can still read the old one (late reads with rewritten memory, 2026-11-04). TLG_DELETE_DELAY=N adds N frames.
    static const u32 extra = static_cast<u32>(Core::Diag::Int("TLG_DELETE_DELAY", 0));
    static const u64 original = Core::GuestHooks::OriginalEntry("NativeDelayDelete");
    const u64 holder = Binding::GameVariable<u64>(At::GraphicsLibraryDevice);
    if (holder == 0 || object == 0) {
        return 0;
    }
    const s64 frame = Rd<s64>(holder, offsetof(Binding::GraphicsDevice, frame));
    const s64 stamp = static_cast<s64>(Rd<u32>(object, offsetof(Binding::GraphicsTexture, frame_stamp)));
    const s64 age = frame - stamp;
    delay_by_age[age < 0 ? 5 : age > 3 ? 4 : age].fetch_add(1, std::memory_order_relaxed);
    if (extra == 0 || original == 0 || Rd<u64>(object, offsetof(Binding::GraphicsTexture, references)) != 0) {
        return 0; // the original runs
    }
    reinterpret_cast<GuestFunction6>(original)(object, a1, a2, a3, a4, a5);
    auto* delay = reinterpret_cast<std::atomic<u32>*>(object + offsetof(Binding::GraphicsTexture, delete_delay));
    delay->fetch_add(extra, std::memory_order_relaxed);
    delay_added.fetch_add(1, std::memory_order_relaxed);
    return 0x8000000000000000ull;
}

namespace {

struct DeferredFree {
    u64 heap, address;
    s64 due_frame;
    u64 ordinal;
};
std::mutex deferred_mutex;
std::deque<DeferredFree> deferred_frees;
constexpr size_t DeferredMax = 20000; // more pending than this: the oldest are released at once (the heap must not run dry)

s64 EngineFrame() {
    const u64 holder = Binding::GameVariable<u64>(At::GraphicsLibraryDevice);
    return holder != 0 ? Rd<s64>(holder, offsetof(Binding::GraphicsDevice, frame)) : 0;
}

u32 DeferFrames() {
    static const u32 frames = static_cast<u32>(Core::Diag::Int("TLG_DEFER_FREE", 0));
    return frames;
}

// Free hold: the game frees heap blocks by frame counts and never waits for the GPU; our raster thread reads guest memory later than the
// game's counts assume. Each Gomalloc free is held until the raster thread has finished the submission that could still read the block (the one announced after the free: draws
// recorded before the free in the open window belong to it), then the real free runs. No game thread waits; the block returns to the heap a few submissions later.
struct HeldFree {
    u64 heap, address, size;
    u64 need; // RasterDoneSubmissions() must reach this before the block is freed
    s64 due_frame; // TLG_FREE_HOLD_FRAMES: the engine frame from which on the block may go (0: no frame rule)
    bool armed;    // the frame rule passed and need was raised to the submissions recorded by then
};
/// TLG_FREE_HOLD_FRAMES=N: also keep a freed block N engine frames (the game's own rule: an object lives 3 frames after its last use, but never-stamped objects are freed at once
/// while draws the game built ahead still use them), then until the raster thread has finished everything recorded up to then
u32 FreeHoldFrames() {
    static const u32 n = static_cast<u32>(Core::Diag::Int("TLG_FREE_HOLD_FRAMES", 3)); // default 3 since 2026-11-11 (review notes A3; the play set's value), =0 no frame rule
    return n;
}
std::atomic<u64> hold_bucket_count[6], hold_bucket_bytes[6];
std::deque<HeldFree> held_frees; // under deferred_mutex, in free order (need never decreases)
u64 held_bytes = 0;              // under deferred_mutex (known sizes only)
std::atomic<u64> held_now{0};    // Blocks in held_frees (read without the lock: a call that sees 0 has nothing to release)
std::atomic<u64> hold_done_seen{0}; // The highest finished count HoldDone() returned (it never goes down): a need at or below it asks nothing
std::atomic<u64> hold_calls{0}, hold_empty_calls{0}, hold_done_queries{0};
std::atomic<u64> hold_freed_bytes_total{0}, hold_released_bytes_total{0}, hold_armed_early{0};
std::atomic<u64> hold_unsafe_blocks{0}, hold_unsafe_bytes{0};
std::atomic<u64> hold_count{0}, hold_at_once{0}, hold_released{0}, hold_forced{0}, hold_max_pending{0}, hold_max_bytes{0}, hold_alloc_failed{0}, hold_alloc_failed_twice{0}, hold_mid_released{0};

/// The GPU rule of the free hold: a block waits until the GPU has finished the submission that could read it. The engine frees memory as a D3D11 application releases an object (at
/// once, or by its own frame count), and a D3D11 driver keeps the memory until the GPU is done with it: that is our part of the contract. With the engine-to-Vulkan backend
/// the clock is our graphics submits: what the engine thread recorded before the free goes with submit `GraphicsSubmits() + 1`, and the block goes back
/// to the heap when the GPU has finished that submit (before that the frame rule alone stood for it: safe only while the GPU lagged less than 3 frames). Our hooks run only
/// with the backend, so there is no other path (the raster thread's submissions were deleted with the content store).
u64 RasterNeed() {
    return Core::Vkb::GraphicsSubmits() + 1;
}
/// The submissions the GPU has finished
u64 HoldDone() {
    return Core::Vkb::GraphicsSubmitsDone();
}

/// Frees the held blocks the raster thread is done with (all of them when `all`). Any guest thread.
void ReleaseHeld(bool all, bool ignore_frames = false) {
    static const u64 original = Core::NativeMemory::Entry("GomallocFree");
    if (original == 0) {
        return;
    }
    hold_calls.fetch_add(1, std::memory_order_relaxed);
    if (held_now.load(std::memory_order_relaxed) == 0) {
        hold_empty_calls.fetch_add(1, std::memory_order_relaxed);
        return; // Nothing held (every Gomalloc allocation calls this)
    }
    // The GPU is asked how far it got (a Vulkan semaphore read) only when a block needs more than the last answer said
    u64 done = hold_done_seen.load(std::memory_order_relaxed);
    bool asked = false;
    const auto passed = [&](u64 need) {
        if (need <= done || asked) {
            return need <= done;
        }
        asked = true;
        hold_done_queries.fetch_add(1, std::memory_order_relaxed);
        done = std::max(done, HoldDone());
        u64 seen = hold_done_seen.load(std::memory_order_relaxed);
        while (seen < done && !hold_done_seen.compare_exchange_weak(seen, done, std::memory_order_relaxed)) {
        }
        return need <= done;
    };
    std::vector<HeldFree> due;
    u64 early_blocks = 0, early_bytes = 0; // blocks handed back before the game's own frame rule said so (the heap was dry)
    s64 early_max_frames = 0;
    s64 early_frame = 0;
    {
        std::scoped_lock lock{deferred_mutex};
        const s64 frame = FreeHoldFrames() != 0 ? EngineFrame() : 0;
        if (!all && !ignore_frames) {
            // Every block whose frame rule has passed is armed now, with the same need (the submission announced next). The loop below alone would arm ONE block per call and then wait for a
            // submission to finish before it looks at the next one: a burst of frees drained at one block per finished submission (hold trace 2026-11-06: 450 MB ready but held for 1000+ frames).
            const u64 armed_need = RasterNeed();
            for (HeldFree& entry : held_frees) {
                if (entry.due_frame == 0 || entry.armed) {
                    continue;
                }
                if (frame < entry.due_frame) {
                    break;
                }
                entry.need = std::max<u64>(entry.need, armed_need);
                entry.armed = true;
                hold_armed_early.fetch_add(1, std::memory_order_relaxed);
            }
        }
        while (!held_frees.empty()) {
            HeldFree& front = held_frees.front();
            if (!all && !ignore_frames && front.due_frame != 0 && !front.armed) {
                if (frame < front.due_frame) {
                    break;
                }
                front.need = std::max<u64>(front.need, RasterNeed());
                front.armed = true;
            }
            if (!all && !passed(front.need)) {
                break;
            }
            if (!passed(front.need)) {
                hold_unsafe_blocks.fetch_add(1, std::memory_order_relaxed);
                hold_unsafe_bytes.fetch_add(front.size, std::memory_order_relaxed);
            }
            if (!passed(held_frees.front().need) || (front.due_frame != 0 && !front.armed && !ignore_frames)) {
                hold_forced.fetch_add(1, std::memory_order_relaxed);
            } else if (ignore_frames && front.due_frame != 0 && !front.armed) {
                hold_mid_released.fetch_add(1, std::memory_order_relaxed);
                ++early_blocks;
                early_bytes += front.size;
                early_frame = frame;
                early_max_frames = std::max<s64>(early_max_frames, front.due_frame - frame);
            }
            held_bytes -= held_frees.front().size;
            due.push_back(held_frees.front());
            held_frees.pop_front();
            held_now.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    if (early_blocks != 0) {
        // 2026-11-06 slab / white blob hunt: the heap ran dry and the game's frame rule was dropped. Compare the time of this line with the time of a glitch (auto freeze line).
        TLG_LOG(GPU, Warn, "free hold: heap dry, {} blocks / {} MB handed back before their frame rule (up to {} frames early, engine frame {}), raster done {}, submits {}", early_blocks,
                early_bytes >> 20, early_max_frames, early_frame, done, Core::Vkb::GraphicsSubmits());
    }
    for (const auto& entry : due) {
        reinterpret_cast<GuestFunction6>(original)(entry.heap, entry.address, 0, 0, 0, 0);
        hold_released.fetch_add(1, std::memory_order_relaxed);
        hold_released_bytes_total.fetch_add(entry.size, std::memory_order_relaxed);
    }
}

/// Pool statistics the game reads (hook `GomallocStats` = HeapStats, read only): out[0] is the free bytes of the pool, `PrepareMaterial` goes down its memory-pressure path (texture
/// mip reduction, compute copies, a spin on a compute-ring fence) when that figure is <= 0x11a00000. Recorded per pool: the figure as the game gets it, the bytes our free hold keeps
/// back in that pool, and how often the figure is below the threshold with and without the held bytes added (frame-order design, free-hold-fix-design.md step 0).
constexpr u64 PoolPressureThreshold = 0x11a00000;
struct PoolStatsSlot {
    std::atomic<u64> corrected_calls{0}, corrected_bytes_last{0};
    std::atomic<u64> pool{0}, calls{0}, free_min{~0ull}, free_max{0}, free_last{0}, held_last{0}, held_max{0}, held_unknown_last{0}, below_real{0}, below_corrected{0};
};
PoolStatsSlot pool_stats_slots[4];

PoolStatsSlot* PoolStatsSlotFor(u64 pool) {
    for (auto& slot : pool_stats_slots) {
        u64 expected = 0;
        if (slot.pool.load(std::memory_order_relaxed) == pool || slot.pool.compare_exchange_strong(expected, pool) || expected == pool) {
            return &slot;
        }
    }
    return nullptr;
}

} // namespace

/// Where these three hooks used to let the engine's own Gomalloc function run (return 0), ours runs instead and its result
/// is returned.
u64 RunOwned(u64 entry, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    if (entry == 0) {
        return 0;
    }
    return 0x8000000000000000ull | (reinterpret_cast<GuestFunction6>(entry)(a0, a1, a2, a3, a4, a5) & 0x7fffffffffffffffull);
}

u64 PS4_SYSV_ABI GomallocStats(u64 pool, u64 out, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::NativeMemory::Entry("GomallocStats");
    if (original == 0 || pool == 0 || out == 0) {
        return RunOwned(original, pool, out, a2, a3, a4, a5); // the original runs (A17a: ours)
    }
    reinterpret_cast<GuestFunction6>(original)(pool, out, a2, a3, a4, a5);
    PoolStatsSlot* slot = PoolStatsSlotFor(pool);
    if (slot != nullptr) {
        const u64 real = Rd<u64>(out);
        u64 held = 0, unknown = 0;
        {
            std::scoped_lock lock{deferred_mutex};
            for (const auto& entry : held_frees) {
                if (entry.heap == pool) {
                    held += entry.size;
                    unknown += entry.size == 0 ? 1 : 0;
                }
            }
        }
        if (held != 0) {
            // the game must see the free figure of lockstep: a block it freed is free for it, only our raster thread still reads it
            *reinterpret_cast<u64*>(out) = real + held;
            slot->corrected_calls.fetch_add(1, std::memory_order_relaxed);
            slot->corrected_bytes_last.store(held, std::memory_order_relaxed);
        }
        slot->calls.fetch_add(1, std::memory_order_relaxed);
        slot->free_last.store(real, std::memory_order_relaxed);
        slot->held_last.store(held, std::memory_order_relaxed);
        slot->held_unknown_last.store(unknown, std::memory_order_relaxed);
        if (real < slot->free_min.load(std::memory_order_relaxed)) {
            slot->free_min.store(real, std::memory_order_relaxed);
        }
        if (real > slot->free_max.load(std::memory_order_relaxed)) {
            slot->free_max.store(real, std::memory_order_relaxed);
        }
        if (held > slot->held_max.load(std::memory_order_relaxed)) {
            slot->held_max.store(held, std::memory_order_relaxed);
        }
        if (real <= PoolPressureThreshold) {
            slot->below_real.fetch_add(1, std::memory_order_relaxed);
        }
        if (real + held <= PoolPressureThreshold) {
            slot->below_corrected.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return 0x8000000000000000ull;
}

/// Read only probes of the two helpers `PrepareMaterial` calls (the texture mip reduction under memory pressure and the block move on the compute queue): how often each ran
/// and how often it did work (returned 1). Told apart: the pressure path (needs the pool figure) and the move path (needs a block in the real free list).
std::atomic<u64> material_probe[6]; // pressure calls, pressure with arg 0, pressure did work, move calls, move did work, moves in frames where pressure did nothing

/// A2 step 1 check: the game's GPU heap (Gomalloc, device + 0x100b8: free list + 0x70 of {address, size, next}, mutex + 0xa0) sampled every 64 mover
/// calls: total free bytes and the largest free block, their lowest values in the run.
std::atomic<u64> heap_samples{0}, heap_free_last{0}, heap_free_min{~0ull}, heap_largest_last{0}, heap_largest_min{~0ull}, heap_blocks_last{0}, heap_blocks_max{0};
void SampleGuestHeap() {
    const u64 device = Rd<u64>(Binding::GameVariable<u64>(At::RenderDevice), offsetof(Binding::RenderDevice, graphics_device));
    const u64 heap = device != 0 ? Rd<u64>(device, offsetof(Binding::GraphicsDevice, garlic_heap)) : 0;
    if (heap == 0) {
        return;
    }
    using Fn = s32(PS4_SYSV_ABI*)(u64);
    reinterpret_cast<Fn>(Binding::InGame(At::MutexLock))(heap + offsetof(Binding::GpuHeap, mutex));
    u64 total = 0, largest = 0, blocks = 0;
    for (u64 node = Rd<u64>(heap, offsetof(Binding::GpuHeap, first_free)); node != 0 && blocks < 1000000; node = Rd<u64>(node, offsetof(Binding::HeapChunk, next))) {
        const u64 size = Rd<u64>(node, offsetof(Binding::HeapChunk, size));
        total += size;
        largest = std::max(largest, size);
        ++blocks;
    }
    reinterpret_cast<Fn>(Binding::InGame(At::MutexUnlock))(heap + offsetof(Binding::GpuHeap, mutex));
    heap_samples.fetch_add(1, std::memory_order_relaxed);
    heap_free_last.store(total);
    heap_largest_last.store(largest);
    heap_blocks_last.store(blocks);
    if (total < heap_free_min.load()) {
        heap_free_min.store(total);
    }
    if (largest < heap_largest_min.load()) {
        heap_largest_min.store(largest);
    }
    if (blocks > heap_blocks_max.load()) {
        heap_blocks_max.store(blocks);
    }
}

u64 PS4_SYSV_ABI MaterialPressureProbe(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry("MaterialPressure");
    if (original == 0) {
        return 0;
    }
    const bool sink = Core::Vkb::Stream::MoverSinkBegin(); // issue 130: its copies ahead of every draw made after its swap
    const u32 result = static_cast<u32>(reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, a4, a5));
    Core::Vkb::Stream::MoverSinkEnd(sink);
    material_probe[0].fetch_add(1, std::memory_order_relaxed);
    material_probe[1].fetch_add(static_cast<u32>(a0) == 0 ? 1 : 0, std::memory_order_relaxed);
    material_probe[2].fetch_add(result != 0 ? 1 : 0, std::memory_order_relaxed);
    return 0x8000000000000000ull | result;
}

u64 PS4_SYSV_ABI MaterialMoveProbe(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry("MaterialMove");
    if (original == 0) {
        return 0;
    }
    // TLG_VKB_NO_HEAP_MOVER=1 = the PS4 heap mover never moves (the guest heap is the game's copy; the
    // textures live in Vulkan memory), so PrepareMaterial never builds its label packet nor waits on it
    static const bool no_mover = Core::Diag::On("TLG_VKB_NO_HEAP_MOVER", false, Core::Diag::Off::NotOne);
    if (static std::atomic<u64> calls{0}; calls.fetch_add(1, std::memory_order_relaxed) % 64 == 0) {
        SampleGuestHeap();
    }
    if (no_mover) {
        material_probe[5].fetch_add(1, std::memory_order_relaxed);
        return 0x8000000000000000ull;
    }
    const bool sink = Core::Vkb::Stream::MoverSinkBegin(); // issue 130: its copies ahead of every draw made after its swap
    const u32 result = static_cast<u32>(reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, a4, a5));
    Core::Vkb::Stream::MoverSinkEnd(sink);
    material_probe[3].fetch_add(1, std::memory_order_relaxed);
    material_probe[4].fetch_add(result != 0 ? 1 : 0, std::memory_order_relaxed);
    return 0x8000000000000000ull | result;
}

nlohmann::json FreeHoldReport() {
    nlohmann::json pools = nlohmann::json::array();
    for (auto& slot : pool_stats_slots) {
        if (slot.pool.load() == 0) {
            continue;
        }
        pools.push_back({{"pool", slot.pool.load()},
                         {"stats_calls", slot.calls.load()},
                         {"figure_fix_on", true},
                         {"calls_figure_raised_by_held_bytes", slot.corrected_calls.load()},
                         {"free_last", slot.free_last.load()},
                         {"free_min", slot.free_min.load()},
                         {"free_max", slot.free_max.load()},
                         {"held_last", slot.held_last.load()},
                         {"held_max", slot.held_max.load()},
                         {"held_blocks_unknown_size_last", slot.held_unknown_last.load()},
                         {"calls_at_or_below_threshold_as_the_game_got_it", slot.below_real.load()},
                         {"calls_at_or_below_threshold_with_held_added", slot.below_corrected.load()},
                         {"threshold", PoolPressureThreshold}});
    }
    u64 pending = 0, bytes = 0, oldest_need = 0;
    {
        std::scoped_lock lock{deferred_mutex};
        pending = held_frees.size();
        bytes = held_bytes;
        oldest_need = held_frees.empty() ? 0 : held_frees.front().need;
    }
    return {{"on", true},
            {"pool_stats", pools},
            {"held_frees_by_size", {{"lt_64KB", {hold_bucket_count[0].load(), hold_bucket_bytes[0].load()}}, {"lt_1MB", {hold_bucket_count[1].load(), hold_bucket_bytes[1].load()}},
                                    {"lt_16MB", {hold_bucket_count[2].load(), hold_bucket_bytes[2].load()}}, {"lt_64MB", {hold_bucket_count[3].load(), hold_bucket_bytes[3].load()}},
                                    {"ge_64MB", {hold_bucket_count[4].load(), hold_bucket_bytes[4].load()}}, {"unknown_size", {hold_bucket_count[5].load(), hold_bucket_bytes[5].load()}},
                                    {"note", "[count, bytes] of every free the hold kept since the start"}}},
            {"material_probe", {{"pressure_helper_calls", material_probe[0].load()}, {"pressure_helper_calls_with_arg_0", material_probe[1].load()}, {"pressure_helper_did_work", material_probe[2].load()},
                                {"move_helper_calls", material_probe[3].load()}, {"move_helper_did_work", material_probe[4].load()},
                                {"moves_skipped_no_mover", material_probe[5].load()}}},
            {"guest_heap", {{"samples", heap_samples.load()}, {"free_mb_last", heap_free_last.load() >> 20}, {"free_mb_min", heap_free_min.load() >> 20},
                            {"largest_mb_last", heap_largest_last.load() >> 20}, {"largest_mb_min", heap_largest_min.load() >> 20},
                            {"free_blocks_last", heap_blocks_last.load()}, {"free_blocks_max", heap_blocks_max.load()}}},
            {"frees_held", hold_count.load()},
            {"frees_done_at_once_raster_already_past", hold_at_once.load()},
            {"held_frees_released", hold_released.load()},
            {"released_before_the_raster_thread_was_done", hold_forced.load()},
            {"released_with_the_raster_thread_not_done_blocks", hold_unsafe_blocks.load()},
            {"released_with_the_raster_thread_not_done_bytes", hold_unsafe_bytes.load()},
            {"arm_all_switch_on", true},
            {"blocks_armed_early_by_arm_all", hold_armed_early.load()},
            {"pending_now", pending},
            {"release_calls_total_empty_gpu_queries", {hold_calls.load(), hold_empty_calls.load(), hold_done_queries.load()}},
            {"pending_bytes_now", bytes},
            {"max_pending", hold_max_pending.load()},
            {"max_pending_bytes", hold_max_bytes.load()},
            {"oldest_pending_needs_submission", oldest_need},
            {"raster_done_floor", HoldDone()},
            {"allocation_failed_with_frees_held", hold_alloc_failed.load()},
            {"allocation_failed_again_after_release", hold_alloc_failed_twice.load()},
            {"released_by_mid_step_frame_rule_skipped", hold_mid_released.load()}};
}

namespace {
std::mutex gate_mutex;
std::unordered_map<u64, u64> gate_block_size; // live engine heap blocks: address -> size (every Gomalloc allocation, for the free hold)
} // namespace

/// `TLG_HOLD_TRACE=1`: every 250 ms one line in user/log/free_hold.csv about the held frees and why they are still held: bytes still inside the game's 3 frame rule, bytes waiting for the raster
/// thread, bytes ready to go that nobody asked for yet (the release runs at the frame tick and at an allocation), and what was freed / released since the start.
void HoldTraceSample() {
    static const bool on = Core::Diag::On("TLG_HOLD_TRACE", false, Core::Diag::Off::NotOne);
    if (!on) {
        return;
    }
    static std::FILE* file = [] {
        std::FILE* f = std::fopen((Base::PathOf(Base::Folder::Log) / "free_hold.csv").string().c_str(), "w");
        if (f != nullptr) {
            std::fputs("t_s,engine_frame,pending_blocks,pending_mb,wait_frame_rule_mb,wait_arm_mb,wait_raster_mb,ready_mb,largest_pending_mb,oldest_age_frames,freed_mb_total,released_mb_total,raster_done,submit_count,pool_free_mb\n", f);
        }
        return f;
    }();
    static u64 last_ns = 0;
    const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (file == nullptr || now_ns - last_ns < 250'000'000ull) {
        return;
    }
    static const u64 start_ns = now_ns;
    last_ns = now_ns;
    const s64 frame = EngineFrame();
    const u64 done = HoldDone();
    u64 blocks = 0, bytes = 0, w_frame = 0, w_arm = 0, w_raster = 0, ready = 0, largest = 0;
    s64 oldest = 0;
    {
        std::scoped_lock lock{deferred_mutex};
        for (const HeldFree& h : held_frees) {
            ++blocks;
            bytes += h.size;
            largest = std::max(largest, h.size);
            const bool frame_ok = h.due_frame == 0 || frame >= h.due_frame;
            const bool raster_ok = h.need <= done;
            if (!frame_ok) {
                w_frame += h.size;
            } else if (h.due_frame != 0 && !h.armed) {
                w_arm += h.size; // frame rule passed, not armed yet: waits for ReleaseHeld to arm it
            } else if (!raster_ok) {
                w_raster += h.size;
            } else {
                ready += h.size;
            }
            if (h.due_frame != 0) {
                oldest = std::max<s64>(oldest, frame - (h.due_frame - static_cast<s64>(FreeHoldFrames())));
            }
        }
    }
    u64 pool_free = 0;
    for (auto& slot : pool_stats_slots) {
        if (slot.pool.load(std::memory_order_relaxed) != 0 && slot.free_max.load(std::memory_order_relaxed) > (1ull << 30)) {
            pool_free = slot.free_last.load(std::memory_order_relaxed);
        }
    }
    constexpr double MB = 1.0 / (1024.0 * 1024.0);
    std::fprintf(file, "%.2f,%lld,%llu,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%lld,%.1f,%.1f,%llu,%u,%.1f\n", (now_ns - start_ns) / 1.0e9, static_cast<long long>(frame), static_cast<unsigned long long>(blocks),
                 bytes * MB, w_frame * MB, w_arm * MB, w_raster * MB, ready * MB, largest * MB, static_cast<long long>(oldest), hold_freed_bytes_total.load() * MB, hold_released_bytes_total.load() * MB,
                 static_cast<unsigned long long>(done), static_cast<u32>(Core::Vkb::GraphicsSubmits()), pool_free * MB);
    std::fflush(file);
}

/// BeginFrame: runs the game's delayed delete tick, then releases the held frees the raster thread is done with.
u64 PS4_SYSV_ABI BeginFrameTick(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64) {
    static const u64 original = Core::GuestHooks::OriginalEntry("B0_SwapChainBeginFrame");
    if (original == 0) {
        return 0;
    }
    const u64 result = reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, a4, a5);
    ReleaseHeld(false);
    HoldTraceSample();
    static std::atomic<u32> frames{0};
    if ((frames.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        Core::DebugServer::Publish("free_hold", FreeHoldReport()); // /stats key free_hold
    }
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

u64 PS4_SYSV_ABI GomallocAlloc(u64 heap, u64 size, u64 alignment, u64 type, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::NativeMemory::Entry("GomallocAlloc");
    const bool hold = true;
    if (original == 0) {
        return RunOwned(original, heap, size, alignment, type, a4, a5); // the original runs (A17a: ours)
    }
    ReleaseHeld(false);
    u64 result = reinterpret_cast<GuestFunction6>(original)(heap, size, alignment, type, a4, a5);
    if (result == 0) {
        // the heap is dry. First the frame rule is dropped for what is held (the GPU rule stays); then this thread waits (2 s at most) for the GPU to finish the newest
        // submit a held block needs, of those already handed to the GPU (never one not submitted yet: this thread may be the one that submits it); last, everything goes (counted unsafe)
        hold_alloc_failed.fetch_add(1, std::memory_order_relaxed);
        ReleaseHeld(false, true);
        result = reinterpret_cast<GuestFunction6>(original)(heap, size, alignment, type, a4, a5);
        if (result == 0) {
            u64 newest = 0;
            {
                std::scoped_lock lock{deferred_mutex};
                newest = held_frees.empty() ? 0 : held_frees.back().need;
            }
            newest = std::min<u64>(newest, Core::Vkb::GraphicsSubmitted());
            const auto t0 = std::chrono::steady_clock::now();
            while (newest != 0 && !Core::Vkb::GraphicsSubmitDone(newest) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2)) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            ReleaseHeld(false, true);
            result = reinterpret_cast<GuestFunction6>(original)(heap, size, alignment, type, a4, a5);
        }
        if (result == 0) {
            hold_alloc_failed_twice.fetch_add(1, std::memory_order_relaxed);
            ReleaseHeld(true);
            result = reinterpret_cast<GuestFunction6>(original)(heap, size, alignment, type, a4, a5);
        }
    }
    if (result != 0) {
        const u64 block = size == 0 ? 0x40 : static_cast<u32>(static_cast<u32>(size) + 0x3f) & 0xffffffc0u;
        std::scoped_lock lock{gate_mutex};
        gate_block_size[result] = block;
    }
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

u64 PS4_SYSV_ABI GomallocFree(u64 heap, u64 address, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::NativeMemory::Entry("GomallocFree");
    Core::A18::CensusFree(address); // A18 step 3 census (TLG_A18_CENSUS=1)
    if (Core::A18::PhantomFree(address) || Core::A18::ArenaFree(address)) { // A18: an address-less texture's address / an arena block goes back to our range
        return 0x8000000000000000ull;
    }
    const u32 frames = DeferFrames();
    if (original != 0 && heap != 0 && address != 0) {
        u64 size = 0;
        {
            std::scoped_lock lock{gate_mutex};
            const auto it = gate_block_size.find(address);
            if (it != gate_block_size.end()) {
                size = it->second;
                gate_block_size.erase(it);
            }
        }
        const u64 need = RasterNeed();
        if (FreeHoldFrames() == 0 && HoldDone() >= need) {
            hold_at_once.fetch_add(1, std::memory_order_relaxed);
            return RunOwned(original, heap, address, a2, a3, a4, a5); // the original runs (A17a: ours)
        }
        std::scoped_lock lock{deferred_mutex};
        held_frees.push_back({heap, address, size, need, FreeHoldFrames() != 0 ? EngineFrame() + FreeHoldFrames() : 0, false});
        held_now.fetch_add(1, std::memory_order_relaxed);
        held_bytes += size;
        hold_freed_bytes_total.fetch_add(size, std::memory_order_relaxed);
        {
            // size census of the held frees (what makes up the held bytes): < 64 KB, < 1 MB, < 16 MB, < 64 MB, >= 64 MB, unknown
            const u32 bucket = size == 0 ? 5 : size < (64u << 10) ? 0 : size < (1u << 20) ? 1 : size < (16u << 20) ? 2 : size < (64u << 20) ? 3 : 4;
            hold_bucket_count[bucket].fetch_add(1, std::memory_order_relaxed);
            hold_bucket_bytes[bucket].fetch_add(size, std::memory_order_relaxed);
        }
        hold_count.fetch_add(1, std::memory_order_relaxed);
        hold_max_pending.store(std::max<u64>(hold_max_pending.load(), held_frees.size()), std::memory_order_relaxed);
        hold_max_bytes.store(std::max<u64>(hold_max_bytes.load(), held_bytes), std::memory_order_relaxed);
        return 0x8000000000000000ull; // the free runs later (ReleaseHeld)
    }
    if (frames == 0 || original == 0 || heap == 0 || address == 0) {
        return RunOwned(original, heap, address, a2, a3, a4, a5); // the original runs (A17a: ours)
    }
    {
        // TLG_DEFER_HEAP=garlic|onion|other: only the frees of that heap are held (default all); the device keeps the garlic heap at +0x100b8 and the onion heap at +0x100e8
        static const std::string only = std::string(Core::Diag::Text("TLG_DEFER_HEAP", ""));
        if (!only.empty()) {
            const u64 holder = Binding::GameVariable<u64>(At::GraphicsLibraryDevice);
            const char* kind = holder == 0 ? "other" : heap == Rd<u64>(holder, offsetof(Binding::GraphicsDevice, garlic_heap)) ? "garlic" : heap == Rd<u64>(holder, offsetof(Binding::GraphicsDevice, onion_heap)) ? "onion" : "other";
            if (only != kind) {
                return RunOwned(original, heap, address, a2, a3, a4, a5); // A17a: ours
            }
        }
    }
    std::vector<DeferredFree> forced;
    {
        std::scoped_lock lock{deferred_mutex};
        deferred_frees.push_back({heap, address, EngineFrame() + frames, deferred_count.fetch_add(1, std::memory_order_relaxed)});
        deferred_max_pending.store(std::max<u64>(deferred_max_pending.load(), deferred_frees.size()), std::memory_order_relaxed);
        while (deferred_frees.size() > DeferredMax) {
            forced.push_back(deferred_frees.front());
            deferred_frees.pop_front();
        }
    }
    for (const auto& entry : forced) {
        reinterpret_cast<GuestFunction6>(original)(entry.heap, entry.address, 0, 0, 0, 0);
        deferred_forced.fetch_add(1, std::memory_order_relaxed);
    }
    (void)a2, (void)a3, (void)a4, (void)a5;
    return 0x8000000000000000ull; // the free is skipped (done later)
}

void DrainDeferredFrees() {
    static const u64 original = Core::NativeMemory::Entry("GomallocFree");
    ReleaseHeld(false);
    if (DeferFrames() == 0 || original == 0) {
        return;
    }
    const s64 frame = EngineFrame();
    std::vector<DeferredFree> due;
    {
        std::scoped_lock lock{deferred_mutex};
        while (!deferred_frees.empty() && deferred_frees.front().due_frame <= frame) {
            due.push_back(deferred_frees.front());
            deferred_frees.pop_front();
        }
    }
    for (const auto& entry : due) {
        reinterpret_cast<GuestFunction6>(original)(entry.heap, entry.address, 0, 0, 0, 0);
        deferred_released.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace Core::NativeDevice
