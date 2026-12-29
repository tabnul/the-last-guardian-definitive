// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/vk/vk_state_objects.h"

#include <algorithm>
#include <array>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "arico/device/draw_state.h"
#include "arico/device/work_counters.h"
#include "arico/vk/vk_convert.h"
#include "arico/vk/vk_fixed_state.h"

namespace Core::Vk {

namespace {

constexpr std::array<vk::StencilOp, 8> StencilOps{
    vk::StencilOp::eKeep,
    vk::StencilOp::eZero,
    vk::StencilOp::eReplace,
    vk::StencilOp::eIncrementAndClamp,
    vk::StencilOp::eDecrementAndClamp,
    vk::StencilOp::eInvert,
    vk::StencilOp::eIncrementAndWrap,
    vk::StencilOp::eDecrementAndWrap,
};
/// The game's comparison functions are 1 based (never .. always).
constexpr std::array<vk::CompareOp, 9> CompareOps{
    vk::CompareOp::eNever,        vk::CompareOp::eNever,   vk::CompareOp::eLess,
    vk::CompareOp::eEqual,        vk::CompareOp::eLessOrEqual, vk::CompareOp::eGreater,
    vk::CompareOp::eNotEqual,     vk::CompareOp::eGreaterOrEqual, vk::CompareOp::eAlways,
};

template <typename T, size_t N>
bool Pick(const std::array<T, N>& table, u32 index, T& out, u32 first = 0) {
    if (index < first || index >= N) {
        return false;
    }
    out = table[index];
    return true;
}

struct Entry {
    NativeDraw::DrawStateKey key{};
    VkbVulkan::FixedState state;
};
std::mutex mutex;
std::unordered_multimap<u64, std::unique_ptr<Entry>> states; ///< every state a draw had so far; the entries are never freed

/// `state` in Vulkan's terms; false when it holds a number Vulkan has nothing for.
bool Translate(const NativeDraw::DrawState& state, VkbVulkan::FixedState& s) {
    s = VkbVulkan::DefaultFixedState();
    // the game never changes these: colour writes on, no logic operation, lines one pixel wide
    s.color_enabled = true;
    s.logic_op_enabled = false;
    s.logic_op = vk::LogicOp::eCopy;
    s.line_width = 1.0f;
    for (u32 i = 0; i < state.targets.size(); ++i) {
        const auto& target = state.targets[i];
        auto& out = s.blend[i];
        out = {};
        if (target.blended) {
            out.enable = 1;
            if (!Pick(Convert::BlendFactors, target.source, out.src_color) || !Pick(Convert::BlendFactors, target.destination, out.dst_color) || !Pick(Convert::BlendOps, target.operation, out.color_op) ||
                !Pick(Convert::BlendFactors, target.source_alpha, out.src_alpha) || !Pick(Convert::BlendFactors, target.destination_alpha, out.dst_alpha) || !Pick(Convert::BlendOps, target.operation_alpha, out.alpha_op)) {
                NativeDraw::Live().fixed_null[2].fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        s.target_write_mask[i] = target.write_mask;
        if (target.alpha_exported) {
            s.alpha_not_exported &= ~(1u << i);
        } else {
            s.alpha_not_exported |= 1u << i;
        }
    }
    s.blend_constants = state.blend_factors;

    s.polygon_mode = state.wireframe ? vk::PolygonMode::eLine : vk::PolygonMode::eFill;
    s.front_face = state.front_counter_clockwise ? vk::FrontFace::eCounterClockwise : vk::FrontFace::eClockwise;
    s.depth_clip = state.depth_clip;
    // The engine never enables polygon offset (it never sets the enable bits and never writes
    // the offset values): the PS4 draws every rasterizer state without bias. The stripes once fixed with it had another cause (the comparison
    // sampler, S1 / S2, rebuilt from the engine's tables).
    s.depth_bias = false;
    s.depth_bias_constant = 0.0f;
    s.depth_bias_clamp = 0.0f;
    s.depth_bias_slope = 0.0f;
    VkbVulkan::SetFixedStateTopology(s, state.primitive, state.cull_front ? vk::CullModeFlagBits::eFront : state.cull_back ? vk::CullModeFlagBits::eBack : vk::CullModeFlagBits::eNone);
    s.clip_disabled = state.primitive == NativePrimitive::Kind::RectList;
    s.user_clip_plane_mask = 0;
    s.degamma = false;
    s.viewport_empty = false;

    s.depth_test = state.depth_test;
    s.depth_write = state.depth_write;
    // a description that was never filled in (depth test off, function 0) reads as "never", which the disabled test ignores
    if (!Pick(CompareOps, state.depth_function, s.depth_compare, s.depth_test ? 1u : 0u)) {
        NativeDraw::Live().fixed_null[5].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    s.stencil_test = state.stencil_test;
    const auto face = [&](const NativeDraw::DrawState::Face& from, VkbVulkan::StencilOps& to) {
        return Pick(StencilOps, from.fail, to.fail_op) && Pick(StencilOps, from.depth_fail, to.depth_fail_op) && Pick(StencilOps, from.pass, to.pass_op) &&
               Pick(CompareOps, from.function, to.compare_op, s.stencil_test ? 1u : 0u);
    };
    if (!face(state.front, s.stencil_front_ops) || !face(state.back, s.stencil_back_ops)) {
        NativeDraw::Live().fixed_null[6].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    s.stencil_reference = {state.stencil_reference, state.stencil_reference};
    s.stencil_write_mask = {state.stencil_write_mask, state.stencil_write_mask};
    s.stencil_compare_mask = {state.stencil_read_mask, state.stencil_read_mask};
    s.depth_target = state.depth_target;
    s.stencil_target = state.stencil_target;

    // the viewport on whole pixels, and the scissor over the same pixels
    const auto [x, y, w, h, z_near, z_far] = state.viewport;
    const auto to_u32 = [](float f) { return static_cast<u32>(static_cast<s64>(f)); };
    const u32 left = to_u32(x);
    const u32 top = to_u32(y);
    const u32 right = to_u32(x + w);
    const u32 bottom = to_u32(y + h);
    const float width = static_cast<float>(static_cast<s32>(right - left));
    const float height = static_cast<float>(static_cast<s32>(bottom) - static_cast<s32>(top));
    s.viewport_count = 1;
    const float x_scale = width * 0.5f;
    s.transform = {
        .x_offset = static_cast<float>(left) + x_scale,
        .x_scale = x_scale,
        .y_offset = static_cast<float>(top) + height * 0.5f,
        .y_scale = height * -0.5f,
    };
    s.viewports[0] = vk::Viewport{
        .x = static_cast<float>(left),
        .y = static_cast<float>(top) + height,
        .width = width,
        .height = -height,
        .minDepth = z_near,
        .maxDepth = z_near + (z_far - z_near),
    };
    // (the PS4 holds the scissor in 16 bits; a corner outside the picture does not add to its size)
    const auto size = [](u32 first, u32 last) { return static_cast<u32>(std::max<s16>(0, static_cast<s16>(last)) - std::max<s16>(0, static_cast<s16>(first))); };
    s.scissors[0] = vk::Rect2D{.offset = {static_cast<s16>(left), static_cast<s16>(top)}, .extent = {size(left, right), size(top, bottom)}};
    return true;
}

} // namespace

const VkbVulkan::FixedState* FixedStateOf(u64 ctx) {
    NativeDraw::DrawStateKey key;
    if (!NativeDraw::DrawStateKeyOf(ctx, key)) {
        return nullptr;
    }
    u64 hash = 0xcbf29ce484222325ull;
    for (const u64 word : key) {
        hash = (hash ^ word) * 0x100000001b3ull;
    }
    std::lock_guard lock{mutex};
    for (auto [it, end] = states.equal_range(hash); it != end; ++it) {
        if (it->second->key == key) {
            return &it->second->state;
        }
    }
    if (states.size() >= 16384) {
        NativeDraw::Live().fixed_null[1].fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    auto entry = std::make_unique<Entry>();
    entry->key = key;
    NativeDraw::DrawState state;
    if (!NativeDraw::ReadDrawState(ctx, state) || !Translate(state, entry->state)) {
        return nullptr;
    }
    const VkbVulkan::FixedState* result = &entry->state;
    states.emplace(hash, std::move(entry));
    return result;
}

} // namespace Core::Vk
