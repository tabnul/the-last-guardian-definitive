// SPDX-License-Identifier: GPL-2.0-or-later
// Corrections for frame rates above 30: the game's feather programs (four) and its grass program move the simulation by one step per frame,
// with numbers that are only right at 30 frames a second. The translator replaces each of these numbers by one worked out from f, this
// frame's share of a 30 FPS frame (1 at 30 FPS and below, 0.5 at 60), which the dispatch hands in (PushData::RateFactorIndex). At f = 1
// the program takes the game's own number. This works around the game's programs; it does not change how they simulate.
//
// A corrected translation is another translation of the same program: it is kept in the shader store under a tagged salt (TaggedSalt), so a
// switch turned off, or a store filled by a build without the corrections, never gives the other one. RulesVersion goes up when a rule changes.

#pragma once

#include <span>

#include "base/types.h"

namespace Core::Program::RateRules {

/// What becomes of the number v
enum class How : u8 {
    Step,    ///< v per frame: v * f
    PerStep, ///< v divided by the step: v / f
    Square,  ///< a limit on a squared movement: v * f * f
    Decay,   ///< what is left after a frame: v ^ f
    Share,   ///< the part taken over in a frame, `rest` of it stays: v * (1 - rest ^ f) / (1 - rest); mostly rest = 1 - v
};
/// Where the instruction holds it
enum class Where : u8 {
    Literal,      ///< the word behind the instruction's first one, which must be `is`
    Half,         ///< the built-in 0.5
    MinusHalf,    ///< the built-in -0.5
    ScalarSource, ///< scalar register `is` as first source
    VectorSource, ///< vector register `is` as second source
    Result,       ///< vector register `is`, after the instruction wrote it
};

struct Rule {
    u32 at{}; ///< the instruction's first word, counted in words from the program's start
    How how{};
    Where where{};
    u32 is{};     ///< the literal's bits or the register's number
    float rest{}; ///< Share of a known number
};

enum class Kind : u8 { Feather, Grass };

struct Program {
    u32 hash{}; ///< the low half of the program's hash
    Kind kind{};
    u32 number{}; ///< in log lines: feather program 1 to 4, grass program 1
    std::span<const Rule> rules;
};

/// Null for every program but these five
[[nodiscard]] const Program* Find(u64 hash);
/// TLG_FUR_RATE_STEP or TLG_GRASS_RATE_STEP (both on unless set to 0)
[[nodiscard]] bool SwitchedOn(Kind kind);
/// The first place that does not hold what its rule expects; null: all are right. One wrong place and the program is left alone as a whole.
[[nodiscard]] const Rule* FirstWrong(std::span<const Rule> rules, std::span<const u32> code);

constexpr u64 RulesVersion = 1;
/// The store's salt of the corrected translation; a compute program's own salt is its group width, far below these bits
[[nodiscard]] constexpr u64 TaggedSalt(u64 salt) {
    return salt | RulesVersion << 32;
}
/// The rules a translation kept under `salt` applies (none: the game's own program)
[[nodiscard]] std::span<const Rule> RulesFor(u64 hash, u64 salt, std::span<const u32> code);

} // namespace Core::Program::RateRules
