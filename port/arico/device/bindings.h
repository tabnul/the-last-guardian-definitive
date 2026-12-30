// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <span>
#include <vector>

#include "arico/device/device_interface.h"

/// Hook side: what one shader stage has bound, read from the game's context at the moment of a draw or dispatch. No Vulkan here.
namespace Core::Device::Hooks {

/// A binding place a shader reads. The numbers are the ones the shader's own input table uses.
enum class SlotKind : u8 { View = 1, Sampler = 2, Constant = 3, WriteView = 4 };
struct SlotUse {
    SlotKind kind{};
    u16 slot{};
    bool operator==(const SlotUse&) const = default;
};

/// Where a context keeps the tables of one stage: addresses in game memory, zero for a table the stage does not have
struct StageTables {
    u64 constants{}, views{}, samplers{}, write_views{};
    u64 counter_starts{};
    u32 view_count{};   ///< entries of `views`; the other tables have 16, `write_views` 8
    u32 counter_base{}; ///< where the context's counters start, in bytes of the memory all counters share
};
/// `context`: a GraphicsContext
[[nodiscard]] StageTables VertexTables(u64 context);
[[nodiscard]] StageTables PixelTables(u64 context);
[[nodiscard]] StageTables ComputeTables(u64 context);
/// `context`: an AsyncContext
[[nodiscard]] StageTables AsyncTables(u64 context);

/// What the spans of a StageBindings point at; kept by the caller and used again, so that a draw allocates nothing once it is warm
struct StageStorage {
    std::vector<BufferBinding> constants;
    std::vector<ViewBinding> views, write_views;
    std::vector<SamplerBinding> samplers;
};

/// Reads the slots `uses` names and nothing else: an unused slot may hold an old or meaningless value. A slot with no object is left out.
/// `counters`: a bit per write view whose counter the shader uses; it gets its start value unless the game wants it kept.
/// Samplers are announced to the device on their first use.
[[nodiscard]] StageBindings ReadStage(const StageTables& tables, std::span<const SlotUse> uses, u32 counters, StageStorage& storage);

/// Everything of a draw that is neither a stage's binding nor a state object: vertex and index buffers, topology, targets, blend factor, stencil reference and viewport.
/// `context`: a GraphicsContext. `vertex_buffers` holds what the state's span points at. The index buffer stays empty when its format is none of the two there are.
/// `with_vertex_buffers` false: the vertex shader reads its vertices itself, and the vertex buffers are left out.
/// Returns how many indices the index buffer has.
u32 ReadInputs(u64 context, DrawState& state, std::vector<BufferBinding>& vertex_buffers, bool with_vertex_buffers = true);
/// A whole buffer, by the address of its record; empty for an address that cannot be one
[[nodiscard]] BufferBinding ReadBuffer(u64 object);

} // namespace Core::Device::Hooks
