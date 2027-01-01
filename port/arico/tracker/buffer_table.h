// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <map>
#include <iterator>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/types.h"

/// Where the contents of the game's buffers are: in the game's memory or in memory of the card. Only the bookkeeping; the buffers are made in vk/vk_buffers.cpp.
///
/// There are two kinds.
/// - An *own* buffer is in memory of the card from its creation on: the card writes it, or the game fills it again and again and never reads it, or it has no memory of the
///   game at all. Whatever the processor writes for it is copied over.
/// - A *shared* buffer is read where the game has it. One that is not meant to change (a mesh, say) moves to a copy on the card at its first use: by then its data is there.
///   When the processor writes it after all it goes back to the game's memory for good, except when the card has written the copy: then the copy is the one that counts.
///
/// `Card` is what the caller keeps per buffer of the card; `Card{}` is none. No locking here.
namespace Core::Tracker {

template <class Card>
class BufferTable {
public:
    static constexpr u64 NotKnown = ~0ull;
    struct Own {
        u64 begin{}, end{};
        u64 id{};
        Card card{};
        bool card_writes{};
    };
    struct Shared {
        u64 begin{}, end{};
        u64 id{};
        bool may_move{};     ///< it gets a copy on the card at its first use
        bool used{};         ///< the first use was
        bool card_wrote{};   ///< the card wrote it
        bool copy_waiting{}; ///< the job that fills the copy has not run on the recording side yet
        u64 filled_at{};     ///< while it waits: the place in the stream behind that job
        u64 filled_in{};     ///< the placeholder that job is in (0: none)
        u64 made_ahead{};    ///< the copy was made while a worker prepared the submission with this number (0: none)
        Card card{};         ///< the copy
    };
    /// A part of a buffer of the card
    struct Part {
        Card card{};
        u64 offset{};            ///< in the buffer
        u64 begin{}, bytes{};    ///< of the game's memory
    };
    /// Who asks. The work of a frame is prepared at several places at once, and a copy is of no use to work that runs before the copy is filled.
    struct Asker {
        bool recording{}; ///< on the recording side (false: where the game's call is)
        u64 worker{};     ///< the submission this worker prepares (0: not on a worker)
        u64 ahead{};      ///< the newest submission a worker prepares now (0: none)
        u64 place{};      ///< it fills the placeholder with this place in the stream (0: none, its work goes to the end)
    };
    struct Answer {
        enum class Kind : u8 {
            InGameMemory,   ///< read it in the game's memory
            OnCard,    ///< `part`
            FillFirst, ///< `part`, which the caller must fill now: all of it, from the game's memory at `fill`
            Straddles, ///< the range runs past the end of a buffer of the card: there is no one place for it
        };
        Kind kind{};
        Part part{};
        Part fill{};
    };

    /// Both give back the buffer of the card that an older one at the same address had, if any (its deletion has not come through yet)
    std::optional<Card> PutOwn(const Own& buffer) {
        const std::optional<Card> old = Replace(own, own_by_id, buffer.begin);
        own[buffer.begin] = buffer;
        own_by_id[buffer.id] = buffer.begin;
        return old;
    }
    std::optional<Card> PutShared(u64 begin, u64 bytes, u64 id, bool may_move) {
        const std::optional<Card> old = Replace(shared, shared_by_id, begin);
        shared[begin] = Shared{.begin = begin, .end = begin + bytes, .id = id, .may_move = may_move};
        shared_by_id[id] = begin;
        return old;
    }
    /// The game's buffer is gone. `card`: what it had on the card, if anything. False: not one of ours.
    bool Erase(u64 id, std::optional<Card>& card) {
        return EraseFrom(own, own_by_id, id, card) || EraseFrom(shared, shared_by_id, id, card);
    }
    /// The processor is going to read and write an own buffer directly: back to the game's memory, unless the card writes it
    enum class Given : u8 { NotOwn, CardWritesIt, Back };
    Given GiveBack(u64 id, std::optional<Card>& card) {
        const auto by_id = own_by_id.find(id);
        if (by_id == own_by_id.end()) {
            return Given::NotOwn;
        }
        if (own.at(by_id->second).card_writes) {
            return Given::CardWritesIt;
        }
        EraseFrom(own, own_by_id, id, card);
        return Given::Back;
    }

    /// Where to read (or write) a range for a use on the card. `make(bytes)` makes a buffer of the card for a first use.
    template <class Make>
    Answer Use(u64 begin, u64 bytes, const Asker& asker, Make&& make) {
        using Kind = typename Answer::Kind;
        if (const Own* o = OwnAt(begin)) {
            if (begin + bytes > o->end) {
                return {.kind = Kind::Straddles};
            }
            return {.kind = Kind::OnCard, .part = {o->card, begin - o->begin, begin, bytes}};
        }
        Shared* const s = SharedAt(begin, bytes);
        if (s == nullptr || !s->may_move) {
            return {};
        }
        const Part part{s->card, begin - s->begin, begin, bytes};
        if (!s->used) {
            s->used = true;
            if (s->card_wrote) {
                return {}; // the card writes it in the game's memory: it stays there
            }
            s->card = make(s->end - s->begin);
            if (s->card == Card{}) {
                return {};
            }
            s->copy_waiting = !asker.recording;
            s->filled_at = NotKnown, s->filled_in = asker.place;
            s->made_ahead = asker.worker == 0 ? asker.ahead : 0;
            return {.kind = Kind::FillFirst, .part = {s->card, part.offset, begin, bytes}, .fill = {s->card, 0, s->begin, s->end - s->begin}};
        }
        if (s->card == Card{}) {
            return {};
        }
        if (s->made_ahead != 0 && asker.worker != 0 && s->made_ahead >= asker.worker) {
            return {}; // the copy is filled in a later submission than this worker's
        }
        if (s->copy_waiting && (asker.recording || (asker.place != 0 && s->filled_in != asker.place && s->filled_at > asker.place))) {
            return {}; // this work is in front of the job that fills the copy
        }
        return {.kind = Kind::OnCard, .part = part};
    }
    /// The job that fills the copy of the buffer at `begin` is in the stream itself (not in a placeholder), in front of everything that gets a place after `place`
    void FillPlaced(u64 begin, const Card& card, u64 place) {
        if (const auto it = shared.find(begin); it != shared.end() && it->second.card == card) {
            it->second.filled_at = place;
        }
    }
    /// The job that fills the copy of the buffer at `begin` runs now. True: something changed.
    bool Filled(u64 begin, const Card& card) {
        const auto it = shared.find(begin);
        if (it == shared.end() || !(it->second.card == card) || !it->second.copy_waiting) {
            return false;
        }
        it->second.copy_waiting = false;
        return true;
    }

    /// The processor wrote a range. `into`: the part of the card's buffer that must get the bytes; `retired`: a copy that is out of date now.
    void ProcessorWrote(u64 begin, u64 bytes, std::optional<Part>& into, std::optional<Card>& retired) {
        if (Shared* const s = SharedAt(begin, bytes); s != nullptr && !(s->card == Card{})) {
            if (s->card_wrote) {
                into = Part{s->card, begin - s->begin, begin, bytes};
                return;
            }
            retired = s->card;
            s->card = {}, s->copy_waiting = false;
        }
        if (const Own* o = OwnAt(begin); o != nullptr && begin + bytes <= o->end) {
            into = Part{o->card, begin - o->begin, begin, bytes};
        }
    }
    void CardWrote(u64 begin, u64 bytes) {
        if (Shared* const s = SharedAt(begin, bytes)) {
            s->card_wrote = true;
        }
    }
    /// The card has newer contents of a part of this range than the game's memory
    [[nodiscard]] bool NewerOnCard(u64 begin, u64 bytes) const {
        const Shared* const s = SharedAt(begin, bytes);
        bool newer = s != nullptr && s->card_wrote;
        Overlapping(own, begin, bytes, [&](const Own& o) { newer |= o.card_writes; });
        return newer;
    }

    /// The parts of the range that have a copy on the card, and the parts in own buffers
    [[nodiscard]] std::vector<Part> Copies(u64 begin, u64 bytes) const { return PartsOf(shared, begin, bytes); }
    [[nodiscard]] std::vector<Part> Owned(u64 begin, u64 bytes) const { return PartsOf(own, begin, bytes); }

    /// The ids of all buffers that have a part of the range
    [[nodiscard]] std::vector<u64> Ids(u64 begin, u64 bytes) const {
        std::vector<u64> ids;
        const auto add = [&](const auto& entry) { ids.push_back(entry.id); };
        Overlapping(own, begin, bytes, add), Overlapping(shared, begin, bytes, add);
        return ids;
    }

    [[nodiscard]] const Own* OwnAt(u64 address) const { return Holding(own, address); }
    [[nodiscard]] const Shared* SharedAt(u64 begin, u64 bytes) const {
        const Shared* const s = Holding(shared, begin);
        return s != nullptr && begin + bytes <= s->end ? s : nullptr;
    }
    [[nodiscard]] size_t OwnCount() const { return own.size(); }
    [[nodiscard]] size_t SharedCount() const { return shared.size(); }

private:
    template <class Entry>
    using ByAddress = std::map<u64, Entry>;
    using ById = std::unordered_map<u64, u64>;

    Shared* SharedAt(u64 begin, u64 bytes) { return const_cast<Shared*>(std::as_const(*this).SharedAt(begin, bytes)); }

    template <class Entry>
    static const Entry* Holding(const ByAddress<Entry>& entries, u64 address) {
        const auto after = entries.upper_bound(address);
        if (after == entries.begin()) {
            return nullptr;
        }
        const Entry& entry = std::prev(after)->second;
        return address < entry.end ? &entry : nullptr;
    }
    template <class Entry, class Visit>
    static void Overlapping(const ByAddress<Entry>& entries, u64 begin, u64 bytes, Visit&& visit) {
        auto it = entries.upper_bound(begin);
        if (it != entries.begin() && std::prev(it)->second.end > begin) {
            --it; // it begins before the range and reaches into it
        }
        for (; it != entries.end() && it->first < begin + bytes; ++it) {
            visit(it->second);
        }
    }
    template <class Entry>
    static std::vector<Part> PartsOf(const ByAddress<Entry>& entries, u64 begin, u64 bytes) {
        std::vector<Part> parts;
        Overlapping(entries, begin, bytes, [&](const Entry& entry) {
            const u64 from = std::max(begin, entry.begin), to = std::min(begin + bytes, entry.end);
            if (from < to && !(entry.card == Card{})) {
                parts.push_back({entry.card, from - entry.begin, from, to - from});
            }
        });
        return parts;
    }
    template <class Entry>
    static std::optional<Card> Take(ByAddress<Entry>& entries, ById& by_id, typename ByAddress<Entry>::iterator it) {
        const Card card = it->second.card;
        if (const auto known = by_id.find(it->second.id); known != by_id.end() && known->second == it->first) {
            by_id.erase(known);
        }
        entries.erase(it);
        return card == Card{} ? std::optional<Card>{} : card;
    }
    template <class Entry>
    static std::optional<Card> Replace(ByAddress<Entry>& entries, ById& by_id, u64 begin) {
        const auto it = entries.find(begin);
        return it == entries.end() ? std::optional<Card>{} : Take(entries, by_id, it);
    }
    template <class Entry>
    static bool EraseFrom(ByAddress<Entry>& entries, ById& by_id, u64 id, std::optional<Card>& card) {
        const auto known = by_id.find(id);
        if (known == by_id.end()) {
            return false;
        }
        card = Take(entries, by_id, entries.find(known->second)); // the two maps change together: the entry is there and has this id
        return true;
    }

    ByAddress<Own> own;
    ByAddress<Shared> shared;
    ById own_by_id, shared_by_id;
};

} // namespace Core::Tracker
