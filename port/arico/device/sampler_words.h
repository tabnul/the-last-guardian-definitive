// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/native_desc.h"

namespace Ps4Layout {
struct Sampler;
}

namespace Core::Device {

/// The plain description of a sampler that a shader carries in its own code (four words in the console's layout).
[[nodiscard]] NativeDesc::SamplerDesc DescribeSampler(const Ps4Layout::Sampler& sampler) noexcept;

} // namespace Core::Device
