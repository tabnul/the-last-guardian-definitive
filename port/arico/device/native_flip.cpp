// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/native_flip.h"

#include <map>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "arico/device/driver_rules.h"
#include "arico/diag/native_debug_server.h"

namespace Core::NativeFlip {

namespace {
std::mutex g_variant_mutex;
std::map<u32, u64> g_variants;
} // namespace

void NoteVariant(u32 kind) {
    {
        std::scoped_lock lock{g_variant_mutex};
        ++g_variants[kind];
    }
    if (kind != DriverRules::FlipPlain) {
        // the game was only seen to use the plain prepareFlip; a flip with a label or an interrupt is a rare event
        Core::RareEvents::Note("flip_variant_" + std::to_string(kind), "a flip note that is not the plain one");
    }
}

nlohmann::json Report() {
    nlohmann::json j;
    {
        std::scoped_lock lock{g_variant_mutex};
        auto& v = j["prepare_flip_variants"] = nlohmann::json::object();
        for (const auto& [type, n] : g_variants) {
            v[type == DriverRules::FlipPlain ? "plain" : type == DriverRules::FlipLabel ? "label" : type == DriverRules::FlipInterrupt ? "interrupt" : type == DriverRules::FlipInterruptLabel ? "interrupt_and_label" : "other_" + std::to_string(type)] = n;
        }
    }
    return j;
}

} // namespace Core::NativeFlip
