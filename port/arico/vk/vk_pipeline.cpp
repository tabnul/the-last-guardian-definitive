// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fmt/format.h>
#include "arico/device/stage_program.h"
#include "arico/vk/vk_pipeline.h"

namespace Core::Vk {

Pipeline::Pipeline(const Context& instance_) : instance{instance_} {}

Pipeline::~Pipeline() = default;

std::string Pipeline::GetDebugString() const {
    std::string stage_desc;
    for (const auto& stage : stages) {
        if (stage) {
            const auto shader_name = fmt::format("{}_{:#018x}", static_cast<u32>(stage->hw_stage), stage->pgm_hash);
            stage_desc = stage_desc.empty() ? shader_name : fmt::format("{},{}", stage_desc, shader_name);
        }
    }
    return stage_desc;
}

} // namespace Core::Vk
