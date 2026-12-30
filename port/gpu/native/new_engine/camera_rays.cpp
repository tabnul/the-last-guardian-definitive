// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "CameraRays". GameCamera_UpdateTargetProbeTimer (0x016a4050, inside the task CameraManager) casts nine rays one after the other: one to the target,
// then eight below the line from the target to where that one says. The eight hang only on the first one's answer, each has its own probe slot (0xb0 bytes from + 0x2b * 0xb0 of
// the block at camera + 0x48) and its own entry at camera + 0x50, and the world is only read. So they are cast side by side; then the eight answers are looked at in the game's
// order. Only the game's loop (0x016a4235 to 0x016a43da) is ours, and only when it casts at once (camera + 0x21fc bit 0; else it queues the rays for later, and stays).

#include "native/new_engine/camera_rays.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <string_view>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/workers.h"

#pragma clang fp contract(off)

namespace Core::NewEngine::CameraRays {
namespace {
using namespace Core::NativeGuest;

constexpr u64 ProbeSet = 0x01ba2a00, AfterLoop = 0x016a43da, FractionScale = 0x024ee644, Below = 0x024ee648, FractionTop = 0x024ee64c;
constexpr u32 Rays = 8, FirstSlot = 0x2b, SlotBytes = 0xb0, Missed = 0xbf800000u, Helpers = 3;

std::atomic<bool> on{false}, check{false};
std::atomic<u64> loops{0}, left_to_the_game{0}, checked{0}, different{0};
std::atomic<u64> first_different{0}, first_words{0};

struct alignas(16) Vec {
    float v[4];
};
/// 0x01ba2a00(probe block, entries, from, to, slot, queued): queued = 0 casts at once and writes the slot
using SetFn = void(PS4_SYSV_ABI*)(u64, u64, const Vec*, const Vec*, u64, u64);

/// The words of a slot that the cast defines, compared with what ours left. What a cast does not write holds the leftovers of its stack, on both sides
void Compare(u64 slot, const std::array<u8, SlotBytes>& ours, u32 ray) {
    const auto word = [](const u8* p, u32 at) {
        u32 w;
        std::memcpy(&w, p + at, 4);
        return w;
    };
    const auto* const theirs = reinterpret_cast<const u8*>(slot);
    const bool missed = word(theirs, 0x30) == Missed;
    const bool shape = !missed && static_cast<s32>(word(theirs, 0x34)) >= 0;
    checked.fetch_add(1, std::memory_order_relaxed);
    for (u32 at = 0; at < 0xa0; at += 4) {
        if ((at >= 0x38 && at < 0x40) || (at >= 0x70 && at < 0x80) || (missed && ((at >= 0x20 && at < 0x30) || (at >= 0x34 && at < 0x98))) ||
            (!shape && at >= 0x40 && at < 0x70)) {
            continue;
        }
        if (word(ours.data(), at) != word(theirs, at)) {
            if (different.fetch_add(1) == 0) {
                first_different = static_cast<u64>(ray) << 32 | at;
                first_words = static_cast<u64>(word(theirs, at)) << 32 | word(ours.data(), at);
            }
            return;
        }
    }
}

/// Mid hook 0x016a4235, before the loop's first ray
u64 PS4_SYSV_ABI Loop(GuestHooks::MidContext* c) {
    const u64 frame = c->rbp;
    if (!on.load(std::memory_order_relaxed) || R<u32>(frame - 0x8c) == 0 || !Workers::Open()) {
        left_to_the_game.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 camera = c->r15;
    const float tx = R<float>(frame - 0x90), ty = R<float>(frame - 0x84), tz = R<float>(frame - 0x88);
    const float ex = R<float>(frame - 0x50), ey = R<float>(frame - 0x4c), ez = R<float>(frame - 0x48);
    const float w = std::bit_cast<float>(static_cast<u32>(c->r14));
    const float scale = R<float>(Global(FractionScale)), below = R<float>(Global(Below)), top = R<float>(Global(FractionTop));
    std::array<Vec, Rays> from, to;
    for (u32 i = 0; i < Rays; ++i) { // (the game's order of the operations: every result the same bit for bit)
        const float t = static_cast<float>(static_cast<s32>(i)) * scale;
        const float dx = ex - tx, dy = ey - ty, dz = ez - tz;
        const float mx = dx * t, my = dy * t, mz = dz * t;
        const float x = mx + tx, y = my + ty, z = mz + tz;
        from[i] = {{x, y, z, w}};
        to[i] = {{x, y + below, z, w}};
    }
    const u64 probes = R<u64>(camera + 0x48), entries = R<u64>(camera + 0x50);
    const auto set = reinterpret_cast<SetFn>(Global(ProbeSet));
    const auto cast = [&](u32 i) { set(probes, entries, &from[i], &to[i], FirstSlot + i, 0); };
    Workers::Each(Rays, cast, Helpers);
    loops.fetch_add(1, std::memory_order_relaxed);
    if (check.load(std::memory_order_relaxed)) { // the game's way once more, one after the other: its answers stay
        for (u32 i = 0; i < Rays; ++i) {
            const u64 slot = probes + static_cast<u64>(FirstSlot + i) * SlotBytes;
            std::array<u8, SlotBytes> ours;
            std::memcpy(ours.data(), reinterpret_cast<const void*>(slot), SlotBytes);
            cast(i);
            Compare(slot, ours, i);
        }
    }
    for (u32 i = 0; i < Rays; ++i) {
        const u64 slot = probes + static_cast<u64>(FirstSlot + i) * SlotBytes;
        const float f = R<float>(slot + 0x30);
        if (0.0f > f || f > top) { // (a NaN goes on, as in the game)
            continue;
        }
        if (const u64 body = R<u64>(slot + 0x98); body != 0 && R<u32>(body + 0x30) != 0) {
            W<u8>(camera + 0x2451, R<u8>(camera + 0x2451) | 2);
        }
    }
    W<u64>(frame - 0xb0, camera);          // (what the code behind the loop takes back from its stack)
    W<u64>(frame - 0xa0, camera + 0x2450); // (written after the hooked instruction, before the loop)
    return Global(AfterLoop);
}
} // namespace

void Switch(bool wanted) {
    on.store(wanted, std::memory_order_relaxed);
}
void SetCheck(bool wanted) {
    check.store(wanted, std::memory_order_relaxed);
}
u64 FindHandler(const char* name) {
    return std::string_view{name} == "new_engine_camera_rays" ? reinterpret_cast<u64>(&Loop) : 0;
}
nlohmann::json Report() {
    nlohmann::json j{{"on", on.load()}, {"loops", loops.load()}, {"left_to_the_game", left_to_the_game.load()}, {"rays_checked", checked.load()}, {"rays_different", different.load()}};
    if (different.load() != 0) {
        const u64 at = first_different.load(), words = first_words.load();
        j["first_different"] = fmt::format("ray {} at {:#x}: theirs {:08x}, ours {:08x}", at >> 32, static_cast<u32>(at), words >> 32, static_cast<u32>(words));
    }
    return j;
}

} // namespace Core::NewEngine::CameraRays
