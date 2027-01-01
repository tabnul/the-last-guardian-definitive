// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <vector>
#include "arico/diag/picks.h"
namespace Core {
/// A map by address whose lookups go over a flat, sorted list of the addresses (picks.h bit 4): some twelve steps in one array instead of twelve nodes all over the memory
template <typename V>
class AddressMap : public std::map<std::uint64_t, V> {
    using Map = std::map<std::uint64_t, V>;

public:
    using iterator = typename Map::iterator;
    iterator upper_bound(std::uint64_t address) {
        return Picks::On(Picks::FlatBuffers) ? Checked(At(std::upper_bound(keys_.begin(), keys_.end(), address)), [&] { return Map::upper_bound(address); }) : Map::upper_bound(address);
    }
    iterator lower_bound(std::uint64_t address) {
        return Map::lower_bound(address);
    }
    /// The last one that starts at or below `address`; end(): none
    iterator AtOrBelow(std::uint64_t address) {
        if (Picks::On(Picks::FlatBuffers)) {
            const auto k = std::upper_bound(keys_.begin(), keys_.end(), address);
            return Checked(k == keys_.begin() ? Map::end() : places_[static_cast<std::size_t>(k - keys_.begin()) - 1], [&] {
                const auto it = Map::upper_bound(address);
                return it == Map::begin() ? Map::end() : std::prev(it);
            });
        }
        const auto it = Map::upper_bound(address);
        return it == Map::begin() ? Map::end() : std::prev(it);
    }
    iterator find(std::uint64_t address) {
        if (!Picks::On(Picks::FlatBuffers)) {
            return Map::find(address);
        }
        const auto k = std::lower_bound(keys_.begin(), keys_.end(), address);
        return Checked(k != keys_.end() && *k == address ? At(k) : Map::end(), [&] { return Map::find(address); });
    }
    V& operator[](std::uint64_t address) {
        const auto [it, fresh] = Map::try_emplace(address);
        if (fresh) {
            const auto k = std::upper_bound(keys_.begin(), keys_.end(), address);
            places_.insert(places_.begin() + (k - keys_.begin()), it);
            keys_.insert(k, address);
        }
        return it->second;
    }
    iterator erase(iterator it) {
        const auto k = std::lower_bound(keys_.begin(), keys_.end(), it->first);
        places_.erase(places_.begin() + (k - keys_.begin()));
        keys_.erase(k);
        return Map::erase(it);
    }
    void clear() = delete;
    template <typename... A>
    void emplace(A&&...) = delete;
    template <typename... A>
    void insert(A&&...) = delete;

private:
    template <typename F>
    iterator Checked(iterator found, F&& old_way) {
        if (Picks::On(Picks::Check)) [[unlikely]] {
            Picks::searches_checked.fetch_add(1, std::memory_order_relaxed);
            Picks::searches_different.fetch_add(old_way() != found ? 1 : 0, std::memory_order_relaxed);
        }
        return found;
    }
    iterator At(std::vector<std::uint64_t>::const_iterator k) {
        return k == keys_.end() ? Map::end() : places_[static_cast<std::size_t>(k - keys_.begin())];
    }
    std::vector<std::uint64_t> keys_;
    std::vector<iterator> places_; ///< (a map's iterators stay valid until their own node goes)
};
} // namespace Core
