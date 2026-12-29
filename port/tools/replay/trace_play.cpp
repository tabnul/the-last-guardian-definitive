// SPDX-License-Identifier: GPL-2.0-or-later
#include "tools/replay/trace_play.h"

namespace Core::Trace {

using Device::Call;
using Device::Result;

const char* Player::LeftOut(Call call) {
    switch (call) {
    case Call::UpdateTexture:
    case Call::WriteTexture:
    case Call::LoadMemory:
    case Call::MoveTexture: return "the texture's new contents are in the file themselves";
    case Call::ReadTexture:
    case Call::PrepareReadback: return "nobody reads the texture back";
    case Call::Present: return "there is no window";
    default: return nullptr;
    }
}

void Player::Check(const Device::VertexLayoutDescription& layout) {
    for (const Device::VertexElement& element : layout.elements) {
        if (vertex_format && !vertex_format(element.format)) {
            refused = "a vertex layout with DXGI format " + std::to_string(element.format) + ", which the replay does not know";
        }
    }
}

/// Reads the arguments, then makes the call with them
template <Call call, class Do>
Result Player::Read(Unpack& in, Do&& make) {
    Arguments<call> a;
    a.Go(in);
    if constexpr (call == Call::CreateVertexLayout) {
        Check(a.d);
    }
    if (!in.Whole() || !refused.empty() || only_read || LeftOut(call) != nullptr) {
        return Result::Nothing;
    }
    if constexpr (requires { a.queue.value; }) {
        queues.insert(static_cast<u8>(a.queue.value));
    }
    return make(a);
}

bool Player::PlayCall(std::span<const u8> block, Made& made, std::string& error) {
    Unpack in{block, place};
    in.Raw(made.call), in.Raw(made.recorded);
    if (!in.Ok() || made.call >= Call::Count_) {
        error = "a call with an unknown number";
        return false;
    }
    made.left_out = LeftOut(made.call) != nullptr;
    const auto unit = [&](u64 recorded) {
        const auto it = units.find(recorded);
        return it != units.end() ? it->second : 0; // (one from before the frame: its label belongs to nobody else here)
    };
    const auto run = [&]() -> Result {
        switch (made.call) {
#define PLAY(name, ...) \
    case Call::name: return Read<Call::name>(in, [&](auto& a) { return device.name(__VA_ARGS__); });
            PLAY(CreateBuffer, a.d)
            PLAY(CreateTexture, a.d)
            PLAY(CreateView, a.d)
            PLAY(CreateSampler, a.d)
            PLAY(CreateBlendState, a.d)
            PLAY(CreateRasterizerState, a.d)
            PLAY(CreateDepthStencilState, a.d)
            PLAY(CreateVertexLayout, a.d)
            PLAY(CreateShader, a.d)
            PLAY(Destroy, a.id)
            PLAY(MapBuffer, a.map)
            PLAY(UnmapBuffer, a.memory)
            PLAY(WriteBuffer, a.write)
            PLAY(ShareBuffer, a.buffer)
            PLAY(MoveRange, a.destination, a.source, a.bytes)
            PLAY(ClearColor, a.queue, a.view, a.color)
            PLAY(ClearDepthStencil, a.queue, a.view, a.depth, a.stencil, a.depth_value, a.stencil_value)
            PLAY(FillRange, a.queue, a.destination, a.value)
            PLAY(FillPattern, a.queue, a.destination, a.pattern)
            PLAY(CopyRange, a.queue, a.destination, a.source)
            PLAY(CopySubresource, a.queue, a.destination, a.destination_subresource, a.source, a.source_subresource)
            PLAY(CopyTexture, a.queue, a.destination, a.source)
            PLAY(CopyTextureLayer, a.queue, a.destination, a.destination_layer, a.source, a.source_layer, a.mip)
            PLAY(CopyCounter, a.queue, a.destination, a.counter)
            PLAY(Dispatch, a.queue, a.state, a.arguments)
            PLAY(BeginOcclusionQuery, a.queue, a.result)
            PLAY(EndOcclusionQuery, a.queue, a.result)
            PLAY(WriteLabel, a.queue, a.label, a.words, unit(a.unit))
            PLAY(Wait, a.queue, a.label)
            PLAY(CopyDma, a.queue, a.copy)
            PLAY(Submit, a.queue, a.pipe)
            PLAY(UpdateTexture, a.texture, a.subresource)
            PLAY(PrepareReadback, a.texture, a.subresource)
            PLAY(MoveTexture, a.queue, a.to, a.from, a.first_mip)
#undef PLAY
        case Call::Draw:
            return Read<Call::Draw>(in, [&](auto& a) {
                a.state.program.state = fixed_state ? fixed_state(a.fixed) : 0;
                return device.Draw(a.queue, a.state, a.arguments);
            });
        case Call::BeginLabelUnit:
            return Read<Call::BeginLabelUnit>(in, [&](auto& a) {
                units[a.unit] = device.BeginLabelUnit(a.label);
                return Result::Done;
            });
        case Call::Signal:
            return Read<Call::Signal>(in, [&](auto& a) {
                a.fence.interrupt = false; // it wakes a thread of the game
                return device.Signal(a.queue, a.fence, unit(a.unit));
            });
        case Call::WriteTexture: return Read<Call::WriteTexture>(in, [](auto&) { return Result::Nothing; });
        case Call::ReadTexture: return Read<Call::ReadTexture>(in, [](auto&) { return Result::Nothing; });
        case Call::LoadMemory: return Read<Call::LoadMemory>(in, [](auto&) { return Result::Nothing; });
        case Call::Present: {
            Arguments<Call::Present> a;
            a.Go(in);
            made.presented = a.texture;
            return Result::Nothing;
        }
        case Call::Count_: break;
        }
        return Result::NotBuilt;
    };
    made.answer = run();
    if (!in.Whole()) {
        error = std::string{"the arguments of a "} + Device::Counts(made.call).name + " call do not have the expected size";
        return false;
    }
    if (!refused.empty()) {
        error = refused;
        return false;
    }
    return true;
}

bool Player::PlayObject(std::span<const u8> block, std::string& error) {
    Unpack in{block, place};
    ObjectKind kind{};
    in.Raw(kind);
    const auto make = [&](auto description, auto create) {
        Row(in, description);
        if constexpr (std::is_same_v<decltype(description), Device::VertexLayoutDescription>) {
            Check(description);
        }
        if (in.Whole() && refused.empty() && !only_read) {
            create(description);
        }
    };
    switch (kind) {
    case ObjectKind::Buffer: make(Device::BufferDescription{}, [&](const auto& d) { (void)device.CreateBuffer(d); }); break;
    case ObjectKind::Texture: make(Device::TextureDescription{}, [&](const auto& d) { (void)device.CreateTexture(d); }); break;
    case ObjectKind::View: make(Device::ViewDescription{}, [&](const auto& d) { (void)device.CreateView(d); }); break;
    case ObjectKind::Sampler: make(Device::SamplerDescription{}, [&](const auto& d) { (void)device.CreateSampler(d); }); break;
    case ObjectKind::Blend: make(Device::BlendDescription{}, [&](const auto& d) { (void)device.CreateBlendState(d); }); break;
    case ObjectKind::Rasterizer: make(Device::RasterizerDescription{}, [&](const auto& d) { (void)device.CreateRasterizerState(d); }); break;
    case ObjectKind::DepthStencil: make(Device::DepthStencilDescription{}, [&](const auto& d) { (void)device.CreateDepthStencilState(d); }); break;
    case ObjectKind::VertexLayout: make(Device::VertexLayoutDescription{}, [&](const auto& d) { (void)device.CreateVertexLayout(d); }); break;
    case ObjectKind::Shader: make(Device::ShaderDescription{}, [&](const auto& d) { (void)device.CreateShader(d); }); break;
    case ObjectKind::Count: break;
    }
    if (!in.Whole() || kind >= ObjectKind::Count) {
        error = "an object's description cannot be read";
        return false;
    }
    if (!refused.empty()) {
        error = refused;
        return false;
    }
    return true;
}

} // namespace Core::Trace
