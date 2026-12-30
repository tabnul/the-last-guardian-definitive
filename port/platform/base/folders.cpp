// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <system_error>

#include "base/folders.h"
#include "base/log.h"
#include "switches.h"

namespace Base {
namespace {

constexpr std::array<const char*, 6> Names{"", "log", "screenshots", "shader", "cache", "custom_configs"};

std::array<std::filesystem::path, Names.size()> MakeFolders() {
    const char* asked = switch_raw(TLG_GPU_USER_DIR);
    const auto user = asked && asked[0] ? std::filesystem::path(asked) : std::filesystem::current_path() / "user";
    std::array<std::filesystem::path, Names.size()> made;
    for (size_t i = 0; i < Names.size(); ++i) {
        made[i] = i == 0 ? user : user / Names[i];
        std::error_code error;
        std::filesystem::create_directories(made[i], error);
        if (error) {
            LOG_ERROR(Common_Filesystem, "the folder {} cannot be made: {}", Utf8(made[i]), error.message());
        }
    }
    return made;
}

} // namespace

const std::filesystem::path& PathOf(Folder folder) {
    static const auto folders = MakeFolders();
    return folders[static_cast<size_t>(folder)];
}

std::string Utf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

} // namespace Base
