// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/stage_rate_rules.h"

#include <algorithm>
#include <array>
#include <bit>

#include "arico/diag/switch_reader.h"

namespace Core::Program::RateRules {

namespace {

constexpr Rule Literal(u32 at, How how, float value, float rest = 0.0f) {
    return {at, how, Where::Literal, std::bit_cast<u32>(value), rest};
}
constexpr Rule LiteralShare(u32 at, float value) {
    return Literal(at, How::Share, value, 1.0f - value);
}

/// The four feather programs hold the same simulation at other places.
struct FeatherPlaces {
    u32 length_decay;    ///< the length scale's 0.8
    u32 length_share[2]; ///< its 0.1
    u32 key_share;       ///< the end of the blend between two key poses
    u32 still_far, still_near; ///< a feather counts as still below these squared movements
    u32 rest_share[2];   ///< how fast a still feather comes to rest
    u32 gravity;
    u32 damping, damping_register; ///< the instruction that completes the speed's damping
    u32 slow_share, fast_share;    ///< two pulls toward the rest pose
    u32 angle_limit;     ///< the first of three equal groups: an angle changes by at most 0.5 per frame, both ways
};

constexpr std::array<Rule, 24> Feather(const FeatherPlaces& p) {
    std::array<Rule, 24> rules{
        Literal(p.length_decay, How::Decay, 0.8f),
        LiteralShare(p.length_share[0], 0.1f),
        LiteralShare(p.length_share[1], 0.1f),
        Rule{p.key_share, How::Share, Where::Half, 0, 0.5f},
        Literal(p.still_far, How::Square, -0.0625f),
        Literal(p.still_near, How::Square, -0.0004f),
        LiteralShare(p.rest_share[0], 0.006f),
        LiteralShare(p.rest_share[1], 0.006f),
        Literal(p.gravity, How::PerStep, 30.0f),
        Rule{p.damping, How::Decay, Where::Result, p.damping_register},
        LiteralShare(p.slow_share, 0.05f),
        LiteralShare(p.fast_share, 0.3f),
    };
    for (u32 group = 0; group < 3; ++group) {
        const u32 at = p.angle_limit + group * 11;
        rules[12 + group * 4] = {at, How::Step, Where::Half};
        rules[13 + group * 4] = {at + 1, How::Step, Where::Half};
        rules[14 + group * 4] = {at + 4, How::Step, Where::MinusHalf};
        rules[15 + group * 4] = {at + 5, How::Step, Where::MinusHalf};
    }
    return rules;
}

constexpr auto Feather1 = Feather({.length_decay = 1970, .length_share = {1978, 1990}, .key_share = 2161, .still_far = 2405, .still_near = 2409,
                                   .rest_share = {2422, 2432}, .gravity = 2438, .damping = 2454, .damping_register = 60, .slow_share = 2526,
                                   .fast_share = 2729, .angle_limit = 3111});
constexpr auto Feather2 = Feather({.length_decay = 1998, .length_share = {2006, 2018}, .key_share = 2189, .still_far = 2433, .still_near = 2437,
                                   .rest_share = {2450, 2461}, .gravity = 2463, .damping = 2482, .damping_register = 76, .slow_share = 2517,
                                   .fast_share = 2757, .angle_limit = 3140});
constexpr auto Feather3 = Feather({.length_decay = 1984, .length_share = {1965, 2008}, .key_share = 2132, .still_far = 2202, .still_near = 2208,
                                   .rest_share = {2261, 2266}, .gravity = 2333, .damping = 2345, .damping_register = 1, .slow_share = 2245,
                                   .fast_share = 2588, .angle_limit = 2976});
constexpr auto Feather4 = Feather({.length_decay = 1939, .length_share = {1947, 1959}, .key_share = 2131, .still_far = 2375, .still_near = 2379,
                                   .rest_share = {2392, 2403}, .gravity = 2405, .damping = 2424, .damping_register = 76, .slow_share = 2459,
                                   .fast_share = 2700, .angle_limit = 3083});

constexpr Rule Grass1[] = {
    {1194, How::Share, Where::Half, 0, 0.5f}, // the end of the blend between two key poses
    // How far the grass remembers being bent: m = 0.6 m, and while the force F is stronger, m += 0.1 F - 0.1 m. Under a steady force one
    // frame leaves 0.6 * 0.9 = 0.54 of m, so F's part follows that share: the bend it settles at stays the game's.
    Literal(1205, How::Decay, 0.6f),
    Literal(1230, How::Share, 0.1f, 0.54f),
    LiteralShare(1251, 0.1f),
    Literal(1319, How::PerStep, 30.0f), // gravity, x y z
    Literal(1330, How::PerStep, 30.0f),
    Literal(1338, How::PerStep, 30.0f),
    {1321, How::Decay, Where::Result, 4}, // the speed's damping
    // the pull of the points toward their pose; the same register also blends the joints' limits in between, which start anew every frame
    {1434, How::Share, Where::VectorSource, 20},
    {1436, How::Share, Where::VectorSource, 20},
    {1438, How::Share, Where::VectorSource, 20},
    {1440, How::Share, Where::VectorSource, 20},
    {1465, How::Share, Where::VectorSource, 20},
    {1466, How::Share, Where::VectorSource, 20},
    {1942, How::Decay, Where::ScalarSource, 2}, // the swing's strength
    {1964, How::Step, Where::Result, 0},        // the swing's progress
};

constexpr Program Programs[] = {
    {0x3780af9e, Kind::Feather, 1, Feather1},
    {0x235f924e, Kind::Feather, 2, Feather2},
    {0x7d9e85a5, Kind::Feather, 3, Feather3},
    {0xee29a0b1, Kind::Feather, 4, Feather4},
    {0x1d99a308, Kind::Grass, 1, Grass1},
};

bool Holds(const Rule& rule, std::span<const u32> code) {
    if (u64{rule.at} + 1 >= code.size()) { // every rule's instruction has another word behind it, if only the program's end
        return false;
    }
    const u32 word = code[rule.at];
    const bool short_vector = word >> 31 == 0; // two sources, the result in bits 17 to 24
    const bool long_vector = word >> 26 == 0x34; // three sources in a second word, the result in the low bits
    switch (rule.where) {
    case Where::Literal: return code[rule.at + 1] == rule.is;
    case Where::Half: return short_vector && (word & 0x1ff) == 240;
    case Where::MinusHalf: return short_vector && (word & 0x1ff) == 241;
    case Where::ScalarSource: return short_vector && (word & 0x1ff) == rule.is;
    case Where::VectorSource: return short_vector && (word >> 9 & 0xff) == rule.is;
    case Where::Result: return (short_vector && (word >> 17 & 0xff) == rule.is) || (long_vector && (word & 0xff) == rule.is);
    }
    return false;
}

} // namespace

const Program* Find(u64 hash) {
    const auto it = std::ranges::find(Programs, static_cast<u32>(hash), &Program::hash);
    return it != std::end(Programs) ? &*it : nullptr;
}

bool SwitchedOn(Kind kind) {
    static const bool feather = Diag::On("TLG_FUR_RATE_STEP", true), grass = Diag::On("TLG_GRASS_RATE_STEP", true);
    return kind == Kind::Grass ? grass : feather;
}

const Rule* FirstWrong(std::span<const Rule> rules, std::span<const u32> code) {
    const auto it = std::ranges::find_if_not(rules, [&](const Rule& rule) { return Holds(rule, code); });
    return it != rules.end() ? &*it : nullptr;
}

std::span<const Rule> RulesFor(u64 hash, u64 salt, std::span<const u32> code) {
    if (salt >> 32 != RulesVersion) {
        return {};
    }
    const Program* program = Find(hash);
    return program != nullptr && FirstWrong(program->rules, code) == nullptr ? program->rules : std::span<const Rule>{};
}

} // namespace Core::Program::RateRules
