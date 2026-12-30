// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <span>
#include <string>
#include <vector>

#include "arico/diag/trace_file.h"

/// Reads a recorded frame (arico/diag/trace_file.h). The whole file is checked before anything of it is used.
namespace Core::Trace {

struct BlockView {
    Block kind{};
    std::span<const u8> bytes;
};
struct File {
    std::vector<u8> data; ///< the blocks point into it
    Header header{};
    std::vector<BlockView> blocks; ///< without the End block
};

/// False: `error` says what is wrong with it, in a sentence for the user. `out` holds nothing then.
[[nodiscard]] bool ReadFile(const std::string& path, File& out, std::string& error);
[[nodiscard]] bool Parse(std::vector<u8> data, File& out, std::string& error);

} // namespace Core::Trace
