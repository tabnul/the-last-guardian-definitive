// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <vector>
#include "base/types.h"

/// What a shader reads, from the game's own tables.
namespace Core::NativeDraw {

/// V3a of the engine-to-Vulkan backend (native_vkb_compute.cpp): the user data a shader's input usage table describes, built for the recompiler's compile (once per variant), never per draw.
/// `tags`: every slot's descriptor dwords are a tag instead (`UserLayout::TagOf` reads it back), so the shader's own table walk tells which slot each resource it reads is.
struct UserLayout {
    std::array<u32, 16> sgpr{};
    std::vector<std::unique_ptr<std::vector<u32>>> tables; ///< the tables the pointers in `sgpr` point to (stable storage)
    u32 unsupported_types{}; ///< bit per input type the builder does not know
    /// A tag: 0x5a000000 | kind << 20 | slot << 8 (kind 1 resource, 2 sampler, 3 constant buffer, 4 unordered access, 5 element of the vertex buffer table)
    [[nodiscard]] static bool TagOf(u32 word, u32& kind, u32& slot) noexcept {
        if ((word & 0xff0000ffu) != 0x5a000000u) {
            return false;
        }
        kind = (word >> 20) & 0xf;
        slot = (word >> 8) & 0xfff;
        return kind >= 1 && kind <= 5;
    }
};
/// `stage` as the engine numbers it (0 vertex, 1 pixel, 5 compute)
void BuildUserLayout(u64 ctx, u32 stage, u64 shader, bool tags, UserLayout& out);
/// The same for the async compute context `jcc`: its shader's own list of places (Binding::AsyncShaderPlaces) puts every slot's descriptor in a register or in the context's
/// table; the pointers to the parts of that table, the global table, the counter range and the extra word go into their registers.
/// `unsupported_types` bit 31: a layout the builder does not know.
void BuildAsyncLayout(u64 jcc, bool tags, UserLayout& out);
/// The fetch object of the vertex shader `vs` with the bound input layout, 0 when there is none
[[nodiscard]] u64 FetchObjectOf(u64 ctx, u64 vs);
/// The hardware's data and number format of a Direct3D vertex format
void VertexFormatOf(u32 dxgi, u32& data_format, u32& num_format);
/// Without a game (tools/replay): `table` stands where VertexFormatOf looks for the game's. No other part of the game is there.
void UseVertexFormatTable(const u32* table);

} // namespace Core::NativeDraw
