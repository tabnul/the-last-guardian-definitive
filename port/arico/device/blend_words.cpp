// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/blend_words.h"

#include <bit>
#include "arico/formats/program_words.h"
#include "base/check.h"

namespace Core::Device {

namespace {

using Factor = Ps4Layout::BlendControl::BlendFactor;
using Operation = Ps4Layout::BlendControl::BlendFunc;

u32 FactorNumber(Factor factor) {
    switch (factor) {
    case Factor::Zero: return 0;
    case Factor::One: return 1;
    case Factor::SrcColor: return 2;
    case Factor::OneMinusSrcColor: return 3;
    case Factor::SrcAlpha: return 4;
    case Factor::OneMinusSrcAlpha: return 5;
    case Factor::DstAlpha: return 6;
    case Factor::OneMinusDstAlpha: return 7;
    case Factor::DstColor: return 8;
    case Factor::OneMinusDstColor: return 9;
    case Factor::SrcAlphaSaturate: return 10;
    case Factor::ConstantColor: return 11;
    case Factor::OneMinusConstantColor: return 12;
    case Factor::ConstantAlpha: return 13;
    case Factor::OneMinusConstantAlpha: return 14;
    case Factor::Src1Color: return 15;
    case Factor::InvSrc1Color: return 16;
    case Factor::Src1Alpha: return 17;
    case Factor::InvSrc1Alpha: return 18;
    }
    UNREACHABLE_MSG("Unknown blend factor: {}", static_cast<u32>(factor));
}

u32 OperationNumber(Operation operation) {
    switch (operation) {
    case Operation::Add: return 0;
    case Operation::Subtract: return 1;
    case Operation::ReverseSubtract: return 2;
    case Operation::Min: return 3;
    case Operation::Max: return 4;
    }
    UNREACHABLE_MSG("Unknown blend op: {}", static_cast<u32>(operation));
}

} // namespace

void ReadBlendWord(u32 word, NativeDraw::DrawState::Target& out) {
    const auto blend = std::bit_cast<Ps4Layout::BlendControl>(word);
    out.blended = blend.enable;
    if (!out.blended) {
        return;
    }
    out.source = FactorNumber(blend.color_src_factor);
    out.destination = FactorNumber(blend.color_dst_factor);
    out.operation = OperationNumber(blend.color_func);
    out.source_alpha = blend.separate_alpha_blend ? FactorNumber(blend.alpha_src_factor) : out.source;
    out.destination_alpha = blend.separate_alpha_blend ? FactorNumber(blend.alpha_dst_factor) : out.destination;
    out.operation_alpha = blend.separate_alpha_blend ? OperationNumber(blend.alpha_func) : out.operation;
}

} // namespace Core::Device
