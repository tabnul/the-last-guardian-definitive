// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include "arico/device/stage_state.h"
#include "arico/vk/vk_common.h"

namespace Core::Program {
struct StageInfo;
}

namespace Core::Vk {

class Context;

static constexpr auto AllGraphicsStageBits =
    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl |
    vk::ShaderStageFlagBits::eTessellationEvaluation | vk::ShaderStageFlagBits::eGeometry |
    vk::ShaderStageFlagBits::eFragment;

/// What every pipeline of Arico has: the handle, its layout, and the translated stages it was made from
class Pipeline {
public:
    explicit Pipeline(const Context& instance);
    virtual ~Pipeline();

    vk::Pipeline Handle() const noexcept {
        return *pipeline;
    }

    /// tlg false when the layout has more bindings than push descriptors allow (a plain descriptor set then)
    bool UsesPushDescriptors() const noexcept {
        return uses_push_descriptors;
    }
    vk::DescriptorSetLayout GetDescriptorSetLayout() const noexcept {
        return *desc_layout;
    }

    vk::PipelineLayout GetLayout() const noexcept {
        return *pipeline_layout;
    }

    const Core::Program::StageInfo& GetStage(Core::Program::SwStage stage) const noexcept {
        return *stages[u32(stage)];
    }

protected:
    [[nodiscard]] std::string GetDebugString() const;

    const Context& instance;
    vk::UniquePipeline pipeline;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniqueDescriptorSetLayout desc_layout;
    std::array<const Core::Program::StageInfo*, Core::Program::MaxStageTypes> stages{};
    bool uses_push_descriptors{};
};

} // namespace Core::Vk
