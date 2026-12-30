// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "base/folders.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_counter_ring.h"
#include "arico/diag/native_marker.h"

namespace Core::CounterRing {
namespace {
std::mutex mutex;
FILE* csv = nullptr;
FILE* marks = nullptr;
u64 rows = 0;

std::filesystem::path Dir() {
    return Base::PathOf(Base::Folder::Log);
}
} // namespace

bool Enabled() {
    static const bool on = Core::Diag::On("TLG_COUNTER_RING", false);
    return on;
}

void NotePresent(u64 tick) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (csv == nullptr) {
        csv = std::fopen((Dir() / "counter_ring.csv").string().c_str(), "wb");
        marks = std::fopen((Dir() / "counter_ring_marks.txt").string().c_str(), "wb");
        if (csv == nullptr) {
            return;
        }
        std::string header = "row,tick,draw_rows\n"; // (the content store's late-read columns went with the store)
        std::fwrite(header.data(), 1, header.size(), csv);
    }
    std::string line = std::to_string(rows) + "," + std::to_string(tick) + "," + std::to_string(Marker::RowsWritten());
    line += "\n";
    std::fwrite(line.data(), 1, line.size(), csv);
    if (++rows % 60 == 0) {
        std::fflush(csv);
        if (marks != nullptr) {
            std::fflush(marks);
        }
    }
}

void Mark(const char* kind, u64 tick) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (marks != nullptr) {
        std::fprintf(marks, "%s,%llu\n", kind, static_cast<unsigned long long>(tick));
        std::fflush(marks);
    }
}

} // namespace Core::CounterRing
