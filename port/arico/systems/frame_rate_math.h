// SPDX-License-Identifier: GPL-2.0-or-later
// The sums that bring a value the game applies once per frame, made for 30 FPS, to a shorter frame. No game needed: tests/test_frame_rate_math.cpp.
// f is the part of a 30 FPS frame that this frame lasts. f = 1 gives the value back bit by bit.

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Core::FrameRate {

/// f for a raw frame time in seconds: time * 30, at most 1. A time of 0, below 0 or not a number: 1.
inline float Factor(float raw_seconds) {
    if (!(raw_seconds > 0.0f)) {
        return 1.0f;
    }
    const float f = raw_seconds * 30.0f;
    return f < 1.0f ? f : 1.0f;
}

/// v is added every frame: x += v
inline float Step(float v, float f) {
    return f >= 1.0f ? v : v * f;
}

/// k of the way to a target is gone every frame: x += (target - x) * k. A k that is not between 0 and 1 stays as it is.
inline float Share(float k, float f) {
    if (f >= 1.0f || !(k > 0.0f && k < 1.0f)) {
        return k;
    }
    return static_cast<float>(1.0 - std::pow(1.0 - static_cast<double>(k), static_cast<double>(f)));
}

/// k of the value is kept every frame: x *= k. A k that is not between 0 and 1 stays as it is.
inline float Decay(float k, float f) {
    if (f >= 1.0f || !(k > 0.0f && k < 1.0f)) {
        return k;
    }
    return static_cast<float>(std::pow(static_cast<double>(k), static_cast<double>(f)));
}

/// `frames` frames of 30 FPS, as a whole number of frames that last as long. A count of 0 or less stays as it is.
inline int Frames(int frames, float f) {
    return f >= 1.0f || frames <= 0 ? frames : static_cast<int>(std::lround(static_cast<double>(frames) / static_cast<double>(f)));
}

/// The speed below which something counts as standing still, for a speed the game works out as distance per frame / frame time. Positions are floats: far from
/// the middle of the map they lie so far apart that rounding alone moves a still thing by up to a few of their steps per frame, and the shorter the frame, the
/// larger the speed that makes. So the limit is never below the speed of `Steps` steps. farthest: the largest coordinate of the place, in metres.
inline float StillLimit(float limit, float farthest, float f) {
    constexpr float Steps = 4.0f; // (measured on still ground: up to 3.7)
    farthest = std::fabs(farthest);
    if (f >= 1.0f || !(f > 0.0f) || !std::isfinite(farthest)) {
        return limit;
    }
    const float step = std::nextafter(farthest, std::numeric_limits<float>::infinity()) - farthest;
    const float rounding = Steps * step * 30.0f / f;
    return rounding > limit ? rounding : limit;
}

/// A count goes down by one every frame: true when it is due in this one. `gathered` belongs to the count and starts at 0: the part of a 30 FPS frame since it last went down.
inline bool CountIsDue(float& gathered, float f) {
    if (f >= 1.0f) {
        gathered = 0.0f;
        return true;
    }
    gathered += f;
    if (gathered < 1.0f - 1e-4f) { // (the parts of one frame do not add up to exactly 1)
        return false;
    }
    gathered -= 1.0f;
    return true;
}

/// One wait that counts down once per update, with the part of a 30 FPS frame since its count last went down. owner 0: not in use.
struct CountWait {
    std::uint64_t owner;
    float gathered;
};

/// The update of a wait that belongs to `owner` and stands at `count`: true when the count goes down in this one.
/// The first update (count == full) always counts. It takes a place in `waits` in a slow frame too (f = 1): the frames after it may be short, and without
/// a place the wait would run at their pace. The last one gives the place back, whatever its frame lasts.
/// All places taken: the new wait takes the place of another one, which goes on at the game's own pace. A place that was never given back (its owner went away
/// during the wait) is used again in the same way, or by the next wait of an owner at the same address.
template <std::size_t N>
bool WaitIsDue(CountWait (&waits)[N], std::uint64_t owner, int count, int full, float f) {
    CountWait* own = nullptr;
    CountWait* unused = nullptr;
    for (CountWait& wait : waits) {
        if (wait.owner == owner) {
            own = &wait;
        } else if (wait.owner == 0 && unused == nullptr) {
            unused = &wait;
        }
    }
    if (count == full) {
        if (own == nullptr) {
            own = unused != nullptr ? unused : &waits[(owner >> 4) % N];
        }
        *own = {owner, 0.0f};
        return true;
    }
    if (own == nullptr) {
        return true;
    }
    const bool due = CountIsDue(own->gathered, f);
    if (due && count <= 1) {
        own->owner = 0;
    }
    return due;
}

/// Something stands still when the square of its way in one frame is below v
inline float Stillness(float v, float f) {
    return f >= 1.0f ? v : v * f * f;
}

} // namespace Core::FrameRate
