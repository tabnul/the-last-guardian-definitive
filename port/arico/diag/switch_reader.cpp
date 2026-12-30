// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/diag/switch_reader.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace Core::Diag {
namespace {

constexpr char NotSet[] = ""; ///< its address means "looked up, does not exist"
/// nullptr: not looked up yet. Filled at compile time, so a read before main() finds it ready.
constinit std::atomic<const char*> values[Detail::SwitchCount]{};

const char* LookUp(std::size_t index) noexcept {
    const char* env = switch_text(static_cast<int>(index));
    char* copy = nullptr;
    const char* found = NotSet;
    if (env != nullptr) {
        const std::size_t size = std::strlen(env) + 1;
        copy = static_cast<char*>(std::malloc(size)); // kept for the whole run
        if (copy == nullptr) {
            std::abort();
        }
        std::memcpy(copy, env, size);
        found = copy;
    }
    const char* first = nullptr;
    if (!values[index].compare_exchange_strong(first, found, std::memory_order_acq_rel, std::memory_order_acquire)) {
        std::free(copy); // another thread was first: everyone uses its value
        return first;
    }
    return found;
}

/// The text, or nullptr when the switch is unset or empty
const char* Filled(Name name) noexcept {
    const char* value = Raw(name);
    return value != nullptr && value[0] != '\0' ? value : nullptr;
}

} // namespace

const char* Raw(Name name) noexcept {
    const char* value = values[name.index].load(std::memory_order_acquire);
    if (value == nullptr) {
        value = LookUp(name.index);
    }
    return value == NotSet ? nullptr : value;
}

bool On(Name name, bool by_default, Off off) noexcept {
    if (off == Off::Missing) {
        return IsSet(name);
    }
    const char* value = Filled(name);
    if (value == nullptr) {
        return by_default;
    }
    switch (off) {
    case Off::ZeroText:
        return std::strcmp(value, "0") != 0;
    case Off::NotOne:
        return value[0] == '1';
    case Off::NoNumber:
        return std::strtoul(value, nullptr, 0) != 0;
    case Off::Zero:
    case Off::Missing:
        break;
    }
    return value[0] != '0';
}

int Int(Name name, int by_default) noexcept {
    const char* value = Filled(name);
    return value != nullptr ? std::atoi(value) : by_default;
}

std::uint64_t U64(Name name, std::uint64_t by_default) noexcept {
    const char* value = Filled(name);
    return value != nullptr ? std::strtoull(value, nullptr, 10) : by_default;
}

std::uint64_t Hex(Name name, std::uint64_t by_default) noexcept {
    const char* value = Filled(name);
    return value != nullptr ? std::strtoull(value, nullptr, 16) : by_default;
}

double Float(Name name, double by_default) noexcept {
    const char* value = Filled(name);
    return value != nullptr ? std::atof(value) : by_default;
}

std::string_view Text(Name name, std::string_view by_default) noexcept {
    const char* value = Filled(name);
    return value != nullptr ? std::string_view{value} : by_default;
}

unsigned Mode(Name name, unsigned by_default) noexcept {
    const char* value = Filled(name);
    if (value == nullptr) {
        return by_default;
    }
    return value[0] == '1' ? 1u : value[0] == '2' ? 2u : 0u;
}

std::string StoreIdText(std::string_view name, const char* value) {
    std::string out{";"};
    out += name;
    out += '=';
    out += value != nullptr ? value : "<unset>";
    return out;
}

} // namespace Core::Diag
