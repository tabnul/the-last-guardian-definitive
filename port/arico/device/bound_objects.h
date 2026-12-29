// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <bit>

#include "base/types.h"

/// What the Vulkan side needs to know about the shaders, views and states the game has bound, read from the game's own objects: which pipeline a draw or dispatch needs, and
/// which of the shader's inputs decide that. (What the game bound as resources comes from bindings.h.)
namespace Core::Device::Bound {

inline u64 Mix(u64 h, u64 v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

/// The number the game gave an object, never used again after it is gone; 0 for no object
[[nodiscard]] u64 NumberOf(u64 object);

/// A bound object in what can change a compiled shader: a view's format and shape, and its resource's kind, format, layers and samples, or a buffer's flags and structure size
/// (no sizes)
[[nodiscard]] u64 ClassOf(u64 object);
/// The same, remembered per thread by the object and its number: none of it changes while the object lives
[[nodiscard]] u64 ClassOfKnown(u64 object);

/// The code of a shader as the game keeps it, 0 = never loaded, and the register words that go with it
[[nodiscard]] u64 BinaryOf(u64 shader);
[[nodiscard]] u64 RegistersOf(u64 shader);
/// The vertex shader's register for the first vertex, 0 = it names none
[[nodiscard]] u32 FirstVertexRegister(u64 vertex_shader);
/// The places an indirect draw puts the first vertex (low half) and the first instance (high half) for this vertex shader; 0 = nowhere
[[nodiscard]] u32 IndirectRegisters(u64 vertex_shader);
/// A bit per slot: the views and the write views the shader uses
[[nodiscard]] std::array<u64, 2> ViewsUsed(u64 shader);
[[nodiscard]] u32 WriteViewsUsed(u64 shader);

template <class Do>
void ForEachSlot(const std::array<u64, 2>& used, Do&& action) {
    for (u32 half = 0; half < 2; ++half) {
        for (u64 bits = used[half]; bits != 0; bits &= bits - 1) {
            action(half * 64 + static_cast<u32>(std::countr_zero(bits)));
        }
    }
}

struct DrawShaders {
    u64 vertex{}, pixel{};
};
[[nodiscard]] DrawShaders ReadDrawShaders(u64 context);
/// Something besides a vertex and a pixel shader takes part in the draw
[[nodiscard]] bool OtherStages(u64 context, u64 vertex_shader);
[[nodiscard]] u64 VertexLayout(u64 context);
[[nodiscard]] u64 DepthView(u64 context);
/// The object in a view slot of a stage (0 vertex, 1 pixel, 5 compute)
[[nodiscard]] u64 ViewInSlot(u64 context, u32 stage, u32 slot);
/// Where the game keeps the description a view was made from
[[nodiscard]] u64 DescriptionOf(u64 view);

/// Everything a draw's pipeline depends on, except the numbers of the colour target views: the same words mean the same pipeline
using DrawWords = std::array<u64, 24>;
void ReadDrawWords(u64 context, u32 kind, const DrawShaders& shaders, DrawWords& words);

/// The compute shader of the context, or of the async one
[[nodiscard]] u64 ComputeShader(u64 context, bool async);
/// The key of the compiled form of that shader: its number and the class of every object in the slots it uses
[[nodiscard]] u64 ComputeKey(u64 context, u64 shader);
[[nodiscard]] u64 AsyncComputeKey(u64 context, u64 shader);

/// The part of `buffer` (`bytes` long) a view shows, by the view's own descriptor, which the game keeps on the buffer's memory of the moment. The whole buffer when the
/// descriptor points outside it.
void PartOfBuffer(u64 view, bool reads, u64 buffer, u64 bytes, u64& offset, u64& size);

} // namespace Core::Device::Bound
