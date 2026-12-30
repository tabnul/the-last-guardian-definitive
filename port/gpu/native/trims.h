// SPDX-License-Identifier: GPL-2.0-or-later
// The small waste of issue 83, each with a bit: TLG_TRIMS=BITS at start (default all, 383; 0 = off), live /test_delay?trims=BITS, counts under /trims.
// Bit 1: the statistics of the draw path are counted by each thread for itself (Tally), not in one place all threads write to.
// Bit 2: a thread that finds an engine lock taken pauses, then yields, before it sleeps (LockWait). The engine waits 100 us on a PS4 timer; a Windows sleep of 100 us was seen to last 1.8 ms in the game.
// Bit 4: the window is cleared only when the picture leaves bars (vkb_presenter.cpp).
// Bit 8: the scans of the depth passes read the learned table side by side: the render thread does not wait until a pass worker has scanned a shadow cascade (0.8 ms a picture, heaviest scene).
// Bit 16: a draw is recorded without the variants' mutex (native_vkb_graphics.cpp, RecordHeld). Bits 8 and 16 belong together: with one alone the render thread waits at the other lock.
// Bit 32: a compute job's flat user data: only the words its shader reads, straight from the engine's objects (native_vkb_compute.cpp, FlatWords), not the whole table walk.
// Bit 64: a particle job's record count and first record are kept when our code writes them, not read back from the memory they went to; no sampler setting for a job without samplers.
// Bit 256: the C library's sort swaps 8 bytes a round instead of one (native_sort_swaps.cpp).
// Bit 128 (test only, not in the default): bit 32's words are also made the long way and compared (stats vkb.compute.flat_direct); bit 512's answers too (vkb.compute.remembered); compute
// jobs in a row are counted (vkb.compute.runs).
// Bit 2048 (not in the default): a constant buffer the render scene's stages write gets its new version by our own code, not through the context's UpdateSubresource and the hook on it
// (native_render_scene.cpp, ConstantsDirect). With bit 128 every such write is also made by the engine's function and compared (stats s10_particles.direct_constants).
// Bit 512 (not in the default): a compute job's buffer view that answered before is taken again while every word behind the answer is the same (native_vkb_compute.cpp, RememberedView).
// Bit 8192 (not in the default): a compute job's shader variant is taken again while the same shader has the same objects, by address and unique id, in the slots its variant key
// reads: the key is not computed and not looked up (native_vkb_compute.cpp, KnownJob). With bit 128 it is also computed and looked up, and compared (vkb.compute.known_variant).
#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <immintrin.h>
// Copies (4096, off): constant buffers written by our code (the compute context's function, every caller) with no locked instruction between the copy and the end, on whole 64 byte lines.
namespace Core::Trims {
// Bit 1024 (not in the default): memory the drawing thread is about to need is fetched while it works on what comes before (motion history, particle groups), and a pass that goes
// to a worker takes only the words of the context with it that a draw reads (21 of 78 KB; finished draws need no copy of the render device either).
enum : std::uint32_t { Counters = 1, Pauses = 2, Clear = 4, ScanTogether = 8, RecordFree = 16, FlatDirect = 32, KeepBatch = 64, FlatCheck = 128, SortWords = 256, RememberViews = 512, Ahead = 1024, DirectConstants = 2048, Copies = 4096, KnownVariants = 8192, All = 127 + 256 };
inline const std::uint32_t at_start = [] { const char* e = std::getenv("TLG_TRIMS"); return e != nullptr && *e != 0 ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 10)) : std::uint32_t{All}; }();
inline std::atomic<std::uint32_t> bits{at_start};
/// The graphics card is chosen. A graphics unit inside the processor: the scans one after another (bit 8 off), unless TLG_TRIMS says otherwise. Measured on a Ryzen 4700U (29 December
/// 2026, two scenes, turns in balanced order): with bit 8 a picture takes 2 % longer, without it nothing is lost; on an RTX 4090 bits 8 and 16 together give 12 % more pictures.
inline void CardKnown(bool inside_the_processor) {
    const char* e = std::getenv("TLG_TRIMS");
    if (inside_the_processor && (e == nullptr || *e == 0)) {
        bits.fetch_and(~std::uint32_t{ScanTogether}, std::memory_order_relaxed);
    }
}
[[nodiscard]] inline bool On(std::uint32_t bit) { return (bits.load(std::memory_order_relaxed) & bit) != 0; }

inline std::atomic<std::uint64_t> clears{0}, clears_left_out{0};

// ---- waiting for an engine lock ----
enum class Place : std::uint32_t { Animation, Scripts, PostEffects, Loading, Count };
struct alignas(64) PlaceCount {
    std::atomic<std::uint64_t> waits{0}, steps{0}, ns{0}, longest_ns{0}; ///< locks found taken, tries after the first, time waited
};
inline std::array<PlaceCount, static_cast<std::size_t>(Place::Count)> places{};
/// One attempt to take a lock: Step() after every failed try. Costs nothing when the lock is free.
class LockWait {
public:
    explicit LockWait(Place p) : place(p) {}
    LockWait(const LockWait&) = delete;
    LockWait& operator=(const LockWait&) = delete;
    ~LockWait() {
        if (tries != 0) {
            Note();
        }
    }
    void Step() {
        if (tries++ == 0) {
            t0 = std::chrono::steady_clock::now();
        }
        if (!On(Pauses) || tries > 4096) { // (held for long: the holder is not running, or loads something)
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        } else if (tries < 64) {
            _mm_pause();
        } else {
            std::this_thread::yield();
        }
    }

private:
    void Note() const {
        const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        PlaceCount& c = places[static_cast<std::size_t>(place)];
        c.waits.fetch_add(1, std::memory_order_relaxed);
        c.steps.fetch_add(tries, std::memory_order_relaxed);
        c.ns.fetch_add(ns, std::memory_order_relaxed);
        std::uint64_t longest = c.longest_ns.load(std::memory_order_relaxed);
        while (ns > longest && !c.longest_ns.compare_exchange_weak(longest, ns, std::memory_order_relaxed)) {
        }
    }
    Place place;
    std::uint32_t tries = 0;
    std::chrono::steady_clock::time_point t0{};
};

// ---- counters ----
inline constexpr std::uint32_t TallyThreads = 64, TallyCounts = 128;
struct alignas(64) TallyRow {
    std::array<std::atomic<std::uint64_t>, TallyCounts> n{};
};
inline constinit std::array<TallyRow, TallyThreads> tally_rows{};
inline constinit std::atomic<std::uint32_t> tally_next_row{0}, tally_next_id{0};
/// A statistics counter used like a std::atomic<u64> (fetch_add, load), but each thread adds in a row of its own. A sum may miss what other threads add meanwhile, nothing gets lost.
class Tally {
public:
    Tally(std::uint64_t = 0) : id(tally_next_id.fetch_add(1, std::memory_order_relaxed)) {}
    Tally(const Tally&) = delete;
    Tally& operator=(const Tally&) = delete;
    void fetch_add(std::uint64_t n, std::memory_order = std::memory_order_relaxed) {
        const std::uint32_t row = Row();
        if (row >= TallyThreads || id >= TallyCounts || !On(Counters)) [[unlikely]] {
            shared.fetch_add(n, std::memory_order_relaxed);
            return;
        }
        std::atomic<std::uint64_t>& mine = tally_rows[row].n[id];
        mine.store(mine.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); // (only this thread writes the row)
    }
    [[nodiscard]] std::uint64_t load(std::memory_order = std::memory_order_relaxed) const {
        std::uint64_t sum = shared.load(std::memory_order_relaxed);
        for (std::uint32_t r = 0; id < TallyCounts && r < TallyThreads && r < tally_next_row.load(std::memory_order_acquire); ++r) {
            sum += tally_rows[r].n[id].load(std::memory_order_relaxed);
        }
        return sum;
    }

private:
    static std::uint32_t Row() {
        thread_local const std::uint32_t row = tally_next_row.fetch_add(1, std::memory_order_acq_rel); // (a row is never given to a second thread; past the last one: the shared count)
        return row;
    }
    std::atomic<std::uint64_t> shared{0};
    std::uint32_t id;
};
} // namespace Core::Trims
