// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's deciding part of a character's animation: which state is each state machine of the graph in, and which pose steps follow from that.
// Written from reading the game's code (27 December 2026, branch opus-new-engine); compared with the game's own code function by function without the game (2.2 million, 0 wrong) and in it on
// the laptop (5.2 million answers, 0 wrong). Part 16, off: /new_engine?parts=, compared in the game with /new_engine?decide_check=1.
//
// The first half of a character's animation job (0x015a0160) walks the animation graph and writes a list of pose steps; the second half carries the list out. This is the frame of the first
// half. The same questions, in the same order, with the same answers. What is different:
//   a variable's place in its block is remembered and only checked (the game searches it anew each time)
//   one name is compared with 32 at once, not one after the other
//   the states that can be entered from everywhere stand in a short list (the game looks at every state of the machine to find them)
//   lists, tables of handlers and records are kept ready and used again (the game clears 6 KB, 1 KB and 1 KB and makes six memory blocks for every machine and step)
//
//   the game's function                      here
//   0x0160bde0 a state machine, one step     Machine
//   0x01cd0420 which state comes next        SelectNext
//   0x01cd01a0, 0x01ccf950 questions         Group, Question
//   0x0160b5a0 a state, one step             State
//   0x01cceb00, 0x0160a6c0 a graph           Graph
//   0x01ccd450 a node's bound variables      PullVariables
//   0x01cc63c0 a variable given to a node    GiveVariable
// Rare work (a state is really entered or left, a list has to be sorted, a value in an uncommon form) is still done by the game's functions.
//
// Records of the game used here:
//   block of variables: + 0x4 count, + 0x8 keys, + 0x10 order (-1 first: not sorted), + 0x18 name ids, + 0x20 sources, + 0x28 kinds (0x28 bytes each), + 0x30 ends, + 0x38 element, + 0x40 values
//   table of a graph's nodes: + 0x8 count, + 0x10 nodes, + 0x18 ends, + 0x20 one state byte each (0 new, 1 runs, 2 finished), + 0x28 values
//   ring of a machine's active states: 16 states, + 0x80 how each was entered, + 0x100 their node tables, + 0x180 their times, + 0x1c0 first, + 0x1c4 current, + 0x1c8 wanted, + 0x1d0 end, + 0x1d4 one bit each: made

#include "native/new_engine/decide.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <string_view>

#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/new_engine/engine.h"

// Everything below is made with the newer vector instructions (every processor that runs the game's own code fast enough has them; both of ours do)
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2,bmi"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("avx2,bmi")
#endif

namespace Core::NewEngine::Decide {
namespace {
using namespace Core::NativeGuest;

constexpr u64 NameCounts = 0x02716240, NameTexts = 0x02716230, NameFree = 0x01e45a60, NameHash = 0x01e45080, NameIntern = 0x01e45240, Heaps = 0x069ac2c0, PostEvent = 0x01d2c2b0, StateEventTable = 0x026cfa80,
              GuestNew = 0x024bd918, GuestSort = 0x024bd948, SortBlock = 0x01ca9680, Remember = 0x01601990, QuestionClass = 0x069f5598, GroupClass = 0x069f5740, VariableClass = 0x0691f500;
constexpr u32 One = 0x3f800000, MinusOne = 0xbf800000, Gone = 0xdeadc0de;

std::atomic<u64> c_machines{0}, c_graphs{0}, c_states{0}, c_selects{0}, c_places_known{0}, c_places_searched{0}, c_lists_made{0}, c_lists_wrong{0}, c_deep{0}, c_checked{0}, c_check_wrong{0}, c_choices_checked{0}, c_choices_wrong{0}, c_values_checked{0}, c_values_wrong{0}, c_rare_values{0}, c_texts_looked_up{0};
std::atomic<bool> check{false};
thread_local bool game_answers = false; ///< the game's own function is asked right now (check): the hooks let it pass

u64 base = 0; ///< the game's image; set before the first use (Ready)
[[nodiscard]] inline u64 G(u64 ghidra) {
    return base + (ghidra - 0x1000000);
}
template <class... A>
inline u64 Game(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(G(ghidra))(a...);
}
template <class... A>
inline u64 Slot(u64 object, u32 slot, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, A...)>(Vcall(object, slot))(object, a...);
}

// ---- names: an id into a table of records of 32 bytes that begin with the count of holders

inline std::atomic_ref<s32> Holders(u32 id) {
    return std::atomic_ref<s32>(*reinterpret_cast<s32*>(G(NameCounts) + 32ull * id));
}
inline void HoldName(u32 id) {
    Holders(id).fetch_add(1);
}
inline void DropName(u32 id) {
    if (id != 0 && Holders(id).fetch_sub(1) == 1) {
        Game(NameFree, u64{id});
    }
}
inline void SetName(u64 place, u32 id) {
    const u32 before = R<u32>(place);
    if (before == id) {
        return;
    }
    HoldName(id);
    if (before != 0) {
        DropName(before);
        W<u32>(place, 0);
    }
    W<u32>(place, id);
}
inline void ClearName(u64 place) {
    if (const u32 id = R<u32>(place); id != 0) {
        DropName(id);
        W<u32>(place, 0);
    }
}
inline void HoldObject(u64 object) {
    if (object != 0 && R<u32>(object + 8) != Gone) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
    }
}

// ---- searching a list, eight ids or four addresses at once

/// The first place in [from, to) that holds `id`; `to`: none
inline u32 FindId(u64 list, u32 from, u32 to, u32 id) {
    const __m256i wanted = _mm256_set1_epi32(static_cast<int>(id));
    for (; from + 8 <= to; from += 8) {
        const auto hit = static_cast<u32>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(wanted, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(list + 4ull * from))))));
        if (hit != 0) {
            return from + static_cast<u32>(std::countr_zero(hit));
        }
    }
    for (; from < to; ++from) {
        if (R<u32>(list + 4ull * from) == id) {
            return from;
        }
    }
    return to;
}
inline u32 FindAddress(u64 list, u32 from, u32 to, u64 address) {
    const __m256i wanted = _mm256_set1_epi64x(static_cast<long long>(address));
    for (; from + 4 <= to; from += 4) {
        const auto hit = static_cast<u32>(_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(wanted, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(list + 8ull * from))))));
        if (hit != 0) {
            return from + static_cast<u32>(std::countr_zero(hit));
        }
    }
    for (; from < to; ++from) {
        if (R<u64>(list + 8ull * from) == address) {
            return from;
        }
    }
    return to;
}
/// One bit for each of the 32 ids at `list` that equals `id`
inline u32 Equal32(u64 list, __m256i wanted) {
    u32 bits = 0;
    for (u32 i = 0; i < 4; ++i) {
        bits |= static_cast<u32>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(wanted, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(list + 32ull * i)))))) << (8 * i);
    }
    return bits;
}
inline bool Among32(u64 list, u32 id) {
    return Equal32(list, _mm256_set1_epi32(static_cast<int>(id))) != 0;
}
/// The same, but the list ends at the first 0
inline bool Among32UntilZero(u64 list, u32 id) {
    const u32 equal = Equal32(list, _mm256_set1_epi32(static_cast<int>(id))), zero = Equal32(list, _mm256_setzero_si256());
    return equal != 0 && std::countr_zero(equal) < std::countr_zero(zero); // (no zero: 32)
}

// ---- where a variable stands in a block

/// The place where each variable was found the last time, by its address. Only a guess: it counts when the block holds the variable there. One table for all threads and all blocks (blocks of the
/// same kind of character have the same order)
std::array<std::atomic<u16>, 8192> places{};

inline std::atomic<u16>& PlaceOf(u64 variable) {
    return places[((variable >> 4) ^ (variable >> 17)) & (places.size() - 1)];
}
/// 0x01ca9680: a block of 32 variables and more is sorted the first time somebody asks it. False: a small one, which never is
inline bool Sorted(u64 block) {
    if (R<u32>(block + 4) >= 32 && R<s32>(R<u64>(block + 0x10)) == -1) [[unlikely]] {
        u64 walk[2]{};
        Game(SortBlock, reinterpret_cast<u64>(walk), block);
    }
    return R<u32>(block + 4) != 0 && R<s32>(R<u64>(block + 0x10)) != -1;
}
/// The search which the game has in every place that asks for a variable. -1: not in the block. `from`: where a list that is not sorted is read from
s32 FindVariable(u64 block, u64 variable, u32 from = 0) {
    const bool sorted = Sorted(block);
    const u32 count = R<u32>(block + 4);
    const u64 order = R<u64>(block + 0x10), keys = R<u64>(block + 8);
    if (!sorted) {
        const u32 at = FindAddress(keys, std::min(from, count), count, variable);
        return at < count ? static_cast<s32>(at) : -1;
    }
    std::atomic<u16>& known = PlaceOf(variable);
    if (const u32 at = known.load(std::memory_order_relaxed); at < count && R<u64>(keys + 8ull * at) == variable) {
        return static_cast<s32>(at);
    }
    c_places_searched.fetch_add(1, std::memory_order_relaxed);
    s32 low = 0;
    u32 high = count;
    while (low < static_cast<s32>(high)) {
        const u32 middle = static_cast<u32>(static_cast<s32>(high - static_cast<u32>(low)) / 2 + low);
        const s32 at = R<s32>(order + 4ull * middle);
        const u64 key = R<u64>(keys + 8ull * static_cast<u32>(at));
        if (key == variable) {
            if (at >= 0 && at < 0x10000) {
                known.store(static_cast<u16>(at), std::memory_order_relaxed);
            }
            return at;
        }
        if (variable < key) {
            high = middle;
        } else {
            low = static_cast<s32>(middle) + 1;
        }
    }
    return -1;
}
inline u64 KindAt(u64 block, u32 at) {
    return R<u64>(block + 0x28) + 0x28ull * at;
}
inline u64 ValueAt(u64 block, u32 at) {
    return R<u64>(block + 0x40) + (at != 0 ? static_cast<s64>(R<s32>(R<u64>(block + 0x30) + 4ull * (at - 1))) : 0);
}
/// A list of values stands there, not one of its elements
inline bool WholeList(u64 block, u64 kind, u32 at) {
    return (R<u8>(kind + 6) & 1) != 0 && R<s8>(R<u64>(block + 0x38) + at) < 0;
}

// ---- 0x01ccf950: one question

template <class T>
inline bool Compare(u32 how, T value, T low, T high) { // (written so that a value that is no number gives what the game's compares give)
    switch (how) {
    case 0:
        return true;
    case 1:
        return value >= low && !(value > high);
    case 2:
        return !(value < low) && !(value > low);
    case 3:
        return value < low || value > low;
    case 4:
        return value > low;
    case 5:
        return value >= low;
    case 6:
        return !(value >= low);
    case 7:
        return !(value > low);
    default:
        return false;
    }
}
inline bool CompareName(u32 how, u32 value, u32 wanted) {
    return how == 0 || (how == 2 && value == wanted) || (how == 3 && value != wanted);
}
/// + 0x28 variable, + 0x30 how, + 0x34 bit 0 the answer turned round, + 0x38 a name, + 0x40 / + 0x48 / + 0x70 two whole numbers / without sign / two numbers
u32 Question(u64 x, u64 q) {
    const u64 variable = R<u64>(q + 0x28);
    const u32 how = R<u32>(q + 0x30), name = R<u32>(q + 0x38);
    const bool turned = (R<u32>(q + 0x34) & 1) != 0;
    const u32 variable_name = R<u32>(variable + 0x28);
    if (variable_name == R<u32>(G(0x06920420))) { // "markers" of the clips that run
        const u64 m = R<u64>(x + 0x118);
        if (m == 0) {
            return 0;
        }
        u32 r = 0;
        if (R<u32>(m + 4) == name) {
            r = R<u32>(m + 0x14);
        } else if (R<u32>(m) == name) {
            r = R<u32>(m + 0x10);
        } else if (R<u32>(m + 8) == name) {
            r = R<u32>(m + 0x18);
        } else if (R<u32>(m + 0xc) == name) {
            r = R<u32>(m + 0x1c);
        } else {
            const u32 count = R<u32>(m + 0x420);
            for (u32 i = 0; i < count; ++i) {
                if (R<u32>(m + 0x24 + 8ull * i) == name) {
                    r = 1;
                    break;
                }
            }
        }
        if (how == 3) {
            r = r == 0 ? 1 : 0;
        }
        return turned ? (r == 0 ? 1 : 0) : r;
    }
    if (variable_name == R<u32>(G(0x06920424))) { // "layerMarkers"
        const u64 list = R<u64>(x + 0x120);
        if (list == 0) {
            return 0;
        }
        const u32 count = R<u32>(list + 8);
        const u32 r = count != 0 && FindId(R<u64>(list), 0, count, name) < count ? 1 : 0;
        return (turned ? 1u : 0u) ^ r ^ (how == 3 ? 1u : 0u);
    }
    u32 r = 0;
    const u64 block = R<u64>(x + 0x100);
    if (const s32 found = FindVariable(block, variable); found >= 0) {
        const u32 at = static_cast<u32>(found);
        const u64 kind = KindAt(block, at), choices = R<u64>(kind + 0x20), value = ValueAt(block, at);
        if (choices == 0) {
            switch (R<u32>(kind)) {
            case 0:
                r = !WholeList(block, kind, at) && Compare<s32>(how, R<s32>(value), R<s32>(q + 0x40), R<s32>(q + 0x44));
                break;
            case 1:
                r = !WholeList(block, kind, at) && Compare<u32>(how, R<u32>(value), R<u32>(q + 0x48), R<u32>(q + 0x4c));
                break;
            case 4:
            case 5:
            case 6:
            case 7:
                r = !WholeList(block, kind, at) && Compare<float>(how, R<float>(value), R<float>(q + 0x70), R<float>(q + 0x74));
                break;
            case 10:
                if (WholeList(block, kind, at)) {
                    r = how == 0 || (how == 2 && Among32(value, name)) || (how == 3 && !Among32(value, name));
                } else {
                    r = CompareName(how, R<u32>(value), name);
                }
                break;
            case 12:
                r = !WholeList(block, kind, at) && CompareName(how, R<u32>(value), name);
                break;
            default:
                break;
            }
        } else if (const u32 form = R<u32>(choices + 8); form == 3 || form == 0) { // one of a fixed list of names
            r = CompareName(how, R<u32>(value), name);
        } else if (form == 1) { // several of them
            r = how == 0 || (how == 2 && Among32UntilZero(value, name)) || (how == 3 && !Among32UntilZero(value, name));
        }
    }
    return turned ? (r == 0 ? 1 : 0) : r;
}

// ---- 0x01cd01a0: a group of questions

enum class Kind { None, Question, Group };
std::atomic<u64> question_leaf{0}, group_leaf{0}; ///< the class an object of each kind really has (the game walks up from it every time)

Kind KindOf(u64 item) {
    const u64 own = R<u64>(item + 0x18), question = R<u64>(G(QuestionClass)), group = R<u64>(G(GroupClass));
    if (own == question || (own != 0 && own == question_leaf.load(std::memory_order_relaxed))) {
        return Kind::Question;
    }
    if (own == group || (own != 0 && own == group_leaf.load(std::memory_order_relaxed))) {
        return Kind::Group;
    }
    for (u64 c = own; c != 0; c = R<u64>(c)) {
        if (c == question) {
            question_leaf.store(own, std::memory_order_relaxed);
            return Kind::Question;
        }
    }
    for (u64 c = own; c != 0; c = R<u64>(c)) {
        if (c == group) {
            group_leaf.store(own, std::memory_order_relaxed);
            return Kind::Group;
        }
    }
    return Kind::None;
}
inline u64 NameEntry(u64 buckets, u32 id) { // (32 chains; an entry: id twice, value, next)
    for (u64 e = R<u64>(buckets + 8ull * (id & 31)); e != 0; e = R<u64>(e + 0x10)) {
        if (R<u64>(e) == ((u64{id} << 32) | id)) {
            return e;
        }
    }
    return 0;
}
/// Who asked, for the answers that scripts may ask for later (x + 0x180: a function of the game that is told every answer; only some characters have it)
struct Teller {
    u64 x, scope, tell, table = 0;
    Teller(u64 x_, u64 scope_) : x{x_}, scope{scope_}, tell{R<u64>(x_ + 0x180)} {}
    void Tell(u64 item, u32 answer) {
        if (tell == 0) {
            return;
        }
        if (tell == G(Remember)) { // 0x01601990 keeps the first answer of a step for each name; nearly always it is there already
            const u64 all = R<u64>(x + 0x1b0);
            if (scope == 0) {
                table = all + 0x498;
            } else if (table == 0) {
                const u64 e = NameEntry(all + 0x5b8, R<u32>(scope + 0xc));
                table = e != 0 ? R<u64>(e + 8) : 0;
            }
            if (table != 0 && NameEntry(table, R<u32>(item + 0xc)) != 0) {
                return;
            }
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(tell)(x, item, answer, scope);
    }
};
u32 GroupOf(Teller& teller, u64 items, u32 count, u32 any, u32 turned) {
    u32 r = count == 0 || any == 0 ? 1 : 0;
    for (u32 i = 0; i < count; ++i) {
        const u64 item = R<u64>(items + 8ull * i);
        if (i + 1 < count) {
            _mm_prefetch(reinterpret_cast<const char*>(R<u64>(items + 8ull * i + 8) + 0x18), _MM_HINT_T0);
        }
        u32 answer = 0;
        if (const Kind kind = KindOf(item); kind == Kind::Question) {
            answer = Question(teller.x, item);
            teller.Tell(item, answer);
        } else if (kind == Kind::Group) {
            answer = GroupOf(teller, R<u64>(item + 0x28), R<u32>(item + 0x30), R<u32>(item + 0x40), R<u32>(item + 0x44));
            teller.Tell(item, answer);
        }
        if (any == 0) { // all of them
            r &= answer;
            if (r == 0) {
                break;
            }
        } else if (any == 1) { // one of them
            r |= answer;
            if (r != 0) {
                break;
            }
        }
    }
    return (turned & 1) != 0 ? (r == 0 ? 1 : 0) : r;
}
u32 Group(u64 x, u64 items, u32 count, u32 any, u32 turned, u64 scope) {
    Teller teller{x, scope};
    const u32 r = GroupOf(teller, items, count, any, turned);
    if (check.load(std::memory_order_relaxed)) [[unlikely]] {
        const u64 told = R<u64>(x + 0x180);
        W<u64>(x + 0x180, 0);
        game_answers = true;
        const u32 theirs = static_cast<u32>(Game(0x01cd01a0, x, items, u64{count}, u64{any}, u64{turned}, scope));
        game_answers = false;
        W<u64>(x + 0x180, told);
        c_checked.fetch_add(1, std::memory_order_relaxed), c_check_wrong.fetch_add(theirs != r ? 1 : 0, std::memory_order_relaxed);
    }
    return r;
}

// ---- 0x01ccd450: a node's bound variables take the values of their sources

/// A list of 32 ids at `to` becomes the list `from` (`count` of them, the rest empty). Nearly always nothing changed
void SetNames32(u64 to, u64 from, u32 count) {
    const u32 used = std::min(count, 32u);
    u32 i = 0;
    for (; i + 8 <= used; i += 8) {
        const __m256i same = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(to + 4ull * i)), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(from + 4ull * i)));
        for (u32 other = ~static_cast<u32>(_mm256_movemask_ps(_mm256_castsi256_ps(same))) & 0xff; other != 0; other &= other - 1) {
            const u64 at = 4ull * (i + static_cast<u32>(std::countr_zero(other)));
            SetName(to + at, R<u32>(from + at));
        }
    }
    for (; i < used; ++i) {
        SetName(to + 4ull * i, R<u32>(from + 4ull * i));
    }
    for (; i < 32; ++i) {
        ClearName(to + 4ull * i);
    }
}
/// The name of a text at `place`. The game looks for it among all names each time (with their lock); here the name is remembered by a number made from the text, and the text compared
void SetNameByText(u64 place, u64 text) {
    if (text == 0 || R<char>(text) == 0) {
        SetName(place, 0);
        return;
    }
    static std::array<std::atomic<u64>, 2048> known{}; // the text's number and, above it, its name. Kept for good, with a hold on the name
    constexpr u64 Low = (1ull << 44) - 1;
    u64 number = 0xcbf29ce484222325ull;
    for (u64 at = text; R<u8>(at) != 0; ++at) {
        number = (number ^ R<u8>(at)) * 0x100000001b3ull;
    }
    number = (number ^ (number >> 32)) & Low;
    const u64 first = number & (known.size() - 1); // (its place; the next seven are looked at as well)
    std::atomic<u64>* free = nullptr;
    for (u64 i = 0; i < 8; ++i) {
        std::atomic<u64>& k = known[(first + i) & (known.size() - 1)];
        const u64 v = k.load(std::memory_order_acquire);
        if (v == 0) {
            free = &k;
            break;
        }
        if ((v & Low) == number) {
            const u32 id = static_cast<u32>(v >> 44);
            if (std::strcmp(reinterpret_cast<const char*>(R<u64>(G(NameTexts) + 32ull * id)), reinterpret_cast<const char*>(text)) == 0) {
                SetName(place, id);
                return;
            }
        }
    }
    c_texts_looked_up.fetch_add(1, std::memory_order_relaxed);
    const u32 id = static_cast<u32>(Game(NameIntern, text, Game(NameHash, text) & 0xffffffff, u64{std::strlen(reinterpret_cast<const char*>(text))}, u64{0})); // (with a hold)
    SetName(place, id);
    if (u64 none = 0; free != nullptr && id != 0 && id < (1u << 20) && free->compare_exchange_strong(none, (u64{id} << 44) | number, std::memory_order_acq_rel)) {
        return; // (the hold stays with the table)
    }
    DropName(id);
}
/// The variable at place `at` of the block. False: a form that is left to the game
bool PullVariable(u64 block, u32 at) {
    const u64 source = R<u64>(R<u64>(block + 0x20) + 8ull * at);
    if (source == 0) {
        return true;
    }
    const u64 kind = KindAt(block, at), to = ValueAt(block, at), from = source + R<u32>(kind + 0x10), choices = R<u64>(kind + 0x20);
    const u32 type = R<u32>(kind), marks = R<u32>(kind + 4);
    const s32 element = R<s8>(R<u64>(block + 0x38) + at);
    if ((marks & 0x10000) == 0) {
        switch (type) {
        case 0:
            if (choices != 0) {
                if (R<u32>(choices + 8) == 3) { // one of a list: the source holds its number among other bits
                    const u32 number = ((1u << (R<u8>(choices + 0x18) & 31)) - 1) & static_cast<u32>(R<s32>(from) >> (R<u8>(choices + 0x14) & 31));
                    SetName(to, R<u32>(Slot(choices, 0x10, u64{number})));
                    return true;
                }
                if (R<u32>(choices + 8) == 0) { // by its text
                    SetNameByText(to, Slot(choices, 0x28, u64{R<u32>(from)}, reinterpret_cast<u64>("<ERROR>")));
                }
                return true; // (others: nothing happens)
            }
            W<u32>(to, R<u32>(from));
            return true;
        case 1:
            if (choices != 0) { // several of a list: one bit each
                u32 names[32], count = 0;
                const u32 known = R<u32>(choices + 0x10);
                for (u32 bits = R<u32>(from); bits != 0; bits &= bits - 1) {
                    const u32 bit = static_cast<u32>(std::countr_zero(bits));
                    if (bit >= known) {
                        break;
                    }
                    if (const u32 id = R<u32>(choices + 0x14 + 4ull * bit); id != 0) {
                        names[count++] = id;
                    }
                }
                SetNames32(to, reinterpret_cast<u64>(names), count);
                return true;
            }
            W<u32>(to, R<u32>(from));
            return true;
        case 2:
        case 3:
            W<u64>(to, R<u64>(from));
            return true;
        case 4:
            W<u32>(to, R<u32>(from));
            return true;
        case 5:
        case 6:
        case 7: {
            const s32 parts = static_cast<s32>(type) - 3; // 2, 3 or 4 numbers
            if (element >= 0) {
                if (type == 7 && (marks & 0x20) != 0 && element < 4) { // one angle of a rotation
                    alignas(16) float angles[4]{};
                    Game(0x0131dfb0, reinterpret_cast<u64>(angles), from);
                    W<float>(to, angles[element]);
                } else if (element < parts) {
                    W<u32>(to, R<u32>(from + 4ull * static_cast<u32>(element)));
                }
            } else {
                std::memmove(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), 4ull * static_cast<u32>(parts));
            }
            return true;
        }
        case 10:
        case 13:
            SetName(to, R<u32>(from));
            return true;
        case 12: {
            const u64 object = R<u64>(from);
            SetName(to, object != 0 ? R<u32>(object + 0xc) : 0);
            return true;
        }
        default:
            return true;
        }
    }
    const u32 size = type <= 1 || type == 4 ? 4 : type == 2 || type == 3 ? 8 : 0; // of one number in a list; names (10, 13) count as such; of the others nothing is taken
    const bool names = type == 10 || type == 13;
    if (size == 0 && !names) {
        return true;
    }
    const bool locked = (marks & 0x400) != 0;
    if (locked) {
        ArrayLock(from);
    }
    const u64 list = R<u64>(from);
    if (names) {
        if (element < 0) {
            SetNames32(to, list, R<u32>(from + 8));
        } else {
            SetName(to, R<u32>(list + 4ull * static_cast<u32>(element)));
        }
    } else if (element < 0) {
        const u32 bytes = std::min(R<u32>(from + 8), 32u) * size;
        std::memmove(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(list), bytes);
        std::memset(reinterpret_cast<void*>(to + bytes), 0, 32ull * size - bytes);
    } else {
        std::memmove(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(list + u64{size} * static_cast<u32>(element)), size);
    }
    if (locked) {
        ArrayUnlock(from);
    }
    return true;
}
/// The check: the values our run has just written are kept aside, the game's function writes them once more from the same sources, the two are compared
void CheckValues(u64 node, u64 block) {
    const u64 variables = R<u64>(node + 0x30), ends = R<u64>(block + 0x30);
    const u32 count = R<u32>(node + 0x38);
    struct Kept {
        u64 at;
        u32 from, size;
    };
    std::array<Kept, 64> kept;
    std::array<u8, 4096> bytes;
    u32 n = 0, used = 0;
    for (u32 i = 0; i < count && n < kept.size(); ++i) {
        const s32 at = FindVariable(block, R<u64>(variables + 8ull * i));
        if (at < 0) {
            continue;
        }
        const u64 value = ValueAt(block, static_cast<u32>(at));
        const s32 size = R<s32>(ends + 4ull * static_cast<u32>(at)) - (at != 0 ? R<s32>(ends + 4ull * static_cast<u32>(at - 1)) : 0);
        if (size <= 0 || used + static_cast<u32>(size) > bytes.size()) {
            continue;
        }
        std::memcpy(bytes.data() + used, reinterpret_cast<const void*>(value), static_cast<u32>(size));
        kept[n++] = {value, used, static_cast<u32>(size)};
        used += static_cast<u32>(size);
    }
    Game(0x01ccd450, node, block);
    for (u32 i = 0; i < n; ++i) {
        c_values_checked.fetch_add(1, std::memory_order_relaxed);
        if (std::memcmp(bytes.data() + kept[i].from, reinterpret_cast<const void*>(kept[i].at), kept[i].size) != 0) {
            c_values_wrong.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
void PullVariables(u64 node, u64 block) {
    const u64 variables = R<u64>(node + 0x30);
    const u32 count = R<u32>(node + 0x38);
    u32 from = 0;
    Sorted(block);
    for (u32 i = 0; i < count; ++i) {
        const s32 at = FindVariable(block, R<u64>(variables + 8ull * i), from);
        if (at < 0) {
            continue;
        }
        from = static_cast<u32>(at);
        if (!PullVariable(block, from)) {
            u8 one[0x40]{}; // a node with this one variable
            W<u64>(reinterpret_cast<u64>(one) + 0x30, variables + 8ull * i);
            W<u32>(reinterpret_cast<u64>(one) + 0x38, 1);
            Game(0x01ccd450, reinterpret_cast<u64>(one), block);
            c_rare_values.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (check.load(std::memory_order_relaxed)) [[unlikely]] {
        CheckValues(node, block);
    }
}

// ---- the records handed to the game's node functions

template <u32 Bytes>
struct alignas(32) Record {
    u8 bytes[Bytes];
    [[nodiscard]] u64 At() const {
        return reinterpret_cast<u64>(bytes);
    }
    template <class T>
    void Set(u32 at, T value) {
        std::memcpy(bytes + at, &value, sizeof(T));
    }
    void Copy(u64 from, u32 at, u32 size) {
        std::memcpy(bytes + at, reinterpret_cast<const void*>(from + at), size);
    }
};
/// The tables of node functions the game builds anew before each use: for the values given to a graph's nodes; for the state that runs while the next one is chosen
struct Tables {
    alignas(32) u64 give[128]{}, state[128]{};
};
Tables tables;
std::atomic<bool> ready{false};
void Ready() {
    if (ready.load(std::memory_order_acquire)) [[likely]] {
        return;
    }
    static std::atomic<bool> taken{false};
    if (!taken.exchange(true)) {
        base = NativeDraw::ImageBase();
        tables.give[0x008 / 8] = G(0x01cc68d0), tables.give[0x088 / 8] = G(0x01d2d900), tables.give[0x090 / 8] = G(0x01d2d9e0), tables.give[0x098 / 8] = G(0x01d2dd00);
        tables.give[0x130 / 8] = G(0x01cc67d0), tables.give[0x138 / 8] = G(0x01cc6850);
        tables.state[0x140 / 8] = G(0x01ccafa0);
        ready.store(true, std::memory_order_release);
    }
    while (!ready.load(std::memory_order_acquire)) {
        _mm_pause();
    }
}
/// The function for node `child` in a table (its class + 0x24 is the number), called with the record; nothing where there is none
inline bool Run(u64 table, u64 record, u64 child) {
    if (child == 0) {
        return false;
    }
    const s32 number = R<s32>(child + 0x24);
    if (number == 0) {
        return false;
    }
    const u64 f = R<u64>(table + 8 * static_cast<s64>(number));
    if (f == 0) {
        return false;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(f)(record, child);
    return true;
}

// ---- 0x01cc63c0: the value of a variable is given to a node

void GiveVariable(u64 w, u64 item) {
    if (item == 0) {
        return;
    }
    const u64 variable = R<u64>(item + 0x30);
    if (variable == 0) {
        return;
    }
    static std::atomic<u64> leaf{0};
    if (const u64 own = R<u64>(variable + 0x18); own != leaf.load(std::memory_order_relaxed)) {
        if (!IsClass(variable, VariableClass)) {
            return;
        }
        leaf.store(own, std::memory_order_relaxed);
    }
    const u64 block = R<u64>(w + 0x108);
    const s32 at = FindVariable(block, variable);
    if (at < 0) {
        return;
    }
    const u32 type = R<u32>(KindAt(block, static_cast<u32>(at)));
    const u32 parts = type == 0 || type == 4 || type == 10 ? 1 : type >= 5 && type <= 7 ? type - 3 : 0;
    const u64 child = R<u64>(item + 0x38);
    if (parts == 0 || child == 0) {
        return;
    }
    const s32 number = R<s32>(child + 0x24);
    const u64 f = number != 0 ? R<u64>(R<u64>(w + 0x48) + 8 * static_cast<s64>(number)) : 0;
    if (f == 0) {
        return;
    }
    const u32 place = R<u32>(w + 0x38);
    const u64 value = ValueAt(block, static_cast<u32>(at));
    W<u32>(w + 0x100, type);
    if (type == 10) {
        const u32 id = R<u32>(value);
        HoldName(id);
        W<u32>(w + 0xf0, id);
    } else {
        std::memcpy(reinterpret_cast<void*>(w + 0xf0), reinterpret_cast<const void*>(value), 4ull * parts);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(f)(w, item);
    if (type == 10) {
        ClearName(w + 0xf0);
    }
    W<u32>(w + 0x38, place);
}
/// All bound values of a graph or a state. `whole`: the record names the running step's lists too (0x01cceb00 leaves them out)
void GiveVariables(u64 x, u64 items, u32 count, u32 round, bool whole) {
    if (count == 0) {
        return;
    }
    const u64 own = R<u64>(x + 0x158);
    for (u32 i = 0; i < count; ++i) {
        Record<0x1c0> w;
        std::memset(w.bytes, 0, sizeof(w.bytes));
        w.Set<u32>(0x0, 0x54494658), w.Set<u32>(0x4, 0x54494158), w.Set<u32>(0x8, 0xffffffff);
        w.Set<u32>(0xc, R<u32>(x + 0xc)), w.Set<u64>(0x18, R<u64>(x + 0x18)), w.Set<u64>(0x28, R<u64>(x + 0x28)), w.Set<u64>(0x40, R<u64>(x + 0x40));
        w.Set<u64>(0x48, own != 0 ? own : reinterpret_cast<u64>(tables.give));
        w.Set<u64>(0x108, R<u64>(x + 0x100)), w.Set<u64>(0x110, R<u64>(x + 0x120)), w.Set<u32>(0x11c, round);
        if (whole) {
            w.Set<u64>(0x120, R<u64>(x + 0x180)), w.Set<u64>(0x128, R<u64>(x + 0x1b0));
        }
        GiveVariable(w.At(), R<u64>(items + 8ull * i));
    }
}

// ---- a node's place in the table of a graph

/// Looked for from the last place on, then from the start (x + 0x38 keeps the place). False: not in the table
inline bool FindNode(u64 x, u64 node, u32& at) {
    const u64 table = R<u64>(x + 0x40), nodes = R<u64>(table + 0x10);
    const u32 last = R<u32>(x + 0x38), count = R<u32>(table + 8);
    if (last < count) {
        at = FindAddress(nodes, last, count, node);
        if (at < count) {
            W<u32>(x + 0x38, at);
            return true;
        }
    }
    at = FindAddress(nodes, 0, last, node);
    if (at < last) {
        W<u32>(x + 0x38, at);
        return true;
    }
    return false;
}
inline u64 NodeValue(u64 table, u32 at) {
    return R<u64>(table + 0x28) + (at != 0 && at < R<u32>(table + 8) ? static_cast<s64>(R<s32>(R<u64>(table + 0x18) + 4ull * (at - 1))) : 0);
}
/// A node below one that starts anew starts anew as well
inline void StartAnew(u64 x, u64 child) {
    const u32 place = R<u32>(x + 0x38);
    if (u32 at = 0; FindNode(x, child, at)) {
        W<u8>(R<u64>(R<u64>(x + 0x40) + 0x20) + at, 0);
    }
    W<u32>(x + 0x38, place);
}

// ---- 0x01cceb00 and 0x0160a6c0 (whole): a graph

void Graph(u64 x, u64 node, bool whole) {
    u32 at = 0;
    if (!FindNode(x, node, at)) {
        return;
    }
    c_graphs.fetch_add(1, std::memory_order_relaxed);
    const u64 table = R<u64>(x + 0x40), child = R<u64>(node + 0x28), rounds = NodeValue(table, at);
    if (rounds == 0) {
        return;
    }
    const u64 state = R<u64>(table + 0x20) + at;
    const u8 before = R<u8>(state);
    if (before == 0) {
        W<u8>(state, 1);
        StartAnew(x, child);
    }
    if (before <= 1) {
        PullVariables(node, R<u64>(x + 0x100));
        const u32 round = R<u32>(rounds) + 1;
        W<u32>(rounds, round);
        GiveVariables(x, R<u64>(node + 0x60), R<u32>(node + 0x68), round, whole);
    }
    Run(R<u64>(x + 0x48), x, child);
}

// ---- 0x0160b5a0: a state, one step

void State(u64 z, u64 state_node) {
    u32 at = 0;
    if (!FindNode(z, state_node, at)) {
        return;
    }
    const u64 table = R<u64>(z + 0x40), times = NodeValue(table, at), state = R<u64>(table + 0x20) + at, child = R<u64>(state_node + 0x58);
    if (times == 0) {
        return;
    }
    const u8 before = R<u8>(state);
    if (before == 0) {
        W<u8>(state, 1);
        W<u64>(times, 0);
        if (child != 0) {
            StartAnew(z, child);
        }
    }
    if (before <= 2) {
        const float time = R<float>(times) + R<float>(z + 0xc);
        W<float>(times, time);
        W<float>(times + 4, time * 30.0f);
        const u32 round = R<u32>(times + 8) + 1;
        W<u32>(times + 8, round);
        GiveVariables(z, R<u64>(state_node + 0xc8), R<u32>(state_node + 0xd0), round, true);
        if (Run(R<u64>(z + 0x48), z, child)) {
            const u64 poses = R<u64>(z + 0x110), list = R<u64>(poses + 8);
            if (const u32 n = R<u32>(list + 4); n + 1 < R<u32>(list)) { // one pose step more: how far the state's movement carries the body
                const u64 step = list + 8 + 0x60ull * n;
                W<u64>(step, G(0x01cc9f70));
                W<u64>(step + 0x10, R<u64>(state_node + 0x68)), W<u64>(step + 0x18, R<u64>(state_node + 0x70));
                W<u32>(list + 4, n + 1);
            }
            W<u8>(state, R<u8>(z + 0xd8));
        }
    }
    W<u32>(z + 0xd8, R<u8>(state));
}

// ---- a state machine: the ring of active states

struct Ring {
    u64 at;
    [[nodiscard]] u64 StateAt(u32 i) const { return R<u64>(at + 8ull * (i & 15)); }
    [[nodiscard]] u64 WayAt(u32 i) const { return R<u64>(at + 0x80 + 8ull * (i & 15)); }
    [[nodiscard]] u64 TableAt(u32 i) const { return R<u64>(at + 0x100 + 8ull * (i & 15)); }
    [[nodiscard]] u32 First() const { return R<u32>(at + 0x1c0); }
    [[nodiscard]] u32 Current() const { return R<u32>(at + 0x1c4); }
    [[nodiscard]] u32 Wanted() const { return R<u32>(at + 0x1c8); }
    [[nodiscard]] u32 End() const { return R<u32>(at + 0x1d0); }
    [[nodiscard]] bool Made(u32 i) const { return (R<u16>(at + 0x1d4) >> (i & 15) & 1) != 0; }
    [[nodiscard]] u32 Active() const { return End() == Current() ? 0 : std::min(Current() + 1 - First(), 16u); }
};

/// The node of the current state runs with a record of its own (in 0x01cd0420, 0x01cd1c90)
void RunState(u64 x, u64 state, u64 table) {
    Record<0x1e0> y;
    std::memset(y.bytes, 0, sizeof(y.bytes));
    const u64 own = R<u64>(x + 0x128), functions = own != 0 ? own : reinterpret_cast<u64>(tables.state);
    y.Set<u64>(0x0, R<u64>(x)), y.Set<u32>(0x8, 0xffffffff), y.Copy(x, 0xc, 4), y.Copy(x, 0x18, 8), y.Copy(x, 0x28, 8);
    y.Set<u64>(0x40, table != 0 ? table : R<u64>(x + 0x40)), y.Set<u64>(0x48, functions);
    y.Copy(x, 0xf0, 4), y.Set<u32>(0xf4, MinusOne), y.Copy(x, 0xf8, 4), y.Copy(x, 0x100, 0x74), y.Copy(x, 0x178, 0x10);
    Run(functions, y.At(), R<u64>(state + 0x58));
}
/// 0x01cd0b10: the state's two times become variables that questions can ask for
void PublishTimes(u64 x, u64 state, u64 table) {
    const u32 nodes = R<u32>(table + 8);
    const u32 at = FindAddress(R<u64>(table + 0x10), 0, nodes, state);
    if (at >= nodes) {
        return;
    }
    const u64 times = NodeValue(table, at);
    if (times == 0) {
        return;
    }
    const u64 block = R<u64>(x + 0x100), names = R<u64>(block + 0x18);
    const u32 count = R<u32>(block + 4);
    Sorted(block);
    u32 from = 0;
    if (const u32 first = FindId(names, 0, count, R<u32>(G(0x069b289c))); first < count) {
        W<u32>(ValueAt(block, first), R<u32>(times));
        from = first;
    }
    if (const u32 second = FindId(names, from, count, R<u32>(G(0x069b28a0))); second < count) {
        W<u32>(ValueAt(block, second), R<u32>(times + 4));
    }
}

// ---- 0x01cd0420: which states could come next

struct Candidate {
    u64 state, way; ///< the state; the way there from the current state (0: a state that can be entered from everywhere)
    u32 order;
    float after;
};
static_assert(sizeof(Candidate) == 0x18);

/// The states of a machine that can be entered from everywhere (they have questions of their own, + 0x48). The game looks at every state for them, some 70 a machine. Which they are is part of the
/// machine as it was loaded; the mark that takes a state out for a while (+ 0x86 bit 7) is looked at each time. One state a call is looked at again, in turn: a list that is wrong is made anew
struct Entrances {
    u64 machine = 0, states = 0, front = 0, back = 0;
    u32 count = 0, turn = 0, used = 0;
    std::array<u16, 26> at{};
};
thread_local std::array<Entrances, 256> entrances;

/// 0: this machine has too many of them, or none of its states can be named by a small number
const Entrances* EntrancesOf(u64 machine) {
    const u64 states = R<u64>(machine + 0x30);
    const u32 count = R<u32>(machine + 0x38);
    if (count == 0 || count > 0xffff) {
        return nullptr;
    }
    Entrances& e = entrances[((machine >> 4) * 0x9e3779b1ull >> 12) & (entrances.size() - 1)];
    const u64 front = R<u64>(states), back = R<u64>(states + 8ull * (count - 1));
    if (e.machine == machine && e.states == states && e.count == count && e.front == front && e.back == back) {
        e.turn = e.turn + 1 < count ? e.turn + 1 : 0;
        const bool has = R<u32>(R<u64>(states + 8ull * e.turn) + 0x48) != 0;
        if (e.used > e.at.size() || has == (std::find(e.at.begin(), e.at.begin() + e.used, static_cast<u16>(e.turn)) != e.at.begin() + e.used)) {
            return e.used <= e.at.size() ? &e : nullptr;
        }
        c_lists_wrong.fetch_add(1, std::memory_order_relaxed);
    }
    e.machine = machine, e.states = states, e.count = count, e.front = front, e.back = back, e.turn = 0, e.used = 0;
    c_lists_made.fetch_add(1, std::memory_order_relaxed);
    for (u32 i = 0; i < count; ++i) {
        if (R<u32>(R<u64>(states + 8ull * i) + 0x48) != 0) {
            if (e.used == e.at.size()) {
                e.used = static_cast<u32>(e.at.size()) + 1;
                return nullptr;
            }
            e.at[e.used++] = static_cast<u16>(i);
        }
    }
    return &e;
}
/// 0x01cd0c80
u32 OrderOf(u64 items, u32 count) {
    u32 order = 0;
    for (u32 i = 0; i < count; ++i) {
        const u64 item = R<u64>(items + 8ull * i);
        if (const Kind kind = KindOf(item); kind == Kind::Question) {
            order += R<u32>(item + 0x30) != 0 ? R<u32>(R<u64>(item + 0x28) + 0x2c) : 0;
        } else if (kind == Kind::Group) {
            order += OrderOf(R<u64>(item + 0x28), R<u32>(item + 0x30));
        }
    }
    return order;
}
/// How many of the candidates in `list` tie for the best (they stand first). `room`: how many fit in
u32 SelectNext(u64 x, u64 machine, Ring ring, Candidate* list, u32 room) {
    if ((R<u8>(x + 0x170) & 2) != 0) {
        return 0;
    }
    c_selects.fetch_add(1, std::memory_order_relaxed);
    u32 count = 0;
    u64 current = 0, table = 0;
    if (ring.Current() < ring.End()) {
        current = ring.StateAt(ring.Current()), table = ring.TableAt(ring.Current());
    }
    if (list != nullptr) {
        const auto add = [&](u64 state) { // a state that can be entered from everywhere; false: no room
            if (R<u32>(state + 0x48) != 0 && (R<u8>(state + 0x86) & 0x80) == 0) {
                if (count >= room) {
                    return false;
                }
                list[count++] = {state, 0, 0, 1.0f};
            }
            return true;
        };
        const u64 states = R<u64>(machine + 0x30);
        if (const Entrances* e = EntrancesOf(machine); e != nullptr) {
            for (u32 i = 0; i < e->used && add(R<u64>(states + 8ull * e->at[i])); ++i) {
            }
        } else {
            for (u32 i = 0, n = R<u32>(machine + 0x38); i < n && add(R<u64>(states + 8ull * i)); ++i) {
            }
        }
        if (current != 0) {
            u64 seen = 0; // one bit for each address found so far, so that most ways need no search
            const auto bit = [](u64 state) { return 1ull << (((state >> 4) ^ (state >> 10)) & 63); };
            for (u32 i = 0; i < count; ++i) {
                seen |= bit(list[i].state);
            }
            const u64 ways = R<u64>(current + 0x28);
            for (u32 i = 0, n = R<u32>(current + 0x30); i < n; ++i) {
                const u64 way = R<u64>(ways + 8ull * i), to = R<u64>(way + 0x40);
                if (to == 0 || R<u32>(way + 0x30) == 0 || (R<u8>(to + 0x86) & 0x80) != 0) {
                    continue;
                }
                if ((seen & bit(to)) != 0) {
                    const auto same = std::find_if(list, list + count, [&](const Candidate& c) { return c.state == to; });
                    if (same != list + count) {
                        same->way = way;
                        continue;
                    }
                }
                if (count >= room) {
                    break;
                }
                list[count++] = {to, way, 0, 1.0f}, seen |= bit(to);
            }
        }
    }
    if (current != 0) {
        RunState(x, current, table);
        PublishTimes(x, current, table);
    }
    u32 left = 0;
    for (u32 i = 0; i < count; ++i) {
        Candidate& c = list[i];
        const u32 questions = R<u32>(c.state + 0x48);
        bool open = false; // reached by its own questions
        if (questions != 0) {
            open = Group(x, R<u64>(c.state + 0x40), questions, R<u32>(c.state + 0x78), 0, machine) != 0;
            if (open) {
                c.way = 0;
            }
        }
        if (!open) {
            if (c.way == 0) {
                c.state = questions != 0 ? 0 : c.state;
            } else if (Group(x, R<u64>(c.way + 0x28), R<u32>(c.way + 0x30), R<u32>(c.way + 0x54), 0, machine) == 0) {
                c.state = 0;
            }
        }
        left += c.state != 0 ? 1 : 0;
    }
    u32 best = 0;
    if (left == 1) {
        const auto one = std::find_if(list, list + count, [](const Candidate& c) { return c.state != 0; });
        if (one != list) {
            std::swap(*one, *list);
        }
    } else if (left > 1) { // the game's sorting, so that candidates that tie keep the game's order
        Game(GuestSort, reinterpret_cast<u64>(list), u64{count}, u64{0x18}, G(0x01cd0c60));
    }
    if (left != 0) {
        const float own = R<float>(machine + 0x68), by_way = R<float>(machine + 0x6c);
        for (u32 i = 0; i < left; ++i) {
            Candidate& c = list[i];
            c.order = 0;
            if (const u32 n = R<u32>(c.state + 0x48); n != 0) {
                c.after = own + R<float>(c.state + 0x64);
                c.order += OrderOf(R<u64>(c.state + 0x40), n);
            }
            if (const u32 n = c.way != 0 ? R<u32>(c.way + 0x30) : 0; n != 0) {
                c.after = by_way + R<float>(c.way + 0x4c);
                c.order += OrderOf(R<u64>(c.way + 0x28), n);
            }
        }
        if (left > 1) {
            Game(GuestSort, reinterpret_cast<u64>(list), u64{left}, u64{0x18}, G(0x01cd0d40));
        }
        for (best = 1; best < left && !(list[0].after < list[best].after) && list[best].order >= list[0].order; ++best) {
        }
    }
    if (best == 0 && ring.End() == ring.Current()) { // nothing runs yet: the machine's first state
        u64 first = R<u64>(machine + 0x48);
        if (first == 0) {
            if (R<u32>(machine + 0x38) == 0) {
                return 0;
            }
            first = R<u64>(R<u64>(machine + 0x30));
        }
        list[0].state = first, list[0].way = 0;
        best = 1;
    }
    return best;
}

/// SelectNext, and in the check the game's 0x01cd0420 on the same input behind it: as many best states, the same ones, in the same order. (It runs the current state's node and writes its two
/// times once more, as the game itself does twice in a step; nothing is entered or left by it)
u32 Choose(u64 x, u64 machine, Ring ring, Candidate* list, u32 room) {
    const u32 best = SelectNext(x, machine, ring, list, room);
    if (!check.load(std::memory_order_relaxed) || list == nullptr || room > 256 || (R<u8>(x + 0x170) & 2) != 0) [[likely]] {
        return best;
    }
    Candidate theirs[256];
    const u64 told = R<u64>(x + 0x180);
    W<u64>(x + 0x180, 0);
    const bool before = game_answers;
    game_answers = true;
    const u32 count = static_cast<u32>(Game(0x01cd0420, x, machine, ring.at, reinterpret_cast<u64>(theirs), u64{room}));
    game_answers = before;
    W<u64>(x + 0x180, told);
    const bool first = ring.End() == ring.Current(); // nothing runs: only the state and the way are set for sure
    bool same = count == best;
    for (u32 i = 0; same && i < best; ++i) {
        same = theirs[i].state == list[i].state && theirs[i].way == list[i].way &&
               (first || (theirs[i].order == list[i].order && std::bit_cast<u32>(theirs[i].after) == std::bit_cast<u32>(list[i].after)));
    }
    c_choices_checked.fetch_add(1, std::memory_order_relaxed), c_choices_wrong.fetch_add(same ? 0 : 1, std::memory_order_relaxed);
    return best;
}

// ---- 0x0160bde0: a state machine, one step

/// A list of the game: + 0 data, + 8 count, + 0xc room, + 0x10 the heap it comes from
void Reserve(u64 list, u32 room, u32 size) {
    W<u32>(list + 0xc, room);
    const u64 data = R<u64>(list);
    const u32 heap_number = data == 0 ? R<u32>(list + 0x10) : R<u16>(data - 0xe);
    const u64 heap = R<u64>(G(Heaps) + 8ull * heap_number);
    W<u64>(list, data == 0 ? Slot(heap, 0x20, u64{room} * size, u64{8}, u64{1}) : Slot(heap, 0x28, data, u64{room} * size, u64{8}, u64{1}));
}
/// One place more (the game's steps of growing)
u64 Append(u64 list, u32 size) {
    const u32 at = R<u32>(list + 8), count = at + 1;
    W<u32>(list + 8, count);
    if (R<u32>(list + 0xc) < count) {
        Reserve(list, std::min(std::min((count >> 1) + 1, size == 8 ? 0x80000u : 0x40000u) + count, 0x1fffffffu), size);
    }
    return R<u64>(list) + u64{size} * at;
}
struct List {
    u64 data = 0;
    u32 count = 0, room = 0, heap = 0, lock = 0;
    [[nodiscard]] u64 At() const {
        return reinterpret_cast<u64>(this);
    }
};
/// What a machine needs while it runs, kept for the next one. One for each depth: a state can hold a machine
struct Bench {
    List last, taken, events; ///< the states that ran last below this one; two lists of (number, object) the nodes below fill
    alignas(32) u8 markers[0x440]{}; ///< the record of the clips' markers: 4 names, + 0x10 numbers, + 0x20 pairs of (number, name), + 0x420 count. All 0 while nobody uses it
};
thread_local std::array<Bench, 12> benches;
thread_local u32 depth = 0;

void Empty(List& list, u32 object_at, u32 size) {
    for (u32 i = 0; i < list.count; ++i) {
        const u64 place = list.data + u64{size} * i + object_at;
        if (const u64 o = R<u64>(place); o != 0) {
            W<u64>(place, 0);
            Release(o);
        }
    }
    list.count = 0;
}
/// Everything in `from` goes to the end of the game's list `to` (with the holds on the objects); without such a list the holds are given back
void MoveAll(u64 to, List& from, u32 object_at, u32 size) {
    if (to == 0) {
        Empty(from, object_at, size);
        return;
    }
    if (from.count != 0) {
        const u32 before = R<u32>(to + 8), count = before + from.count;
        if (R<u32>(to + 0xc) < count) {
            Reserve(to, count, size);
        }
        std::memcpy(reinterpret_cast<void*>(R<u64>(to) + u64{size} * before), reinterpret_cast<const void*>(from.data), u64{size} * from.count);
        W<u32>(to + 8, count);
        from.count = 0;
    }
}
void PushList(u64 stack, u32 number, const List& list) {
    const u64 at = Append(stack, 16);
    W<u32>(at, number), W<u64>(at + 8, list.At());
}
/// 0x01cca920 and 0x0160bc90 around the use of a marker record
struct Markers {
    static constexpr u64 Names[4] = {0x069202e0, 0x069202e4, 0x069202e8, 0x069202ec};
    u64 at;
    explicit Markers(Bench& bench) : at{reinterpret_cast<u64>(bench.markers)} {
        for (u32 i = 0; i < 4; ++i) {
            SetName(at + 4ull * i, R<u32>(G(Names[i])));
        }
    }
    ~Markers() {
        __m256i any = _mm256_setzero_si256();
        for (u32 i = 0x20; i < 0x420; i += 32) {
            any = _mm256_or_si256(any, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(at + i)));
        }
        if (_mm256_testz_si256(any, any) == 0) {
            for (u32 i = 0x420; i > 0x20; i -= 4) { // (the game gives both words of a pair back as names)
                ClearName(at + i - 4);
            }
        }
        for (u32 i = 4; i > 0; --i) {
            ClearName(at + 4ull * (i - 1));
        }
        std::memset(reinterpret_cast<void*>(at + 0x10), 0, 0x10);
        W<u32>(at + 0x420, 0);
    }
    Markers(const Markers&) = delete;
    Markers& operator=(const Markers&) = delete;
};
/// "Animation.State.Enqueue" / "Animation.State.Dequeue" for the character and the state
void TellStateChange(bool entered, u64 character, u64 state) {
    static std::atomic<u32> names[2]{};
    std::atomic<u32>& known = names[entered ? 1 : 0];
    u32 name = known.load(std::memory_order_acquire);
    if (name == 0) { // (kept for good; two threads at once: the same id, one hold too many)
        static constexpr const char* text[2] = {"Animation.State.Dequeue", "Animation.State.Enqueue"};
        const u64 t = reinterpret_cast<u64>(text[entered ? 1 : 0]);
        name = static_cast<u32>(Game(NameIntern, t, Game(NameHash, t) & 0xffffffff, u64{0x17}, u64{0}));
        known.store(name, std::memory_order_release);
    }
    const u64 heap_at = GuestTcb() - 0x40, heap = R<u64>(G(Heaps)), before = R<u64>(heap_at);
    W<u64>(heap_at, heap);
    const u64 event = Game(GuestNew, u64{0x18});
    W<u64>(event, G(StateEventTable)), W<u32>(event + 8, 0);
    const u32 ids[3] = {name, R<u32>(character + 0xc), R<u32>(state + 0xc)};
    for (u32 i = 0; i < 3; ++i) {
        HoldName(ids[i]);
        W<u32>(event + 0xc + 4ull * i, ids[i]);
    }
    Game(PostEvent, R<u64>(R<u64>(G(App)) + 0xd0), event);
    if (const u32 holds = R<u32>(event + 8); holds == 0 || holds == Gone) {
        Slot(event, 8);
    }
    W<u64>(heap_at, before != 0 ? before : heap);
}
/// 0x01cd1470 and its twin inside 0x0160bde0 (`mix`: which of the two ways of mixing): the two poses on top of the stack become one
void QueueMix(u64 poses, u64 machine, u32 depth_before, u64 from, u64 to, u32 number, s32 curve, float length, float part, u64 mix) {
    if (R<u32>(poses) - 2 != depth_before) {
        return;
    }
    W<u32>(poses, depth_before);
    const u64 list = R<u64>(poses + 8);
    const u32 n = R<u32>(list + 4);
    const u64 step = list + 8 + 0x60ull * n;
    const bool room = n + 1 < R<u32>(list);
    if (length > 0.0f) {
        const float time = part * length;
        const auto between = [](float v, float top) { // 0 to top, as the game's compares do it
            const float low = v < top ? v : top;
            return v < 0.0f ? 0.0f : low;
        };
        float weight;
        if (curve >= 0 && curve <= 2) {
            const float t = between(between(time, length) / length, 1.0f), rest = 1.0f - t;
            weight = curve == 0 ? t * t * (rest * 3.0f + t) : curve == 1 ? t * t * t : ((rest * 3.0f + t) * t + rest * rest * 3.0f) * t;
        } else {
            weight = time / length;
        }
        if (!room) {
            return;
        }
        W<u64>(step, G(mix)), W<float>(step + 0x10, weight), W<u64>(step + 0x18, 0);
        W<u64>(step + 0x20, from != 0 ? from + 0x40 : 0), W<u64>(step + 0x28, from != 0 ? from + 0x28 : 0);
        W<u32>(step + 0x30, to != 0 ? R<u32>(to + 0x40) : 0), W<u64>(step + 0x38, to != 0 ? to + 0x28 : 0);
        W<u32>(step + 0x40, number), W<u32>(step + 0x44, 0), W<u64>(step + 0x48, machine);
    } else {
        if (!room) {
            return;
        }
        W<u64>(step, G(0x01cca350));
    }
    W<u32>(list + 4, n + 1);
    W<u32>(poses, R<u32>(poses) + 1);
}
/// 0x01cd1270: how far each change of state is. `length` in seconds, `part` 0 to 1, `done`; the first place is the oldest state and has none
void AdvanceTimes(u64 x, Ring ring, float* length, float* part, u32* done) {
    const u32 count = ring.Active(), first = ring.First();
    const float step = R<float>(x + 0xc);
    for (u32 i = 1; i < count; ++i) {
        const u64 way = ring.WayAt(first + i), time_at = ring.at + 0x180 + 4ull * ((first + i) & 15);
        const float of_way = way != 0 ? R<float>(way + 0x48) : -1.0f, time = step + R<float>(time_at);
        const float all = 0.0f <= of_way ? of_way : R<float>(ring.StateAt(first + i) + 0x60);
        const float so_far = all > 0.0f ? time / all : 1.0f;
        W<float>(time_at, time);
        length[i] = all, part[i] = so_far < 1.0f ? so_far : 1.0f, done[i] = all > 0.0f ? (time >= all ? 1 : 0) : 1;
    }
}
void Machine(u64 x, u64 machine) {
    u32 at = 0;
    if (!FindNode(x, machine, at)) {
        return;
    }
    c_machines.fetch_add(1, std::memory_order_relaxed);
    const u64 table = R<u64>(x + 0x40), lists = R<u64>(x + 0x1b0), state = R<u64>(table + 0x20) + at;
    const Ring ring{NodeValue(table, at)};
    const auto collects = [&] { return R<u32>(x + 0x1c0) == 0; }; // the first round of a step: the lists of what ran are filled
    Bench& bench = benches[depth];
    ++depth;
    const bool collected = collects();
    if (collected) {
        for (List* l : {&bench.last, &bench.taken, &bench.events}) {
            if (l->data == 0) {
                l->heap = 0;
                Reserve(l->At(), 64, l == &bench.last ? 8 : 16);
            }
        }
        if (const u64 machines = R<u64>(lists + 0x330); machines != 0) {
            const u64 to = Append(machines, 16);
            W<u64>(to, ring.at), W<u64>(to + 8, machine);
            HoldObject(machine);
        }
        PushList(lists + 0x288, 8, bench.last);
        PushList(lists + 0x2a0, 0, bench.taken);
        if (const u64 deeper = R<u64>(lists + 0x318); deeper != 0 && R<u32>(deeper + 8) < 0x20) {
            PushList(deeper, R<u32>(lists + 0x320), bench.events);
        }
    }
    if (R<u8>(state) == 0) {
        std::memset(reinterpret_cast<void*>(ring.at + 0x1c0), 0, 0x16);
        W<u8>(state, 1);
    }
    if (R<u8>(state) <= 2) {
        const u64 markers = R<u64>(x + 0x118);
        W<u32>(markers + 0x420, 0);
        std::memset(reinterpret_cast<void*>(markers + 0x10), 0, 0x10);
        std::array<u64, 16> before{}, states{}, ways{}, node_tables{};
        const u32 before_count = ring.Active();
        for (u32 i = 0; i < before_count; ++i) {
            before[i] = ring.StateAt(ring.First() + i);
        }
        const auto chooses = [&] { return R<u32>(x + 0x1c0) == 0 || R<u32>(x + 0x1c4) != 0; };
        if (chooses()) {
            Candidate list[256];
            const bool traced = (R<u8>(machine + 0x28) & 1) != 0; // (the game prints what it does)
            const u32 best = traced ? static_cast<u32>(Game(0x01cd0420, x, machine, ring.at, reinterpret_cast<u64>(list), u64{256})) : Choose(x, machine, ring, list, 256);
            if (best != 0) {
                Game(0x01cd0d70, ring.at, reinterpret_cast<u64>(list), u64{best});
            }
            const u32 current = ring.Current(), end = ring.End(), wanted = ring.Wanted();
            const bool to_make = current < end && ring.StateAt(current) != 0 && !ring.Made(current);
            const bool to_enter = current < wanted && wanted < end && ring.StateAt(wanted) != 0 && !ring.Made(wanted);
            if (to_make || to_enter) {
                Game(0x01cd0e90, x, machine, ring.at);
            }
        }
        std::array<float, 16> length{}, part{};
        std::array<u32, 16> done{};
        AdvanceTimes(x, ring, length.data(), part.data(), done.data());
        if (const u32 count = ring.Active(); count != 0) {
            const u32 first = ring.First();
            u32 newest_done = 0;
            for (u32 i = 0; i < count; ++i) {
                states[i] = ring.StateAt(first + i), node_tables[i] = ring.TableAt(first + i), ways[i] = ring.WayAt(first + i);
                newest_done = done[i] != 0 ? i : newest_done;
            }
            const u32 poses_before = R<u32>(R<u64>(x + 0x110)), layers_before = R<u32>(lists + 0x398);
            const float step = R<float>(x + 0xc);
            float own_step = step;
            u32 asked_step = MinusOne; // a state below may ask for another length of the step (z + 0xf4)
            for (u32 i = 0; i < count; ++i) {
                Record<0x1d8> z;
                std::memset(z.bytes, 0, 0x100);
                const u64 character = R<u64>(x + 0x28);
                z.Set<u64>(0x0, R<u64>(x)), z.Set<u32>(0x8, 0xffffffff), z.Copy(x, 0x18, 8), z.Set<u64>(0x28, character);
                z.Set<u64>(0x40, node_tables[i] != 0 ? node_tables[i] : R<u64>(x + 0x40)), z.Copy(x, 0x48, 8), z.Copy(x, 0xf0, 4), z.Copy(x, 0xf8, 4);
                z.Copy(x, 0x100, 0x88), z.Copy(x, 0x1b0, 0x28);
                z.Set<u64>(0x188, 0);
                if (character != 0) {
                    std::memcpy(z.bytes + 0x190, reinterpret_cast<const void*>(character + 0x120), 16);
                    std::memcpy(z.bytes + 0x1a0, reinterpret_cast<const void*>(character + 0x140), 16);
                } else {
                    for (u32 k = 0; k < 8; ++k) {
                        z.Set<u32>(0x190 + 4 * k, k % 4 == 3 ? One : 0);
                    }
                }
                if (i != 0) {
                    const float asked = length[i] > 0.0f ? -1.0f : std::bit_cast<float>(asked_step);
                    if (!(length[i] <= 0.0f)) {
                        own_step = step;
                    }
                    if (asked >= 0.0f) {
                        own_step = asked;
                    }
                }
                z.Set<float>(0xc, own_step), z.Set<u32>(0xf4, MinusOne);
                if (i < newest_done) {
                    z.Set<u32>(0x170, R<u32>(x + 0x170) | 4);
                }
                {
                    const Markers own{bench};
                    W<u64>(x + 0x118, own.at);
                    if (chooses()) {
                        const u32 current = ring.Current(); // 0x01cd1c90
                        const bool runs = current < ring.End();
                        RunState(x, runs ? ring.StateAt(current) : 0, runs ? ring.TableAt(current) : 0);
                    }
                    W<u64>(x + 0x118, markers);
                }
                if (collects()) {
                    Empty(bench.last, 0, 8), Empty(bench.taken, 8, 16), Empty(bench.events, 8, 16);
                }
                c_states.fetch_add(1, std::memory_order_relaxed);
                State(z.At(), states[i]);
                asked_step = R<u32>(z.At() + 0xf4);
                W<u32>(x + 0xf8, R<u32>(z.At() + 0xf8));
                if (i == 0) {
                    if (count == 1) { // one of the machine's last states (+ 0x50): it is finished when the state is
                        const u32 ends = R<u32>(machine + 0x58);
                        if (ends != 0 && FindAddress(R<u64>(machine + 0x50), 0, ends, states[0]) < ends) {
                            W<u8>(state, R<u8>(z.At() + 0xd8));
                        }
                    }
                    continue;
                }
                const u64 way = ways[i], by = way != 0 ? way + 0x58 : states[i] + 0x7c; // number, curve, and the two lists of bones (the state has them a little apart)
                const u64 from = R<u64>(way != 0 ? way + 0x60 : states[i] + 0x88), to = R<u64>(way != 0 ? way + 0x68 : states[i] + 0x90);
                QueueMix(R<u64>(x + 0x110), machine, poses_before, from, to, R<u32>(by), R<s32>(by + 4), length[i], part[i], collects() ? 0x01ef4a60 : 0x0160dcb0);
                if (static_cast<s32>(R<u32>(lists + 0x398) - layers_before) > 1) { // two layers became one: the older goes
                    const u64 place = R<u64>(lists + 0x390) + 16ull * layers_before;
                    if (const u64 o = R<u64>(place + 8); o != 0) {
                        W<u64>(place + 8, 0);
                        Release(o);
                    }
                    const u64 data = R<u64>(lists + 0x390) + 16ull * layers_before;
                    std::memmove(reinterpret_cast<void*>(data), reinterpret_cast<const void*>(data + 16), 16ull * (R<u32>(lists + 0x398) - layers_before) - 16);
                    W<u32>(lists + 0x398, R<u32>(lists + 0x398) - 1);
                }
            }
            for (u32 i = count; i-- > 1;) {
                if (done[i] != 0) { // the states before it are left
                    Game(0x01cd1650, x, ring.at, reinterpret_cast<u64>(done.data()));
                    break;
                }
            }
            if (collects()) {
                std::array<u64, 16> after{};
                const u32 after_count = ring.Active();
                const u64 running = R<u64>(lists + 0x340);
                for (u32 i = 0; i < after_count; ++i) {
                    after[i] = ring.StateAt(ring.First() + i);
                    if (running != 0) {
                        W<u64>(Append(running, 8), after[i]);
                        HoldObject(after[i]);
                    }
                }
                if (after_count != 0) {
                    W<u64>(Append(bench.last.At(), 8), after[after_count - 1]);
                    HoldObject(after[after_count - 1]);
                }
                if ((R<u8>(x + 0x170) & 0x20) == 0) {
                    const u64 character = R<u64>(x + 0x28);
                    const auto among = [](const std::array<u64, 16>& list, u32 n, u64 s) { return std::find(list.begin(), list.begin() + n, s) != list.begin() + n; };
                    for (u32 i = 0; i < after_count; ++i) {
                        if (!among(before, before_count, after[i])) {
                            TellStateChange(true, character, after[i]);
                        }
                    }
                    for (u32 i = 0; i < before_count; ++i) {
                        if (!among(after, after_count, before[i])) {
                            TellStateChange(false, character, before[i]);
                        }
                    }
                }
            }
            W<float>(x + 0xc, step);
            W<u32>(x + 0xf4, asked_step);
        }
    }
    W<u32>(x + 0xd8, R<u8>(state));
    if (collects()) { // what ran below goes to the machine above
        const auto above = [&](u64 stack) {
            const s32 count = R<s32>(stack + 8);
            W<s32>(stack + 8, count - 1);
            return R<u64>(R<u64>(stack) + 8 + 16 * static_cast<s64>(count - 2));
        };
        MoveAll(above(lists + 0x288), bench.last, 0, 8);
        MoveAll(above(lists + 0x2a0), bench.taken, 8, 16);
        u64 events = 0;
        if (const u64 deeper = R<u64>(lists + 0x318); deeper != 0 && R<u32>(deeper + 8) != 0) {
            const u32 left = R<u32>(deeper + 8) - 1;
            W<u32>(deeper + 8, left);
            events = left != 0 ? R<u64>(R<u64>(deeper) + 8 + 16ull * (left - 1)) : 0;
        }
        MoveAll(events, bench.events, 8, 16);
    }
    --depth;
}

// ---- the hooks: a result with bit 63 is the game function's result, 0 leaves the call to the game

constexpr u64 Done = 1ull << 63;
inline bool Ours() {
    if (!Has(Part::Decide) || game_answers) {
        return false;
    }
    Ready();
    return true;
}
u64 PS4_SYSV_ABI MachineHook(u64 x, u64 machine, u64, u64, u64, u64, u64, u64) {
    if (!Ours()) {
        return 0;
    }
    if (depth >= benches.size()) {
        c_deep.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    Machine(x, machine);
    return Done;
}
u64 PS4_SYSV_ABI SelectHook(u64 x, u64 machine, u64 ring, u64 list, u64 room, u64, u64, u64) {
    if (!Ours() || (R<u8>(machine + 0x28) & 1) != 0) {
        return 0;
    }
    return Done | Choose(x, machine, Ring{ring}, reinterpret_cast<Candidate*>(list), static_cast<u32>(room));
}
u64 PS4_SYSV_ABI GroupHook(u64 x, u64 items, u64 count, u64 any, u64 turned, u64 scope, u64, u64) {
    return Ours() ? Done | Group(x, items, static_cast<u32>(count), static_cast<u32>(any), static_cast<u32>(turned), scope) : 0;
}
u64 PS4_SYSV_ABI StateHook(u64 z, u64 state, u64, u64, u64, u64, u64, u64) {
    if (!Ours()) {
        return 0;
    }
    State(z, state);
    return Done;
}
u64 PS4_SYSV_ABI GraphHook(u64 x, u64 node, u64, u64, u64, u64, u64, u64) {
    if (!Ours()) {
        return 0;
    }
    Graph(x, node, false);
    return Done;
}
u64 PS4_SYSV_ABI WholeGraphHook(u64 x, u64 node, u64, u64, u64, u64, u64, u64) {
    if (!Ours()) {
        return 0;
    }
    Graph(x, node, true);
    return Done;
}
} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    const auto at = [](auto* f) { return reinterpret_cast<u64>(f); };
    return n == "new_engine_decide_machine"       ? at(&MachineHook)
           : n == "new_engine_decide_select"      ? at(&SelectHook)
           : n == "new_engine_decide_group"       ? at(&GroupHook)
           : n == "new_engine_decide_state"       ? at(&StateHook)
           : n == "new_engine_decide_graph"       ? at(&GraphHook)
           : n == "new_engine_decide_whole_graph" ? at(&WholeGraphHook)
                                                  : 0;
}
void SetCheck(bool on) {
    check.store(on);
}
nlohmann::json Report() {
    return {{"machines", c_machines.load()}, {"graphs", c_graphs.load()}, {"states", c_states.load()}, {"choices", c_selects.load()}, {"places_searched", c_places_searched.load()},
            {"entrance_lists_made", c_lists_made.load()}, {"entrance_lists_wrong", c_lists_wrong.load()}, {"too_deep", c_deep.load()}, {"values_left_to_the_game", c_rare_values.load()}, {"texts_looked_up", c_texts_looked_up.load()},
            {"answers_checked", c_checked.load()}, {"answers_wrong", c_check_wrong.load()},
            {"choices_checked", c_choices_checked.load()}, {"choices_wrong", c_choices_wrong.load()}, {"values_checked", c_values_checked.load()}, {"values_wrong", c_values_wrong.load()}, {"check", check.load()}};
}

} // namespace Core::NewEngine::Decide

#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif
