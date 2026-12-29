// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <fmt/format.h>
#include "arico/device/stage_resources.h"
#include "common/enum.h"

namespace Core::Program {
DECLARE_ENUM_FLAG_OPERATORS(ValueType)
}

namespace VkbShader::IR {

using Type = Core::Program::ValueType;

[[nodiscard]] std::string NameOf(Type type);

[[nodiscard]] bool AreTypesCompatible(Type lhs, Type rhs) noexcept;

} // namespace VkbShader::IR

template <>
struct fmt::formatter<VkbShader::IR::Type> {
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    auto format(VkbShader::IR::Type type, format_context& ctx) const {
        return fmt::format_to(ctx.out(), "{}", VkbShader::IR::NameOf(type));
    }
};
