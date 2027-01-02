// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/diag/ring_age.h"

#include <string>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/native_debug_server.h"
#include "arico/diag/switch_reader.h"
#include "base/log.h"

namespace Core::RingAge {

namespace {

Ledger* ledger{}; // made once, never given back: any thread may hold it
u64 ring_start{}, ring_bytes{}, all_bytes{};
u32 published{};
thread_local ReaderName reader{};

std::string Text(const ReaderName& who) {
    if (who == ReaderName{}) {
        return "not named";
    }
    return who.draw ? fmt::format("vs {:08x} ps {:08x}", who.first, who.second) : fmt::format("cs {:08x}", who.first);
}

void Publish() {
    nlohmann::json old = nlohmann::json::object(), lost = nlohmann::json::object();
    for (const auto& [who, entry] : ledger->OldReads()) {
        old[Text(who)] = {{"times", entry.times}, {"oldest_in_pictures", entry.oldest}, {"bytes", entry.bytes}, {"offset", entry.offset}};
    }
    for (const auto& [who, entry] : ledger->LostBlocks()) {
        lost[Text(who)] = {{"times", entry.times}, {"age_in_pictures", entry.age}, {"pictures_since_read", entry.since_read}, {"offset", entry.offset}};
    }
    DebugServer::Publish("ring_age", {{"pictures", ledger->Pictures()}, {"reads", ledger->Reads()}, {"ring_bytes", ring_bytes}, {"old", std::move(old)}, {"lost", std::move(lost)}});
}

} // namespace

void Start(u64 start, u64 bytes, u64 behind) {
    if (!Diag::On("TLG_RING_AGE", false, Diag::Off::NotOne) || ledger != nullptr) {
        return;
    }
    ledger = new Ledger{bytes + behind, bytes};
    ring_start = start, ring_bytes = bytes, all_bytes = bytes + behind;
    on.store(true, std::memory_order_release);
    LOG_INFO(Render_Vulkan, "ring age: on, {} bytes at {:#x}", bytes, start);
}

void GivenOut(u64 address, u64 bytes, u32 frame_index) {
    if (address < ring_start || address - ring_start >= ring_bytes) {
        return;
    }
    ledger->GivenOut(address - ring_start, bytes, frame_index);
    if (const u32 now = ledger->Pictures(); now - published >= 64) {
        published = now;
        Publish();
    }
}

void PlaceGivenOut(u64 address, u64 bytes) {
    if (address - ring_start < all_bytes) {
        ledger->GivenOut(address - ring_start, bytes);
    }
}

void Read(u64 address, u64 bytes) {
    if (address - ring_start < all_bytes && ledger->Read(address - ring_start, bytes, reader)) {
        LOG_WARNING(Render_Vulkan, "ring age: {} reads {} bytes at {:#x} that were given out {} or more pictures ago", Text(reader), bytes, address - ring_start, Ledger::Protected);
    }
}

void Reader::Set(const ReaderName& who) { reader = who; }

} // namespace Core::RingAge
