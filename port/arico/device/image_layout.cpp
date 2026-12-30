// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include "base/check.h"
#include "base/game.h"
#include "arico/device/image_layout.h"
#include "arico/device/image_sizes.h"

namespace Core::Device {

TextureLayout::TextureLayout(const Core::NativeDesc::ImageDesc& desc) noexcept {
    tile_mode = desc.tile_mode;
    array_mode = u32(Ps4Layout::GetArrayMode(static_cast<Ps4Layout::TileMode>(desc.tile_mode)));
    props = {
        .is_volume = desc.IsVolume(),
        .is_tiled = desc.IsTiled(),
        .is_pow2 = desc.pow2_pad,
        .is_block = desc.is_block,
    };
    size.width = desc.width;
    size.height = desc.height;
    size.depth = props.is_volume ? desc.depth + 1 : 1;
    pitch = desc.pitch;
    resources.levels = desc.NumLevels();
    resources.layers = desc.NumLayers();
    num_samples = desc.NumSamples();
    num_bits = desc.num_bits;
    guest_address = desc.address;
    UpdateSize();
}

void TextureLayout::UpdateSize() noexcept {
    const auto tiles = static_cast<Ps4Layout::TileMode>(tile_mode);
    const auto array = static_cast<Ps4Layout::ArrayMode>(array_mode);
    ASSERT_MSG(array != Ps4Layout::ArrayMode::ArrayLinearGeneral,
               "Unhandled array mode: ArrayLinearGeneral");
    if (std::has_single_bit(pitch) && std::bit_width(pitch) <= MAX_DIM_LOG2 &&
        pitch == size.height && size.depth == 1 && resources.levels == std::bit_width(pitch) &&
        resources.layers == 1 && num_samples == 1 && props.is_block && props.is_pow2 &&
        tiles == Ps4Layout::TileMode::Thin1DThin) {
        if (num_bits == 128) {
            const auto& entry = Pow2Bcn128ImageTable[std::bit_width(pitch) - 1];
            mips_layout = entry.mips_layout;
            guest_size = entry.guest_size;
            micro_tiled_mips = entry.micro_tiled_mips;
            return;
        } else if (num_bits == 64) {
            const auto& entry = Pow2Bcn64ImageTable[std::bit_width(pitch) - 1];
            mips_layout = entry.mips_layout;
            guest_size = entry.guest_size;
            micro_tiled_mips = entry.micro_tiled_mips;
            return;
        }
    }
    ComputeImageSize(pitch, size.height, size.depth, resources.levels, resources.layers, num_bits,
                     num_samples, props.is_block, props.is_pow2, tiles, array,
                     &guest_size, &micro_tiled_mips, mips_layout.data());
}

bool TextureLayout::InMacroTiles() const noexcept {
    return Ps4Layout::IsMacroTiled(static_cast<Ps4Layout::ArrayMode>(array_mode));
}

std::array<u32, 12> TextureLayout::ShaderConstants() const noexcept {
    const auto tiles = static_cast<Ps4Layout::TileMode>(tile_mode);
    const auto array = static_cast<Ps4Layout::ArrayMode>(array_mode);
    const auto micro_tile_mode = Ps4Layout::GetMicroTileMode(tiles);
    std::array<u32, 12> constants{num_samples, u32(micro_tile_mode), Ps4Layout::GetMicroTileThickness(array), 0u};
    if (InMacroTiles()) {
        const auto macro_tile_mode = Ps4Layout::CalculateMacrotileMode(tiles, num_bits, num_samples);
        constants[4] = array_mode;
        constants[5] = u32(Ps4Layout::GetPipeConfig(tiles));
        constants[6] = Ps4Layout::GetBankWidth(macro_tile_mode);
        constants[7] = Ps4Layout::GetBankHeight(macro_tile_mode);
        constants[8] = Ps4Layout::GetNumBanks(macro_tile_mode);
        constants[9] = std::bit_width(constants[8]) - 1;
        constants[10] = Ps4Layout::CalculateTileSplit(tiles, array, micro_tile_mode, num_bits);
        constants[11] = Ps4Layout::GetMacrotileAspect(macro_tile_mode);
    }
    return constants;
}

} // namespace Core::Device
