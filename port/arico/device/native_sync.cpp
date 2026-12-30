// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/native_sync.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/native_debug_server.h"
#include "base/game.h"

namespace Core::NativeSync {

u64 Fence::GpuClock64() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::high_resolution_clock::now().time_since_epoch()).count());
}

u64 Fence::GpuPerfCounter() {
    const auto cpu_freq = Base::GameClockRate();
    constexpr u64 gpu_freq = 800'000'000; // the GPU core clock of a base PS4 (the port never reports Neo mode)
    return static_cast<u64>(static_cast<unsigned __int128>(Base::GameClock()) * gpu_freq / cpu_freq);
}

} // namespace Core::NativeSync
