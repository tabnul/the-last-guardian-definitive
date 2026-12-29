// SPDX-License-Identifier: GPL-2.0-or-later
// The renderer's log: lines on the error output, "GPU [part] <level> file:line function: text". TLG_GPU_LOG sets the lowest level that is written.
#pragma once

#include <string>
#include <string_view>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fmt/std.h>

namespace Base::Log {

enum class Level : int { Trace, Debug, Info, Warning, Error, Critical };

/// The part of the program a line comes from.
namespace Part {
constexpr std::string_view Common = "Common";
constexpr std::string_view Common_Filesystem = "Common.Filesystem";
constexpr std::string_view Core = "Core";
constexpr std::string_view Debug = "Debug";
constexpr std::string_view Frontend = "Frontend";
constexpr std::string_view ImGui = "ImGui";
constexpr std::string_view Kernel_Event = "Kernel.Event";
constexpr std::string_view Lib_GnmDriver = "Lib.GnmDriver";
constexpr std::string_view Lib_VideoOut = "Lib.VideoOut";
constexpr std::string_view Render = "Render";
constexpr std::string_view Render_Recompiler = "Render.Recompiler";
constexpr std::string_view Render_Vulkan = "Render.Vulkan";
} // namespace Part

[[nodiscard]] bool Written(Level level);
void Write(std::string_view part, Level level, std::string_view file, int line, std::string_view function, std::string_view text);

} // namespace Base::Log

#define LOG_AT(part, level, ...)                                                                                          \
    do {                                                                                                                  \
        if (::Base::Log::Written(level)) {                                                                                \
            ::Base::Log::Write(::Base::Log::Part::part, level, __FILE__, __LINE__, __func__, fmt::format(__VA_ARGS__));   \
        }                                                                                                                 \
    } while (false)
#define LOG_TRACE(part, ...) LOG_AT(part, ::Base::Log::Level::Trace, __VA_ARGS__)
#define LOG_DEBUG(part, ...) LOG_AT(part, ::Base::Log::Level::Debug, __VA_ARGS__)
#define LOG_INFO(part, ...) LOG_AT(part, ::Base::Log::Level::Info, __VA_ARGS__)
#define LOG_WARNING(part, ...) LOG_AT(part, ::Base::Log::Level::Warning, __VA_ARGS__)
#define LOG_ERROR(part, ...) LOG_AT(part, ::Base::Log::Level::Error, __VA_ARGS__)
#define LOG_CRITICAL(part, ...) LOG_AT(part, ::Base::Log::Level::Critical, __VA_ARGS__)
