// SPDX-License-Identifier: GPL-2.0-or-later
// Four small savings, each with a live switch: /test_delay?picks=BITS, TLG_PICKS=BITS at start (default all, 15; 0 = off). /picks counts.
// Bit 1: a hook's setting is looked up in the environment once, not at every call (EnvOnce).
// Bit 2: the wetness pass's force step is left out when no force in the frame's list can act (WetNoForceActs).
// Bit 4: an engine buffer is found by its address in a flat list of addresses (native_vkb_objects.cpp, AddressMap).
// Bit 8: a texture the game maps for reading is our mapped copy itself, not a second copy of it, when the reader cannot tell the difference (StagingRead: same thread, same row
//   widths, same alignment as the texture's own memory). Else it is copied as before.
// Bit 16 (check, test only, not in the default), counted under /picks: every flat search is done the old way too (searches_different must be 0); the force list the wetness rule
//   judged is compared with the block the GPU gets (wet_lists_different must be 0); who reads what is listed.
#pragma once
#include "arico/diag/switch_reader.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
namespace Core::Picks {
enum : std::uint32_t { Env = 1, WetForce = 2, FlatBuffers = 4, DirectRead = 8, All = 15, Check = 16 };
inline const std::uint32_t at_start = static_cast<std::uint32_t>(Core::Diag::U64("TLG_PICKS", All));
inline std::atomic<std::uint32_t> bits{at_start};
[[nodiscard]] inline bool On(std::uint32_t bit) { return (bits.load(std::memory_order_relaxed) & bit) != 0; }

inline std::atomic<std::uint64_t> wet_lists{0}, wet_lists_idle{0}, wet_steps{0}, wet_left_out{0}, reads_direct{0}, reads_copied{0}, searches_checked{0}, searches_different{0};

/// A hook's setting that is asked at every call. Bit 1 on: the switch reader's kept text (looked up once). Off: the environment is read again at each call.
inline const char* EnvOnce(Core::Diag::Name name) {
    return On(Env) ? Core::Diag::Raw(name) : Core::Diag::Current(name);
}

// ---- check mode ----
struct Reader {
    std::uint64_t site;
    std::uint32_t width, height, row_pitch;
    bool same_thread, same_layout, direct;
    auto operator<=>(const Reader&) const = default;
};
inline std::mutex check_mutex;
inline std::map<Reader, std::uint64_t> readers;
inline void NoteReader(std::uint64_t site, std::uint32_t width, std::uint32_t height, std::uint32_t row_pitch, bool same_thread, bool same_layout, bool direct) {
    const std::scoped_lock lock{check_mutex};
    ++readers[{site, width, height, row_pitch, same_thread, same_layout, direct}];
}
/// The engine's upload of a dynamic buffer (RenderDev_UpdateDynamicResource, its Map at 01c4594d): the block it fills, by resource
struct Upload {
    std::uint64_t block{}, bytes{};
    std::thread::id thread{};
};
inline std::map<std::uint64_t, Upload> uploads; ///< (check_mutex) the last one of each resource
inline std::atomic<std::uint64_t> wet_lists_same{0}, wet_lists_different{0}, wet_lists_unseen{0}, wet_other_thread{0};
inline void NoteUpload(std::uint64_t resource, std::uint64_t block, std::uint64_t bytes) {
    const std::scoped_lock lock{check_mutex};
    uploads.insert_or_assign(resource, Upload{block, bytes, std::this_thread::get_id()});
}
/// The list the rule judged against the block the GPU's copy is made from
inline void CheckWetList(std::uint64_t resource, std::uint64_t records, std::uint32_t count) {
    const std::scoped_lock lock{check_mutex};
    const auto it = uploads.find(resource);
    if (it == uploads.end() || it->second.block == 0) {
        wet_lists_unseen.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    wet_other_thread.fetch_add(it->second.thread != std::this_thread::get_id() ? 1 : 0, std::memory_order_relaxed);
    const std::size_t bytes = std::size_t{64} * count;
    const bool same = it->second.bytes == bytes && std::memcmp(reinterpret_cast<const void*>(it->second.block), reinterpret_cast<const void*>(records), bytes) == 0;
    (same ? wet_lists_same : wet_lists_different).fetch_add(1, std::memory_order_relaxed);
}

/// The wetness pass's force step (Water_SimulateCompute 0x0199bf00, its third phase; programs 08d09057 and 3cc5f11c). The programs walk the frame's force list (FrameData + 0x31ed0:
/// 64 byte records, flags at + 60) and look only at records with (flags & 0x11) != 0 and (flags & 0x180) != 0. With none, they write back the wetness they read, bit for bit, and
/// nothing into the paint buffer. Decided from this frame's list alone. A list that cannot be judged: false, the step runs.
inline bool WetNoForceActs(std::uint64_t records, std::uint32_t count) {
    constexpr std::uint32_t RecordBytes = 64, FlagsAt = 60, MostRecords = 128;
    if (count > MostRecords || (records == 0 && count != 0)) {
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t flags;
        std::memcpy(&flags, reinterpret_cast<const std::uint8_t*>(records) + std::size_t{RecordBytes} * i + FlagsAt, 4);
        if ((flags & 0x11u) != 0 && (flags & 0x180u) != 0) {
            return false;
        }
    }
    return true;
}
} // namespace Core::Picks
