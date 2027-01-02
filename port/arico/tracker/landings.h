// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

#include "base/types.h"

/// How the game's memory gets what the card made for it: the card writes into memory of our own (a *landing*), and the processor copies that into the game's memory once the card is
/// done, before the game is told so. Until then a command that reads the range reads the landing.
///
/// Only the bookkeeping, without the card; the memory is made in vk/vk_landings.cpp. May be used from several threads.
namespace Core::Tracker {

class LandingList {
public:
    struct Landing {
        u64 id{};
        u64 address{}, bytes{}; ///< the game's range
        u8* game{};             ///< where the processor writes it
        u64 buffer{}, memory{}; ///< the card's names for our memory
        u8* host{};             ///< our memory for the processor; the range begins at `rest`
        u64 rest{};
        u64 room{};             ///< the size of our memory
        bool partial{};         ///< the card writes only some of it: the contents from before stand behind it (BeforeAt(rest + bytes) + rest), and only what differs is copied
        u64 submission{};       ///< the submission that writes it; 0: not recorded yet
        u64 age{};              ///< frames it waited to be recorded
    };
    enum class Found { None, Whole, Part, Waiting };
    /// As a landing's submission: it is written by a parcel that goes to the card by itself, out of the submissions' order (the physics question's). Only DeliverParcel brings it to the
    /// game, or it is given a submission's number later (Recorded).
    static constexpr u64 Parcel = ~0ull;
    /// A landing of a parcel, and how many of its bytes count (from the front; a landing written in part always counts whole)
    struct Piece {
        u64 id{}, bytes{~0ull};
    };

    static constexpr u64 BeforeAt(u64 whole) {
        return (whole + 255) / 256 * 256;
    }

    u64 Add(Landing landing) {
        const std::scoped_lock lock{mutex};
        landing.id = ++last_id;
        list.push_back(landing);
        count.store(list.size(), std::memory_order_release);
        return landing.id;
    }
    void Recorded(u64 id, u64 submission) {
        const std::scoped_lock lock{mutex};
        for (Landing& l : list) {
            if (l.id == id) {
                l.submission = submission;
            }
        }
    }
    [[nodiscard]] bool Get(u64 id, Landing& out) {
        const std::scoped_lock lock{mutex};
        for (const Landing& l : list) {
            if (l.id == id) {
                out = l;
                return true;
            }
        }
        return false;
    }
    /// The newest landing for a range. `recorded`: the caller is on the recording side, where a landing not recorded yet belongs to later work (Waiting: there is only such a one).
    /// Part: the newest one covers only a part of the range.
    [[nodiscard]] Found Find(u64 address, u64 bytes, bool recorded, Landing& out) {
        if (count.load(std::memory_order_acquire) == 0) {
            return Found::None;
        }
        const std::scoped_lock lock{mutex};
        Found found = Found::None;
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            if (address >= it->address + it->bytes || it->address >= address + bytes) {
                continue;
            }
            if (recorded && it->submission == 0) {
                found = Found::Waiting;
                continue;
            }
            if (address < it->address || address + bytes > it->address + it->bytes) {
                return Found::Part;
            }
            out = *it;
            return Found::Whole;
        }
        return found;
    }
    /// Copies what the card has finished into the game's memory, in the order the game asked for it; the finished ones are added to `done`.
    /// `visible(landing)` runs in front of the processor's first look at it.
    template <class F>
    void Deliver(u64 completed, std::vector<Landing>& done, F&& visible) {
        if (count.load(std::memory_order_acquire) == 0) {
            return;
        }
        const std::scoped_lock lock{mutex};
        std::vector<Landing> left;
        for (const Landing& l : list) {
            const bool behind = std::any_of(left.begin(), left.end(), [&](const Landing& o) { return l.address < o.address + o.bytes && o.address < l.address + l.bytes; });
            if (l.submission == 0 || l.submission > completed || behind) {
                left.push_back(l);
                continue;
            }
            visible(l);
            if (l.partial) {
                CopyChanged(l);
            } else {
                std::memcpy(l.game, l.host + l.rest, l.bytes);
            }
            done.push_back(l);
        }
        list = std::move(left);
        count.store(list.size(), std::memory_order_release);
    }
    /// The card is done with a parcel: its landings `pieces` are copied into the game's memory, and what the submissions up to `completed` made. An older landing of the same memory comes
    /// first: when the card has not finished that one and it is on its way (up to submission `sent`), its submission is returned, to wait for and ask again. 0: all are copied.
    template <class F>
    u64 DeliverParcel(std::span<const Piece> pieces, u64 completed, u64 sent, std::vector<Landing>& done, F&& visible) {
        const std::scoped_lock lock{mutex};
        std::vector<Landing> left;
        u64 wait_for = 0;
        for (const Landing& l : list) {
            const auto piece = std::ranges::find(pieces, l.id, &Piece::id);
            bool behind = false;
            for (const Landing& o : left) {
                if (l.address >= o.address + o.bytes || o.address >= l.address + l.bytes) {
                    continue;
                }
                if (piece == pieces.end()) {
                    behind = true;
                } else if (o.submission != 0 && o.submission <= sent) { // (one that is not recorded or not on its way yet is not older work of the question's queue: that is all in front of the parcel)
                    behind = true;
                    wait_for = std::max(wait_for, o.submission);
                }
            }
            if (behind || (piece == pieces.end() && (l.submission == 0 || l.submission > completed))) {
                left.push_back(l);
                continue;
            }
            visible(l);
            if (l.partial) {
                CopyChanged(l);
            } else {
                std::memcpy(l.game, l.host + l.rest, piece == pieces.end() ? l.bytes : std::min(l.bytes, piece->bytes));
            }
            done.push_back(l);
        }
        list = std::move(left);
        count.store(list.size(), std::memory_order_release);
        return wait_for;
    }
    /// Once a frame: work that was given up after its landing was made never records it. It would hold back every later one of the same range: it goes after this many frames.
    void DropAbandoned(u64 frames, std::vector<Landing>& dropped) {
        if (count.load(std::memory_order_acquire) == 0) {
            return;
        }
        const std::scoped_lock lock{mutex};
        std::erase_if(list, [&](Landing& l) {
            if (l.submission != 0 || ++l.age <= frames) {
                return false;
            }
            dropped.push_back(l);
            return true;
        });
        count.store(list.size(), std::memory_order_release);
    }
    [[nodiscard]] size_t Size() const {
        return count.load(std::memory_order_acquire);
    }

private:
    /// The game may write other parts of the range meanwhile: only the words the card changed are copied
    static void CopyChanged(const Landing& l) {
        const u8* const now = l.host + l.rest;
        const u8* const before = now + BeforeAt(l.rest + l.bytes);
        for (u64 at = 0; at < l.bytes; at += 4) {
            const u64 n = std::min<u64>(4, l.bytes - at);
            if (std::memcmp(now + at, before + at, n) != 0) {
                std::memcpy(l.game + at, now + at, n);
            }
        }
    }

    std::mutex mutex;
    std::vector<Landing> list; ///< in the order the game asked for them
    std::atomic<size_t> count{0};
    u64 last_id{};
};

} // namespace Core::Tracker
