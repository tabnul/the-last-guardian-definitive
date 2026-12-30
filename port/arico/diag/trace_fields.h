// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

#include "arico/device/device_interface.h"

/// The device interface's descriptions and arguments as bytes, field by field (so no padding and no pointer gets into a file). Every struct has its fields listed once, in
/// `Fields`; the recorder writes with it (`Pack`) and tools/replay reads with it (`Unpack`).
///
/// Addresses of game memory go through `Range` and `Address`, so that the reader can find all of them and put its own in their place.
namespace Core::Trace {

class Pack {
public:
    static constexpr bool Reads = false;
    std::vector<u8> bytes;

    template <class T>
        requires std::is_trivially_copyable_v<T>
    void Raw(const T& value) {
        Bytes(&value, sizeof(value));
    }
    void Flag(const bool& value) { Raw<u8>(value ? 1 : 0); }
    void Address(const u64& address, u64 /*bytes*/) { Raw(address); }
    void Range(const Device::MemoryRange& range) { Raw(range.address), Raw(range.bytes); }
    template <class T>
    void List(const std::span<const T>& items);
    void Bytes(const void* data, u64 count) {
        const u8* const p = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), p, p + count);
    }
};

class Unpack {
public:
    static constexpr bool Reads = true;
    /// Told every range of game memory that is read; what it returns takes the place of the address. Empty: the addresses stay.
    using Place = std::function<u64(u64 address, u64 bytes)>;

    explicit Unpack(std::span<const u8> bytes_, Place place_ = {}) : bytes{bytes_}, place{std::move(place_)} {}

    template <class T>
        requires std::is_trivially_copyable_v<T>
    void Raw(T& value) {
        if (const u8* const from = Take(sizeof(T))) {
            std::memcpy(&value, from, sizeof(T));
        } else {
            value = T{};
        }
    }
    void Flag(bool& value) {
        u8 byte = 0;
        Raw(byte);
        value = byte != 0;
    }
    void Address(u64& address, u64 count) {
        Raw(address);
        if (address != 0 && place && ok) {
            address = place(address, count);
        }
    }
    void Range(Device::MemoryRange& range) {
        Raw(range.address), Raw(range.bytes);
        if (range.address != 0 && place && ok) {
            range.address = place(range.address, range.bytes);
        }
    }
    template <class T>
    void List(std::span<const T>& items);
    /// The next bytes, where they are; null (and nothing more is right) when there are not so many left
    const u8* Take(u64 count) {
        if (!ok || count > bytes.size() - at) {
            ok = false;
            return nullptr;
        }
        const u8* const from = bytes.data() + at;
        at += count;
        return from;
    }
    [[nodiscard]] bool Ok() const { return ok; }                       ///< everything asked for was there
    [[nodiscard]] bool Whole() const { return ok && at == bytes.size(); } ///< and nothing is left

private:
    std::span<const u8> bytes;
    size_t at{};
    bool ok{true};
    Place place;
    std::deque<std::shared_ptr<void>> kept; ///< what the spans that were read point to; lives as long as this does
};

/// A plain number, or a struct of plain numbers without padding
template <class IO, class T>
    requires(std::is_arithmetic_v<T> || std::is_enum_v<T>)
void Fields(IO& io, T& v) {
    io.Raw(v);
}
template <class IO, class T, size_t N>
void Fields(IO& io, std::array<T, N>& v) {
    for (T& item : v) {
        Fields(io, item);
    }
}
template <class IO>
void Fields(IO& io, Device::BufferId& v) { io.Raw(v.value); }
template <class IO>
void Fields(IO& io, Device::TextureId& v) { io.Raw(v.value); }
template <class IO>
void Fields(IO& io, Device::ViewId& v) { io.Raw(v.value); }
template <class IO>
void Fields(IO& io, Device::StateId& v) { io.Raw(v.value); }
template <class IO>
void Fields(IO& io, Device::ShaderId& v) { io.Raw(v.value); }
template <class IO>
void Fields(IO& io, Device::QueueId& v) { io.Raw(v.value); }
template <class IO>
void Fields(IO& io, Device::MemoryRange& v) { io.Range(v); }

/// Several fields in a row; a bool is one byte
template <class IO, class... T>
void Row(IO& io, T&... v) {
    const auto one = [&](auto& field) {
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(field)>, bool>) {
            io.Flag(field);
        } else {
            Fields(io, field);
        }
    };
    (one(v), ...);
}

template <class IO>
void Fields(IO& io, Device::BufferDescription& v) { Row(io, v.id, v.memory, v.usage, v.bind, v.cpu_access, v.misc, v.element_bytes); }
template <class IO>
void Fields(IO& io, Device::TextureDescription& v) {
    Row(io, v.id, v.memory, v.kind, v.width, v.height, v.depth, v.mips, v.layers, v.samples, v.format, v.usage, v.bind, v.cpu_access, v.misc);
}
template <class IO>
void Fields(IO& io, Device::ViewDescription& v) { Row(io, v.id, v.kind, v.buffer, v.texture, v.format, v.dimension, v.range, v.swizzle, v.whole); }
template <class IO>
void Fields(IO& io, Device::SamplerDescription& v) { Row(io, v.id, v.filter, v.address, v.lod_bias, v.max_anisotropy, v.comparison, v.border, v.min_lod, v.max_lod); }
template <class IO>
void Fields(IO& io, Device::BlendTarget& v) {
    Row(io, v.enabled, v.source, v.destination, v.operation, v.source_alpha, v.destination_alpha, v.operation_alpha, v.write_mask);
}
template <class IO>
void Fields(IO& io, Device::BlendDescription& v) { Row(io, v.id, v.alpha_to_coverage, v.independent, v.targets); }
template <class IO>
void Fields(IO& io, Device::RasterizerDescription& v) {
    Row(io, v.id, v.wireframe, v.cull, v.front_counter_clockwise, v.depth_bias, v.depth_bias_clamp, v.slope_scaled_depth_bias, v.depth_clip);
}
template <class IO>
void Fields(IO& io, Device::StencilFace& v) { Row(io, v.fail, v.depth_fail, v.pass, v.function); }
template <class IO>
void Fields(IO& io, Device::DepthStencilDescription& v) {
    Row(io, v.id, v.depth_test, v.depth_write, v.depth_function, v.stencil_test, v.stencil_read_mask, v.stencil_write_mask, v.front, v.back);
}
template <class IO>
void Fields(IO& io, Device::VertexElement& v) { Row(io, v.slot, v.offset, v.format, v.location, v.instance_step); }
template <class IO>
void Fields(IO& io, Device::VertexLayoutDescription& v) {
    Row(io, v.id);
    io.List(v.elements);
}
template <class IO>
void Fields(IO& io, Device::ShaderDescription& v) {
    Row(io, v.id, v.stage, v.code_hash);
    io.List(v.code);
}

template <class IO>
void Fields(IO& io, Device::BufferMap& v) { Row(io, v.buffer, v.type, v.usage, v.memory, v.own_memory); }
template <class IO>
void Fields(IO& io, Device::BufferWrite& v) { Row(io, v.buffer, v.memory, v.writer); }
template <class IO>
void Fields(IO& io, Device::BufferBinding& v) { Row(io, v.slot, v.buffer, v.memory, v.stride, v.offset); }
template <class IO>
void Fields(IO& io, Device::ViewBinding& v) { Row(io, v.slot, v.view, v.counter_start, v.counter, v.buffer, v.memory, v.offset, v.size, v.ended); }
template <class IO>
void Fields(IO& io, Device::SamplerBinding& v) { Row(io, v.slot, v.sampler); }
template <class IO>
void Fields(IO& io, Device::StageBindings& v) {
    Row(io, v.shader);
    io.List(v.constants);
    io.List(v.views);
    io.List(v.samplers);
    io.List(v.write_views);
    io.List(v.user_words);
}
/// Of a program only which one it is: the number of its Program block. `state` and `fast` belong to the running game.
template <class IO>
void Fields(IO& io, Device::ProgramId& v) { io.Raw(v.value); }
template <class IO>
void Fields(IO& io, Device::Viewport& v) { Row(io, v.x, v.y, v.width, v.height, v.min_depth, v.max_depth); }
template <class IO>
void Fields(IO& io, Device::DrawState& v) {
    Row(io, v.program, v.vertex, v.pixel, v.vertex_layout);
    io.List(v.vertex_buffers);
    Row(io, v.index_buffer, v.index_32bit, v.topology, v.targets, v.depth_target, v.blend, v.blend_factor, v.rasterizer, v.depth_stencil, v.stencil_reference, v.viewport);
}
template <class IO>
void Fields(IO& io, Device::IndirectArguments& v) { Row(io, v.buffer, v.memory, v.offset); }
template <class IO>
void Fields(IO& io, Device::DrawArguments& v) { Row(io, v.kind, v.count, v.first, v.vertex_offset, v.instances, v.indirect); }
template <class IO>
void Fields(IO& io, Device::DispatchState& v) { Row(io, v.program, v.compute); }
template <class IO>
void Fields(IO& io, Device::DispatchArguments& v) { Row(io, v.x, v.y, v.z, v.is_indirect, v.indirect); }

/// How much memory a signal writes
[[nodiscard]] constexpr u64 SignalBytes(const NativeSync::Fence& fence) {
    return fence.source == NativeSync::Source::None ? 0 : fence.source == NativeSync::Source::GdsCopy ? fence.gds_dwords * 4ull : 8;
}
/// An address of game memory, or (when `bytes` is 0) a number that only looks like one
template <class IO>
void AddressOf(IO& io, u64& address, u64 bytes) {
    if (bytes != 0) {
        io.Address(address, bytes);
    } else {
        io.Raw(address);
    }
}
template <class IO>
void Fields(IO& io, NativeSync::Fence& v) {
    Row(io, v.value, v.source, v.interrupt, v.valid, v.gds_index, v.gds_dwords);
    AddressOf(io, v.address, SignalBytes(v));
}
template <class IO>
void Fields(IO& io, NativeSync::DmaCopy& v) {
    using Kind = NativeSync::DmaCopy::Kind;
    Row(io, v.kind, v.fill, v.bytes);
    AddressOf(io, v.destination, v.kind == Kind::FillGuest || v.kind == Kind::GdsToMemory || v.kind == Kind::MemoryToMemory ? v.bytes : 0);
    AddressOf(io, v.source, v.kind == Kind::MemoryToGds || v.kind == Kind::MemoryToMemory ? v.bytes : 0);
}

template <class T>
void Pack::List(const std::span<const T>& items) {
    Raw(static_cast<u32>(items.size()));
    if constexpr (std::is_arithmetic_v<T>) {
        Bytes(items.data(), items.size_bytes());
    } else {
        for (const T& item : items) {
            Fields(*this, const_cast<T&>(item)); // (writing does not change it: `Fields` is one function for both ways)
        }
    }
}
template <class T>
void Unpack::List(std::span<const T>& items) {
    items = {};
    u32 count = 0;
    Raw(count);
    if (!ok || count > (bytes.size() - at) / (std::is_arithmetic_v<T> ? sizeof(T) : 1)) {
        ok = false;
        return;
    }
    const auto list = std::make_shared<std::vector<T>>(count);
    if constexpr (std::is_arithmetic_v<T>) {
        if (const u8* const from = Take(count * sizeof(T)); from != nullptr && count != 0) {
            std::memcpy(list->data(), from, count * sizeof(T));
        }
    } else {
        for (T& item : *list) {
            Fields(*this, item);
        }
    }
    items = *list;
    kept.push_back(list);
}

/// Appends `v` (also a bool or a number) to a block
template <class T>
void Put(Pack& out, const T& v) {
    Row(out, const_cast<T&>(v));
}

/// Which description an Object block holds: its first byte
enum class ObjectKind : u8 { Buffer, Texture, View, Sampler, Blend, Rasterizer, DepthStencil, VertexLayout, Shader, Count };

} // namespace Core::Trace
