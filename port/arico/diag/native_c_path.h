// SPDX-License-Identifier: GPL-2.0-or-later
// Paths that are our code but never ran in
// the test scenes. Each one is marked with TLG_C_PATH: its first five runs are noted as the rare event "c_<id>" (user/log/rare_events.txt
// with the time and the mission scene, an error line in the log, the counters saved at once to user/log/rare_c_<id>_counters.json, and the
// count in the 20 s snapshot user/log/last_counters.json under "rare_events"). After that only a relaxed load per run.
#pragma once

#include <atomic>
#include <string>
#include <fmt/format.h>

#include "arico/diag/native_debug_server.h"

/// Any rare event `kind` (first five runs written, as above, then counted only by this site).
#define TLG_RARE(kind, ...)                                                                                                                      do {                                                                                                                                             static std::atomic<unsigned> tlg_rare_runs_{0};                                                                                              if (tlg_rare_runs_.load(std::memory_order_relaxed) < 5 && tlg_rare_runs_.fetch_add(1, std::memory_order_relaxed) < 5) {                        ::Core::RareEvents::Note((kind), fmt::format(__VA_ARGS__));                                                                             }                                                                                                                                        } while (0)

#define TLG_C_PATH_NOTE(expected, id, ...)                                                                                                   \
    do {                                                                                                                                     \
        static std::atomic<unsigned> tlg_c_path_runs_{0};                                                                                    \
        if (tlg_c_path_runs_.load(std::memory_order_relaxed) < 5 && tlg_c_path_runs_.fetch_add(1, std::memory_order_relaxed) < 5) {          \
            ::Core::RareEvents::Note(std::string{"c_"} + (id), fmt::format(__VA_ARGS__), expected);                                          \
        }                                                                                                                                    \
    } while (0)

#define TLG_C_PATH(id, ...) TLG_C_PATH_NOTE(false, id, __VA_ARGS__)

/// The same marker for a path that the scene sweep showed to be ordinary game work (218 scenes, 2026-12-29): still written to rare_events.txt
/// and counted, but the log line is an info line (not shown at the default log level) instead of an error.
#define TLG_C_PATH_EXPECTED(id, ...) TLG_C_PATH_NOTE(true, id, __VA_ARGS__)
