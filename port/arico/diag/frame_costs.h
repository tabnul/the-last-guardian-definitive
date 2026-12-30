// SPDX-License-Identifier: GPL-2.0-or-later
// What the engine did that can hold up a frame: each kind counts how often and how long, for the whole session. The "Stall:" line
// (output/frame_statistics.cpp) names what was added around a slow frame, so a player's log says why it was slow (issue 192).
#pragma once

#include <array>
#include <atomic>
#include <chrono>

#include "base/types.h"

namespace Core::FrameCosts {

enum class Kind : u32 {
    GraphicsPipeline, ///< the driver made a graphics pipeline for a draw (one the warm-up had ready is not counted)
    ComputePipeline,  ///< a dispatch asked for its compute pipeline: made now, or ready from the warm-up (then next to no time)
    ShaderBuild,      ///< a draw or dispatch waited for the shader tool
    RingWait,         ///< the upload buffer was full: waited for the graphics card
    TextureUpload,    ///< a texture's contents were recorded for upload
    MemoryCopy,       ///< the processor copied data for the card before a submission
    CardMemory,       ///< an image or a buffer was made in the card's memory
    StageLoad,        ///< a stage load waited for shaders and pipelines
    Count
};
inline constexpr std::array<const char*, static_cast<size_t>(Kind::Count)> Names{
    "graphics pipelines", "compute pipelines", "shader builds", "upload buffer waits", "texture uploads", "memory copies", "card memory", "load waits"};

struct Cost {
    std::atomic<u64> count{0}, ns{0};
};
inline std::array<Cost, static_cast<size_t>(Kind::Count)> costs;

inline Cost& Of(Kind kind) {
    return costs[static_cast<size_t>(kind)];
}

/// Counts the time from here to the end of the scope. Any thread; work on several threads adds up, so a sum can be longer than its frame.
class Timer {
public:
    explicit Timer(Kind kind_) : kind{kind_} {}
    ~Timer() {
        Cost& cost = Of(kind);
        cost.count.fetch_add(1, std::memory_order_relaxed);
        cost.ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
    }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

private:
    Kind kind;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

} // namespace Core::FrameCosts
