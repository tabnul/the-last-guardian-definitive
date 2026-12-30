// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/native_desc.h"
#include "arico/vk/vk_common.h"

namespace Core::Vk {

class Context;

/// Issue 42: Core::NativeDesc::ForcedAnisotropy (the one rule) for a description: the forced level, 0 when not forced
[[nodiscard]] u32 ForcedAnisotropy(const Core::NativeDesc::SamplerDesc& sampler, u32 aniso_setting, bool is_depth) noexcept;

class Sampler {
public:
    explicit Sampler(const Context& instance, const Core::NativeDesc::SamplerDesc& sampler,
                     bool is_depth,
                     float extra_lod_bias = 0.0f, u32 aniso_setting = 0);
    ~Sampler();

    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;

    Sampler(Sampler&&) = default;
    Sampler& operator=(Sampler&&) = default;

    vk::Sampler Handle() const noexcept {
        return *handle;
    }

    u64 hash;

private:
    vk::UniqueSampler handle;
};

} // namespace Core::Vk
