// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <span>

#include "arico/device/bindings.h"
#include "arico/vk/vk_common.h"

namespace Core::NativeDesc {
struct SamplerDesc;
}

/// Where a translated shader finds each of its resources: the places the game binds things at, and the few things that do not come from the game's bindings.
namespace Core::Device {

using Hooks::SlotKind;
using Hooks::SlotUse;

/// Where the data of a binding comes from
enum class From : u8 {
    Nowhere,      ///< not known: the program cannot run
    Slot,         ///< what the game has bound in `slot`
    Shader,       ///< constants in the shader's own memory, the same for every use
    Counters,     ///< the memory all counters share
    UserWords,    ///< StageBindings::user_words
    SharedMemory, ///< scratch memory of a work group
    Empty,        ///< nothing the game ever fills
};
struct BufferPlace {
    From from{};
    SlotUse slot{};
    MemoryRange constants{}; ///< From::Shader
    bool written{};
};
struct ImagePlace {
    bool known{};
    SlotUse slot{};
    vk::ImageViewType shape{};
    bool written{};
    u32 array_key{}; ///< which array of the global set holds views of this kind (record-mode shaders)
};
struct SamplerPlace {
    bool known{};
    u32 slot{};
    bool compare{};
    const NativeDesc::SamplerDesc* constant{}; ///< the shader holds the sampler itself: its description (lives for the whole run)
};

/// What is bound in `slot`; null when nothing is
template <class Binding>
[[nodiscard]] const Binding* At(std::span<const Binding> bindings, u32 slot) {
    const auto it = std::ranges::find(bindings, slot, &Binding::slot);
    return it != bindings.end() ? &*it : nullptr;
}
[[nodiscard]] inline const ViewBinding* ViewAt(const StageBindings& stage, const SlotUse& use) {
    return use.kind == SlotKind::View ? At(stage.views, use.slot) : use.kind == SlotKind::WriteView ? At(stage.write_views, use.slot) : nullptr;
}

} // namespace Core::Device
