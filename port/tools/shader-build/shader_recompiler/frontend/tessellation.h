// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/stage_state.h"

namespace VkbShader {

using TessellationDataConstantBuffer = Core::Program::TessellationDataConstantBuffer;

// Assign names to dword fields of TessellationDataConstantBuffer
enum class TessConstantAttribute : u32 {
    LsStride,
    HsCpStride,
    HsNumPatch,
    HsOutputBase,
    PatchConstSize,
    PatchConstBase,
    PatchOutputSize,
    OffChipTessellationFactorThreshold,
    FirstEdgeTessFactorIndex,
};

} // namespace VkbShader