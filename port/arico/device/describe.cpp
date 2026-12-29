// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/describe.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>

#include "arico/binding/graphics_state.h"
#include "arico/device/device.h"
#include "arico/diag/switch_reader.h"

namespace Core::Device {

namespace {

template <class Record>
const Record& At(u64 object) {
    return *reinterpret_cast<const Record*>(object);
}

/// A channel select of the game's texture descriptor (0 zero, 1 one, 4 to 7 the channels) in the interface's numbers
u8 Channel(u32 select) {
    return select >= 4 ? static_cast<u8>(select - 4) : select == 0 ? 4 : select == 1 ? 5 : 6;
}

/// D4-14: the game keeps each limit of the mip range in steps of 1/256 from 0 to just under 16; negative or not a number counts as 0
float MipLimit(float value) {
    return value >= 0.0f ? static_cast<float>(std::min(static_cast<u32>(std::min(value, 16.0f) * 256.0f), 0xfffu)) / 256.0f : 0.0f;
}

std::shared_mutex announced_mutex;
std::unordered_set<u64> announced;
std::atomic<u64> announced_epoch{1}; ///< goes up when an id leaves `announced`

template <class Create>
void AnnounceId(u64 id, Call call, Create&& create) {
    // a draw names about ten objects, and several threads draw at once: what a thread has found announced it does not look up again, unless an id left since
    struct Known {
        u64 id{}, epoch{};
    };
    static thread_local std::array<Known, 1024> known{}; // one table per kind of object (a template instance each)
    const u64 epoch = announced_epoch.load(std::memory_order_acquire); // before the lookup: an id that leaves meanwhile makes the entry old
    Known& entry = known[id & (known.size() - 1)];
    if (entry.id == id && entry.epoch == epoch) {
        return;
    }
    {
        std::shared_lock lock{announced_mutex};
        if (announced.contains(id)) {
            entry = {id, epoch};
            return;
        }
    }
    // two threads may both come here for a first use; the device takes the same description twice. It is entered only after the call: who finds it there can use it
    Route(call, create);
    std::unique_lock lock{announced_mutex};
    announced.insert(id);
}

template <class Create>
StateId Announce(u64 object, Call call, Create&& create) {
    if (object == 0) {
        return {};
    }
    const StateId id{At<Binding::GraphicsStateHeader>(object).id};
    AnnounceId(id.value, call, create);
    return id;
}

} // namespace

BufferDescription DescribeBuffer(const NativeDevice::Object& buffer) {
    return {.id = {buffer.id},
            .memory = {buffer.address, buffer.bytes},
            .usage = static_cast<Usage>(buffer.usage),
            .bind = buffer.bind,
            .cpu_access = buffer.cpu_access,
            .misc = buffer.misc,
            .element_bytes = buffer.stride};
}

TextureDescription DescribeTexture(const NativeDevice::Object& texture) {
    return {.id = {texture.id},
            .memory = {texture.address, texture.bytes},
            .kind = texture.kind == NativeDevice::Kind::Texture1D   ? TextureKind::Texture1D
                    : texture.kind == NativeDevice::Kind::Texture3D ? TextureKind::Texture3D
                                                                    : TextureKind::Texture2D,
            .width = texture.width,
            .height = texture.height,
            .depth = texture.depth,
            .mips = texture.mips,
            .layers = texture.layers,
            .samples = texture.samples,
            .format = texture.format,
            .usage = static_cast<Usage>(texture.usage),
            .bind = texture.bind,
            .cpu_access = texture.cpu_access,
            .misc = texture.misc};
}

ViewDescription DescribeView(const NativeDevice::Object& view) {
    ViewDescription out{.id = {view.id}};
    switch (view.kind) {
    case NativeDevice::Kind::UnorderedAccessView: out.kind = ViewKind::UnorderedAccess; break;
    case NativeDevice::Kind::RenderTargetView: out.kind = ViewKind::RenderTarget; break;
    case NativeDevice::Kind::DepthStencilView: out.kind = ViewKind::DepthStencil; break;
    default: out.kind = ViewKind::ShaderResource; break;
    }
    if (view.resource_kind == NativeDevice::Kind::Buffer) {
        out.buffer = {view.resource_id};
    } else {
        out.texture = {view.resource_id};
    }
    out.whole = !view.has_desc;
    if (view.has_desc) {
        out.format = view.desc[0];
        out.dimension = view.desc[1];
        std::copy_n(view.desc + 2, out.range.size(), out.range.begin());
    }
    if (out.kind == ViewKind::ShaderResource) {
        for (u32 c = 0; c < 4; ++c) {
            out.swizzle[c] = view.has_tsharp ? Channel(view.tsharp[3] >> (c * 3) & 7) : 6;
        }
    }
    return out;
}

SamplerDescription ReadSampler(u64 object) {
    const auto& s = At<Binding::SamplerState>(object);
    return {.id = {s.header.id},
            .filter = s.filter,
            .address = {s.address[0], s.address[1], s.address[2]},
            .lod_bias = 0.0f, // the game's device never uses the bias in the record
            .max_anisotropy = s.max_anisotropy,
            .comparison = s.comparison,
            .border = {}, // S2: a border is always transparent black
            .min_lod = MipLimit(s.min_lod),
            .max_lod = MipLimit(s.max_lod)};
}

BlendDescription ReadBlendState(u64 object) {
    const auto& s = At<Binding::BlendState>(object);
    BlendDescription out{.id = {s.header.id}, .alpha_to_coverage = s.alpha_to_coverage != 0, .independent = s.independent != 0};
    for (u32 i = 0; i < out.targets.size(); ++i) {
        const auto& t = s.targets[out.independent ? i : 0];
        out.targets[i] = {.enabled = t.enabled != 0,
                          .source = t.source,
                          .destination = t.destination,
                          .operation = t.operation,
                          .source_alpha = t.source_alpha,
                          .destination_alpha = t.destination_alpha,
                          .operation_alpha = t.operation_alpha,
                          .write_mask = static_cast<u8>(t.write_mask & 0xf)};
    }
    return out;
}

RasterizerDescription ReadRasterizerState(u64 object) {
    const auto& s = At<Binding::RasterizerState>(object);
    RasterizerDescription out{.id = {s.header.id},
                              .wireframe = s.fill == 2,
                              .cull = s.cull,
                              .front_counter_clockwise = s.front_counter_clockwise != 0,
                              .depth_clip = s.depth_clip != 0};
    // the game never turns the depth bias on, whatever the record says: the description's bias stays zero
    return out;
}

DepthStencilDescription ReadDepthStencilState(u64 object) {
    const auto& s = At<Binding::DepthStencilState>(object);
    const auto face = [](const Binding::DepthStencilState::Face& f) { return StencilFace{f.fail, f.depth_fail, f.pass, f.function}; };
    return {.id = {s.header.id},
            .depth_test = s.depth_test != 0,
            .depth_write = (s.depth_write & 1) != 0,
            .depth_function = s.depth_function,
            .stencil_test = (s.stencil_test & 1) != 0,
            .stencil_read_mask = s.stencil_read_mask,
            .stencil_write_mask = s.stencil_write_mask,
            .front = face(s.front),
            .back = face(s.back)};
}

VertexLayoutDescription ReadVertexLayout(u64 object, std::array<VertexElement, 32>& elements) {
    const auto& s = At<Binding::VertexLayoutState>(object);
    const u32 count = std::min<u32>(s.element_count, static_cast<u32>(elements.size()));
    for (u32 i = 0; i < count; ++i) {
        const auto& e = s.elements[i];
        elements[i] = {.slot = e.slot, .offset = e.offset, .format = e.format, .location = i, .instance_step = e.per_instance != 0 ? e.instance_step : 0};
    }
    return {.id = {s.header.id}, .elements = std::span{elements}.first(count)};
}

StateId AnnounceSampler(u64 object) {
    return Announce(object, Call::CreateSampler, [&] { return Current().CreateSampler(ReadSampler(object)); });
}
StateId AnnounceBlendState(u64 object) {
    return Announce(object, Call::CreateBlendState, [&] { return Current().CreateBlendState(ReadBlendState(object)); });
}
StateId AnnounceRasterizerState(u64 object) {
    return Announce(object, Call::CreateRasterizerState, [&] { return Current().CreateRasterizerState(ReadRasterizerState(object)); });
}
StateId AnnounceDepthStencilState(u64 object) {
    return Announce(object, Call::CreateDepthStencilState, [&] { return Current().CreateDepthStencilState(ReadDepthStencilState(object)); });
}
StateId AnnounceVertexLayout(u64 object) {
    return Announce(object, Call::CreateVertexLayout, [&] {
        std::array<VertexElement, 32> elements;
        return Current().CreateVertexLayout(ReadVertexLayout(object, elements));
    });
}

ShaderId AnnounceShader(const ShaderDescription& shader) {
    AnnounceId(shader.id.value, Call::CreateShader, [&] { return Current().CreateShader(shader); });
    return shader.id;
}

void ForgetAnnounced(u64 id) {
    std::unique_lock lock{announced_mutex};
    if (announced.erase(id) != 0) {
        announced_epoch.fetch_add(1, std::memory_order_release);
    }
}

} // namespace Core::Device
