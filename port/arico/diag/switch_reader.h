// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "platform/switch_text.h"

/// The one way to read a TLG_* environment switch. Except with Current, each name is read from the environment once, at its first use, and keeps that value for
/// the whole run. Safe from any thread and before main() (nothing here needs a constructor to have run).
namespace Core::Diag {

namespace Detail {
inline constexpr std::string_view SwitchNames[] = {
#define TLG_SWITCH(name) "TLG_" #name,
#include "arico/diag/switch_names.inc"
#undef TLG_SWITCH
};
inline constexpr std::size_t SwitchCount = sizeof(SwitchNames) / sizeof(SwitchNames[0]);

constexpr std::size_t Find(std::string_view name) {
    std::size_t i = 0;
    while (i < SwitchCount && SwitchNames[i] != name) {
        ++i;
    }
    return i;
}
void ThisSwitchIsNotInSwitchNamesInc(); ///< never defined: the compiler error names it
} // namespace Detail

[[nodiscard]] constexpr bool IsRegistered(std::string_view name) {
    return Detail::Find(name) < Detail::SwitchCount;
}

/// A switch name, checked while compiling: a name missing from switch_names.inc is an error.
class Name {
public:
    consteval Name(const char* name) : index{Detail::Find(name)} {
        if (index == Detail::SwitchCount) {
            Detail::ThisSwitchIsNotInSwitchNamesInc();
        }
    }
    /// As it is written in the environment, with TLG_
    [[nodiscard]] constexpr std::string_view Spelling() const {
        return Detail::SwitchNames[index];
    }
    std::size_t index;
};

/// The text at this moment, or nullptr: nothing is kept. For the settings, which are read again when tlg.ini is, and for a name the program
/// itself writes while it runs (TLG_GPU_USER_DIR). Everything else uses the readers below.
[[nodiscard]] inline const char* Current(Name name) noexcept {
    return switch_text(static_cast<int>(name.index));
}

/// What turns a yes/no switch off. An unset or empty switch is always the default, except with `Missing`.
enum class Off {
    Zero,     ///< the text starts with '0'; anything else is on (the usual rule)
    ZeroText, ///< the text is exactly "0"; "01" is on
    NotOne,   ///< the text does not start with '1'; "yes" is off
    NoNumber, ///< the text is not a number, or is 0 (decimal, 0x or octal)
    Missing,  ///< the switch does not exist; set to anything, also "0" or nothing, is on. The default is not used.
};

/// The text as set, or nullptr when the switch does not exist. The text stays valid for the whole run.
[[nodiscard]] const char* Raw(Name name) noexcept;
[[nodiscard]] inline bool IsSet(Name name) noexcept {
    return Raw(name) != nullptr;
}

[[nodiscard]] bool On(Name name, bool by_default, Off off = Off::Zero) noexcept;
/// These five give the default when the switch is unset or empty. A text that is not a number is 0.
[[nodiscard]] int Int(Name name, int by_default) noexcept;
[[nodiscard]] std::uint64_t U64(Name name, std::uint64_t by_default) noexcept;
[[nodiscard]] std::uint64_t Hex(Name name, std::uint64_t by_default) noexcept; ///< base 16, with or without 0x
[[nodiscard]] double Float(Name name, double by_default) noexcept;
[[nodiscard]] std::string_view Text(Name name, std::string_view by_default) noexcept;
/// 0 off, 1 shadow, 2 real, by the first character; the default when unset or empty, 0 for any other text.
[[nodiscard]] unsigned Mode(Name name, unsigned by_default) noexcept;

/// One switch in the shader store's folder id; `value` is nullptr when the switch does not exist. Any change to this text gives every
/// player a new shader build: tests/test_switch_reader.cpp pins it.
[[nodiscard]] std::string StoreIdText(std::string_view name, const char* value);

} // namespace Core::Diag
