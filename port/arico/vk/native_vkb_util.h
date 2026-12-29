// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include "base/types.h"
#include "arico/device/bound_objects.h"
#include "arico/device/shader_inputs.h"

/// What the compute and the graphics side share: which slot of the game the words a shader fetches a resource with stand for, found with a layout that has a tag per slot.
namespace Core::Vkb::Util {

using Core::Device::Bound::Mix;

/// Where a resource a module reads comes from
struct Source {
    enum class Class : u8 { Slot, Special, ProgramConstant, Unmapped } cls{Class::Unmapped};
    u8 kind{};  ///< for a slot: 1 resource, 2 sampler, 3 constant buffer, 4 unordered access, 5 vertex buffer table element (the tags of UserLayout)
    u16 slot{};
    u64 address{}; ///< a program constant: where the buffer is (fixed: the shader's own memory)
    u64 size{};
};

/// Which slot the dwords a resource fetch reads from the tagged layout's flat user data name
template <typename Fetch>
Source SourceOf(const Fetch& fetch, const std::vector<u32>& flat, bool special, bool program_constant) {
    Source s;
    if (special) {
        s.cls = Source::Class::Special;
        return s;
    }
    using Summary = typename Fetch::Summary;
    u32 first = ~0u;
    if (fetch.summary == Summary::SingleLoad) {
        first = fetch.offsets[0];
    } else if (fetch.summary == Summary::MultiLoad && (fetch.load_mask & 1) != 0) {
        first = fetch.offsets[0];
    } else if (fetch.summary == Summary::MultiLoad && fetch.load_mask == 0 && program_constant) {
        s.cls = Source::Class::ProgramConstant;
        return s;
    }
    u32 kind = 0, slot = 0;
    if (first < flat.size() && Core::NativeDraw::UserLayout::TagOf(flat[first], kind, slot)) {
        s.cls = Source::Class::Slot;
        s.kind = static_cast<u8>(kind);
        s.slot = static_cast<u16>(slot);
    }
    return s;
}

} // namespace Core::Vkb::Util
