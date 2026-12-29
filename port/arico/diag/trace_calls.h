// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/device/device.h"
#include "arico/diag/trace_fields.h"

/// What a Call block holds: the call (Device::Call, one byte), its answer (Device::Result, one byte), then the arguments in the order of `Arguments` below, then for a draw the
/// fixed-function state its program was built for (a count and the bytes).
namespace Core::Trace {

/// The arguments of every call, listed once for writing and reading
template <Device::Call call>
struct Arguments;

#define TLG_TRACE_ARGUMENTS(call, body, ...)                                                                                                                                   \
    template <>                                                                                                                                                                \
    struct Arguments<Device::Call::call> {                                                                                                                                     \
        __VA_ARGS__                                                                                                                                                            \
        template <class IO>                                                                                                                                                    \
        void Go(IO& io) body                                                                                                                                                   \
    }

TLG_TRACE_ARGUMENTS(CreateBuffer, { Row(io, d); }, Device::BufferDescription d;);
TLG_TRACE_ARGUMENTS(CreateTexture, { Row(io, d); }, Device::TextureDescription d;);
TLG_TRACE_ARGUMENTS(CreateView, { Row(io, d); }, Device::ViewDescription d;);
TLG_TRACE_ARGUMENTS(CreateSampler, { Row(io, d); }, Device::SamplerDescription d;);
TLG_TRACE_ARGUMENTS(CreateBlendState, { Row(io, d); }, Device::BlendDescription d;);
TLG_TRACE_ARGUMENTS(CreateRasterizerState, { Row(io, d); }, Device::RasterizerDescription d;);
TLG_TRACE_ARGUMENTS(CreateDepthStencilState, { Row(io, d); }, Device::DepthStencilDescription d;);
TLG_TRACE_ARGUMENTS(CreateVertexLayout, { Row(io, d); }, Device::VertexLayoutDescription d;);
TLG_TRACE_ARGUMENTS(CreateShader, { Row(io, d); }, Device::ShaderDescription d;);
TLG_TRACE_ARGUMENTS(Destroy, { Row(io, id); }, u64 id{};);
TLG_TRACE_ARGUMENTS(MapBuffer, { Row(io, map); }, Device::BufferMap map;);
TLG_TRACE_ARGUMENTS(UnmapBuffer, { Row(io, memory); }, Device::MemoryRange memory;);
TLG_TRACE_ARGUMENTS(WriteBuffer, { Row(io, write); }, Device::BufferWrite write;);
TLG_TRACE_ARGUMENTS(UpdateTexture, { Row(io, texture, subresource); }, Device::TextureId texture; u32 subresource{};);
// (the bytes of these four are not here: the texture's contents come as a Texture block before its next use)
TLG_TRACE_ARGUMENTS(WriteTexture, { Row(io, texture, subresource, row_bytes, slice_bytes, width, height); }, Device::TextureId texture; u32 subresource{}; u32 row_bytes{}; u32 slice_bytes{};
                    u32 width{}; u32 height{};);
TLG_TRACE_ARGUMENTS(ReadTexture, { Row(io, texture, subresource, row_bytes, slice_bytes); }, Device::TextureId texture; u32 subresource{}; u32 row_bytes{}; u32 slice_bytes{};);
TLG_TRACE_ARGUMENTS(LoadMemory, { Row(io, memory, texture_file); }, Device::MemoryRange memory; bool texture_file{};);
TLG_TRACE_ARGUMENTS(MoveTexture, { Row(io, queue, to, from, first_mip); }, Device::QueueId queue; Device::TextureId to, from; u32 first_mip{};);
TLG_TRACE_ARGUMENTS(PrepareReadback, { Row(io, texture, subresource); }, Device::TextureId texture; u32 subresource{};);
TLG_TRACE_ARGUMENTS(ShareBuffer, { Row(io, buffer); }, Device::BufferId buffer;);
TLG_TRACE_ARGUMENTS(MoveRange,
                    {
                        Row(io, bytes);
                        AddressOf(io, destination, bytes);
                        AddressOf(io, source, bytes);
                    },
                    u64 destination{}; u64 source{}; u64 bytes{};);
TLG_TRACE_ARGUMENTS(ClearColor, { Row(io, queue, view, color); }, Device::QueueId queue; Device::ViewId view; std::array<float, 4> color{};);
TLG_TRACE_ARGUMENTS(ClearDepthStencil, { Row(io, queue, view, depth, stencil, depth_value, stencil_value); }, Device::QueueId queue; Device::ViewId view; bool depth{}; bool stencil{};
                    float depth_value{}; u8 stencil_value{};);
TLG_TRACE_ARGUMENTS(FillRange, { Row(io, queue, destination, value); }, Device::QueueId queue; Device::MemoryRange destination; u32 value{};);
TLG_TRACE_ARGUMENTS(FillPattern, { Row(io, queue, destination, pattern); }, Device::QueueId queue; Device::MemoryRange destination; Device::MemoryRange pattern;);
TLG_TRACE_ARGUMENTS(CopyRange,
                    {
                        Row(io, queue, source);
                        AddressOf(io, destination, source.bytes);
                    },
                    Device::QueueId queue; u64 destination{}; Device::MemoryRange source;);
TLG_TRACE_ARGUMENTS(CopySubresource, { Row(io, queue, destination, destination_subresource, source, source_subresource); }, Device::QueueId queue; Device::TextureId destination;
                    u32 destination_subresource{}; Device::TextureId source; u32 source_subresource{};);
TLG_TRACE_ARGUMENTS(CopyTexture, { Row(io, queue, destination, source); }, Device::QueueId queue; Device::TextureId destination; Device::TextureId source;);
TLG_TRACE_ARGUMENTS(CopyTextureLayer, { Row(io, queue, destination, destination_layer, source, source_layer, mip); }, Device::QueueId queue; Device::TextureId destination; u32 destination_layer{};
                    Device::TextureId source; u32 source_layer{}; u32 mip{};);
TLG_TRACE_ARGUMENTS(CopyCounter,
                    {
                        Row(io, queue, counter);
                        AddressOf(io, destination, 4);
                    },
                    Device::QueueId queue; u64 destination{}; u32 counter{};);
TLG_TRACE_ARGUMENTS(Draw,
                    {
                        Row(io, queue, state, arguments);
                        io.List(fixed);
                    },
                    Device::QueueId queue; Device::DrawState state; Device::DrawArguments arguments; std::span<const u8> fixed;);
TLG_TRACE_ARGUMENTS(Dispatch, { Row(io, queue, state, arguments); }, Device::QueueId queue; Device::DispatchState state; Device::DispatchArguments arguments;);
constexpr u64 QueryResultBytes = 256; ///< at most what one query's answer takes
TLG_TRACE_ARGUMENTS(BeginOcclusionQuery,
                    {
                        Row(io, queue);
                        AddressOf(io, result, QueryResultBytes);
                    },
                    Device::QueueId queue; u64 result{};);
TLG_TRACE_ARGUMENTS(EndOcclusionQuery,
                    {
                        Row(io, queue);
                        AddressOf(io, result, QueryResultBytes);
                    },
                    Device::QueueId queue; u64 result{};);
TLG_TRACE_ARGUMENTS(BeginLabelUnit,
                    {
                        AddressOf(io, label, 8);
                        Row(io, unit);
                    },
                    u64 label{}; u64 unit{};); // (`unit`: the number the game got)
TLG_TRACE_ARGUMENTS(Signal, { Row(io, queue, fence, unit); }, Device::QueueId queue; NativeSync::Fence fence; u64 unit{};);
TLG_TRACE_ARGUMENTS(WriteLabel,
                    {
                        Row(io, queue, unit);
                        io.List(words);
                        AddressOf(io, label, words.size_bytes());
                    },
                    Device::QueueId queue; u64 label{}; std::span<const u32> words; u64 unit{};);
TLG_TRACE_ARGUMENTS(Wait,
                    {
                        Row(io, queue);
                        AddressOf(io, label, 8);
                    },
                    Device::QueueId queue; u64 label{};);
TLG_TRACE_ARGUMENTS(CopyDma, { Row(io, queue, copy); }, Device::QueueId queue; NativeSync::DmaCopy copy;);
TLG_TRACE_ARGUMENTS(Submit, { Row(io, queue, pipe); }, Device::QueueId queue; u32 pipe{};);
/// `texture`: the texture whose picture the game presented (not an argument of the game's call: the recorder finds it)
TLG_TRACE_ARGUMENTS(Present, { Row(io, texture, buffer_index); }, Device::TextureId texture; u32 buffer_index{};);

#undef TLG_TRACE_ARGUMENTS

template <Device::Call call>
[[nodiscard]] std::vector<u8> PackCall(Device::Result answer, const Arguments<call>& arguments) {
    Pack out;
    out.Raw(call), out.Raw(answer);
    const_cast<Arguments<call>&>(arguments).Go(out);
    return std::move(out.bytes);
}

} // namespace Core::Trace
