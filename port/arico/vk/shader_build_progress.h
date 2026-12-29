// SPDX-License-Identifier: GPL-2.0-or-later
// How far the shader build of the start is. The build writes it, the menu shows it as "Building shaders NN%".
#pragma once

#include <atomic>

#include "base/types.h"

namespace Core::Vk {

inline std::atomic<u32> shader_build_done{0}, shader_build_total{0};

/// Any thread. `total` 0: no build runs, nothing is shown
inline void SetShaderBuild(u32 done, u32 total) {
    shader_build_done = done;
    shader_build_total = total;
}

} // namespace Core::Vk
