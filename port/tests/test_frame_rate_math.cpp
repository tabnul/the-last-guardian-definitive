// SPDX-License-Identifier: GPL-2.0-or-later
// Values made for one 30 FPS frame, used at other frame rates (arico/systems/frame_rate_math.h)
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>

#include "arico/systems/frame_rate_math.h"

using namespace Core;

namespace {
bool Same(float a, float b) {
    return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
}
bool Near(double a, double b, double most = 1e-4) {
    return std::fabs(a - b) <= most;
}
/// A wait of 10 updates from its first one on, in frames of factor(i): how many updates it lasts
template <std::size_t N, typename F>
int WaitLasts(FrameRate::CountWait (&waits)[N], std::uint64_t owner, F factor) {
    int updates = 0;
    for (int count = 10; count > 0; ++updates) {
        assert(updates < 1000);
        count -= FrameRate::WaitIsDue(waits, owner, count, 10, factor(updates)) ? 1 : 0;
    }
    return updates;
}
template <std::size_t N>
bool NoneInUse(const FrameRate::CountWait (&waits)[N]) {
    for (const FrameRate::CountWait& wait : waits) {
        if (wait.owner != 0) {
            return false;
        }
    }
    return true;
}
} // namespace

int main() {
    // the factor: 1 at 30 FPS and below, and when there is no usable time
    assert(FrameRate::Factor(1.0f / 30.0f) == 1.0f && FrameRate::Factor(1.0f / 20.0f) == 1.0f && FrameRate::Factor(5.0f) == 1.0f);
    assert(FrameRate::Factor(0.0f) == 1.0f && FrameRate::Factor(-0.01f) == 1.0f);
    assert(FrameRate::Factor(std::numeric_limits<float>::quiet_NaN()) == 1.0f && FrameRate::Factor(std::numeric_limits<float>::infinity()) == 1.0f);
    assert(Near(FrameRate::Factor(1.0f / 60.0f), 0.5) && Near(FrameRate::Factor(1.0f / 120.0f), 0.25) && Near(FrameRate::Factor(1.0f / 45.0f), 2.0 / 3.0));

    // at factor 1 every value stays bit by bit, odd ones too
    for (const float v : {0.0f, -0.0f, 0.03f, 0.2f, 0.8f, 0.95f, 1.0f, 1.5f, -3.0f, std::numeric_limits<float>::max(), std::numeric_limits<float>::quiet_NaN()}) {
        assert(Same(FrameRate::Step(v, 1.0f), v) && Same(FrameRate::Share(v, 1.0f), v) && Same(FrameRate::Decay(v, 1.0f), v) && Same(FrameRate::Stillness(v, 1.0f), v));
    }
    // a share or a kept part of nothing, everything or outside that stays at every rate
    for (const float v : {0.0f, 1.0f, 1.5f, -0.5f}) {
        assert(Same(FrameRate::Share(v, 0.25f), v) && Same(FrameRate::Decay(v, 0.25f), v));
    }

    // after the same time the same place, whatever the frame rate
    for (const int frames : {2, 3, 4, 8}) { // 60, 90, 120, 240 FPS
        const float f = 1.0f / static_cast<float>(frames);
        for (const float k : {0.03f, 0.2f, 0.5f, 0.8f, 0.95f}) {
            double sum = 0.0, way = 0.0, kept = 1.0;
            for (int i = 0; i < frames; ++i) {
                sum += FrameRate::Step(k, f);
                way += (1.0 - way) * FrameRate::Share(k, f);
                kept *= FrameRate::Decay(k, f);
            }
            assert(Near(sum, k) && Near(way, k) && Near(kept, k));
        }
        // half the way per frame is a quarter of its square
        const float way = 0.1f;
        assert(Near(FrameRate::Stillness(way * way, f), (way * f) * (way * f), 1e-6));
    }

    // a number of frames: the same at factor 1, else as many as last as long
    for (const int n : {-3, 0, 1, 5, 35}) {
        assert(FrameRate::Frames(n, 1.0f) == n);
    }
    assert(FrameRate::Frames(0, 0.25f) == 0 && FrameRate::Frames(-3, 0.25f) == -3);
    assert(FrameRate::Frames(5, 0.5f) == 10 && FrameRate::Frames(35, 0.25f) == 140 && FrameRate::Frames(10, FrameRate::Factor(1.0f / 45.0f)) == 15);
    // a way divided over them, with a push per frame on top, ends at the same place
    for (const int frames : {2, 3, 4, 8}) {
        const float f = 1.0f / static_cast<float>(frames);
        const int n = FrameRate::Frames(12, f);
        double place = 0.0;
        for (int i = 0; i < n; ++i) {
            place += 1.8 / n + static_cast<double>(FrameRate::Step(0.05f, f));
        }
        assert(Near(place, 1.8 + 12 * 0.05));
    }

    // a bat that is pushed for 20 frames and then slows down for 15 has the same speed at the end, whatever the frame rate
    double at_30 = 0.1 + 20 * 0.03;
    for (int i = 0; i < 15; ++i) {
        at_30 *= static_cast<double>(FrameRate::Decay(0.98f, 1.0f));
    }
    for (const int frames : {2, 3, 4, 8}) {
        const float f = 1.0f / static_cast<float>(frames);
        double speed = 0.1;
        for (int i = 0; i < 20 * frames; ++i) {
            speed += static_cast<double>(FrameRate::Step(0.03f, f));
        }
        for (int i = 0; i < 15 * frames; ++i) {
            speed *= static_cast<double>(FrameRate::Decay(0.98f, f));
        }
        assert(Near(speed, at_30));

        // it leans as much: up is along the change of the velocity plus the part of gravity, and both get smaller with the frame
        const double sideways = 0.02 / frames; // of 0.02 per 30 FPS frame
        const double up = static_cast<double>(FrameRate::Step(0.05f, f));
        assert(Near(std::atan2(sideways, up), std::atan2(0.02, 0.05)));

        // a turn of 1.0 with at most 0.15 per frame, and its rest in the last one: done within the same 30 FPS frame
        double left = 1.0;
        int updates = 0;
        for (; left > 1e-4; ++updates) {
            left -= std::fmin(left, static_cast<double>(FrameRate::Step(0.15f, f)));
        }
        assert((updates + frames - 1) / frames == 7);
    }

    // a count that goes down once per frame: every frame at factor 1, else once per 30 FPS frame, also over a long time
    float gathered = 0.3f;
    assert(FrameRate::CountIsDue(gathered, 1.0f) && gathered == 0.0f);
    for (const int frames : {2, 3, 4, 7, 8}) {
        const float f = 1.0f / static_cast<float>(frames);
        gathered = 0.0f;
        for (int i = 1; i <= 100 * frames; ++i) {
            assert(FrameRate::CountIsDue(gathered, f) == (i % frames == 0));
        }
    }
    // uneven frames: as many as whole 30 FPS frames went by
    gathered = 0.0f;
    int due = 0;
    for (int i = 0; i < 40; ++i) {
        due += FrameRate::CountIsDue(gathered, i % 2 == 0 ? 0.25f : 0.4f) ? 1 : 0;
    }
    assert(due == 13); // 40 frames of 0.325 on average

    // a wait of 10 updates: the first one counts at once, the other nine once per 30 FPS frame each
    FrameRate::CountWait waits[4]{};
    assert(WaitLasts(waits, 0x1000, [](int) { return 1.0f; }) == 10 && NoneInUse(waits));
    assert(WaitLasts(waits, 0x1000, [](int) { return 0.25f; }) == 1 + 9 * 4 && NoneInUse(waits));
    // it starts in a slow frame (loading, right after a warp) and goes on in short ones: as long as one that starts in a short frame
    assert(WaitLasts(waits, 0x1000, [](int i) { return i == 0 ? 1.0f : 0.25f; }) == 1 + 9 * 4 && NoneInUse(waits));
    // it starts in short frames and ends in slow ones, and the other way around: its place is free again
    assert(WaitLasts(waits, 0x1000, [](int i) { return i < 9 ? 0.25f : 1.0f; }) == 1 + 2 * 4 + 7 && NoneInUse(waits));
    assert(WaitLasts(waits, 0x1000, [](int i) { return i < 5 ? 1.0f : 0.5f; }) == 5 + 5 * 2 && NoneInUse(waits));
    // a slow frame in the middle counts for one, and the part before it is gone
    assert(WaitLasts(waits, 0x1000, [](int i) { return i == 3 ? 1.0f : 0.25f; }) == 1 + 3 + 8 * 4 && NoneInUse(waits));

    // two waits at once, each with a part of its own
    assert(FrameRate::WaitIsDue(waits, 0x1000, 10, 10, 1.0f) && !FrameRate::WaitIsDue(waits, 0x1000, 9, 10, 0.5f));
    assert(FrameRate::WaitIsDue(waits, 0x2000, 10, 10, 0.5f) && !FrameRate::WaitIsDue(waits, 0x2000, 9, 10, 0.5f));
    assert(FrameRate::WaitIsDue(waits, 0x1000, 9, 10, 0.5f) && FrameRate::WaitIsDue(waits, 0x2000, 9, 10, 0.5f));
    // a new warp during the wait, and a new owner at the address of one that went away: the wait starts anew, in the same place
    assert(!FrameRate::WaitIsDue(waits, 0x1000, 8, 10, 0.5f));
    assert(WaitLasts(waits, 0x1000, [](int i) { return i == 0 ? 1.0f : 0.5f; }) == 1 + 9 * 2);
    assert(WaitLasts(waits, 0x2000, [](int) { return 0.5f; }) == 1 + 9 * 2 && NoneInUse(waits));
    // more waits than places: the newest one has a place, a wait without one goes on at the game's own pace
    for (std::uint64_t owner = 0x1000; owner <= 0x5000; owner += 0x1000) {
        assert(FrameRate::WaitIsDue(waits, owner, 10, 10, 1.0f));
    }
    assert(!FrameRate::WaitIsDue(waits, 0x5000, 9, 10, 0.25f));
    assert(FrameRate::WaitIsDue(waits, 0x1000, 9, 10, 0.25f));

    // still ground: the limit stays above what rounding alone makes of it, and is the game's own at 30 FPS and near the middle of the map
    assert(FrameRate::StillLimit(0.0015f, 311.0f, 1.0f) == 0.0015f && FrameRate::StillLimit(0.0015f, 0.0f, 0.25f) == 0.0015f);
    assert(FrameRate::StillLimit(0.0015f, 1.0f, 0.25f) == 0.0015f);
    for (const float fps : {60.0f, 90.0f, 120.0f, 220.0f}) {
        const float limit = FrameRate::StillLimit(0.0015f, -311.0f, FrameRate::Factor(1.0f / fps));
        const float step = 1.0f / 32768.0f; // between two floats from 256 to 512
        assert(limit > 3.9f * step * fps && limit < 4.1f * step * fps);
        assert(limit < 0.03f); // ground that moves by 3 cm a second still counts as moving there
    }
    assert(FrameRate::StillLimit(0.0015f, std::nanf(""), 0.25f) == 0.0015f);
    assert(FrameRate::StillLimit(0.0015f, 311.0f, 0.0f) == 0.0015f);
    std::puts("frame-rate-math-test: ok");
    return 0;
}
