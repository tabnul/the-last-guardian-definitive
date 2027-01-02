// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "arico/diag/ring_age_ledger.h"
#include "base/types.h"

/// A search tool, TLG_RING_AGE=1 (off: one look at a flag). Finds values in the frame ring that are used longer than their memory is kept for them, before the picture shows it.
/// /stats, group `ring_age`: `old` = programs that read a block three or more pictures after it was given out (seen from about 90 pictures a second on for what the game writes 30
/// times a second), `lost` = blocks given out again although the last pictures still read them: wrong values on the screen. The first old read of a program also goes to the log.
namespace Core::RingAge {

inline std::atomic<bool> on{false};

/// The ring's memory is ours and placed, with `behind` bytes after it that are given out one by one (arico/device/constant_places.h).
void Start(u64 start, u64 bytes, u64 behind);
/// The ring's allocator gave out a block (under its lock).
void GivenOut(u64 address, u64 bytes, u32 frame_index);
/// The same for a place behind the ring.
void PlaceGivenOut(u64 address, u64 bytes);
/// The card is going to read this range.
void Read(u64 address, u64 bytes);

/// The program this thread binds for, as long as the object lives.
class Reader {
public:
    explicit Reader(const ReaderName& who) : set{on.load(std::memory_order_relaxed)} {
        if (set) [[unlikely]] {
            Set(who);
        }
    }
    ~Reader() {
        if (set) [[unlikely]] {
            Set({});
        }
    }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

private:
    static void Set(const ReaderName& who);
    bool set;
};

} // namespace Core::RingAge
