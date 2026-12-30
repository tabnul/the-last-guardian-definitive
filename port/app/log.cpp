// SPDX-License-Identifier: GPL-2.0-or-later
// Where the lines of base/log.h go. Here and not in platform/base, because the lowest level is one of the program's switches.
#include <cstdio>
#include <cstring>
#include <mutex>

#include "arico/diag/switch_reader.h"
#include "base/log.h"

namespace Base::Log {
namespace {

constexpr const char* SwitchValues[] = {"trace", "debug", "info", "warning", "error", "critical"};
constexpr const char* Shown[] = {"Trace", "Debug", "Info", "Warning", "Error", "Critical"};

Level Lowest() {
    static const Level lowest = [] {
        const char* asked = Core::Diag::Raw("TLG_GPU_LOG");
        for (int i = 0; asked && i < 6; ++i) {
            if (std::strcmp(asked, SwitchValues[i]) == 0) {
                return static_cast<Level>(i);
            }
        }
        return Level::Warning;
    }();
    return lowest;
}

} // namespace

bool Written(Level level) { return level >= Lowest(); }

void Write(std::string_view part, Level level, std::string_view file, int line, std::string_view function, std::string_view text) {
    if (const auto slash = file.find_last_of('/'); slash != std::string_view::npos) {
        file.remove_prefix(slash + 1);
    }
    const auto length = [](std::string_view s) { return static_cast<int>(s.size()); };
    static std::mutex mutex;
    std::scoped_lock lock{mutex};
    std::fprintf(stderr, "GPU [%.*s] <%s> %.*s:%d %.*s: %.*s\n", length(part), part.data(), Shown[static_cast<int>(level)], length(file), file.data(), line,
                 length(function), function.data(), length(text), text.data());
}

} // namespace Base::Log
