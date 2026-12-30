// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include "base/types.h"
#include "arico/device/native_desc.h"

namespace Core::Device {

struct MipInfo {
    u32 size;
    u16 pitch;
    u16 height;
    u32 offset;
};

static constexpr std::size_t MAX_MIPS = 16;

/// How the texels of a texture lie in the game's memory: every mip's place, size and pitch, and what the detiling shader needs
struct TextureLayout {
    explicit TextureLayout(const Core::NativeDesc::ImageDesc& desc) noexcept;

    struct {
        u32 is_volume : 1;
        u32 is_tiled : 1;
        u32 is_pow2 : 1;
        u32 is_block : 1;
    } props;
    struct {
        u32 width;
        u32 height;
        u32 depth;
    } size;
    struct {
        u16 levels;
        u16 layers;
    } resources;
    u32 num_bits;
    u32 num_samples;
    u32 pitch;
    u32 tile_mode;  ///< the console's number for the order of the tiles
    u32 array_mode; ///< the console's number for the kind of tiles, follows from tile_mode
    std::array<MipInfo, MAX_MIPS> mips_layout;
    u32 micro_tiled_mips{};
    VAddr guest_address;
    u32 guest_size;

    [[nodiscard]] bool InMacroTiles() const noexcept; ///< the texels lie in blocks of tiles spread over the memory channels
    /// What the detiling shader is built with: samples, how a tile is ordered and how thick it is, a spare; for macro tiles also how they are spread.
    [[nodiscard]] std::array<u32, 12> ShaderConstants() const noexcept;

private:
    void UpdateSize() noexcept;
};

} // namespace Core::Device
