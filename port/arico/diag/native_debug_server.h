// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <map>
#include <string>
#include <nlohmann/json.hpp>
#include "base/types.h"

// A small read-only inspection server for development (setting debug_server_port, 0 = off).
//
// Listens on 127.0.0.1 only and answers GET requests with JSON, so tools (for example the MCP
// wrapper in the spike folder) can read live counters, guest memory and logs from the running
// emulator without restarting it. It never changes emulator state.
//
//   /              list of endpoints
//   /status        uptime, presented frames, fps
//   /threads       CPU use of the busiest threads since the previous call
//   /memory        ?addr=0x..&size=N (max 64 KB) guest memory as hex
//   /log           ?lines=N&filter=text&file=shad_log.txt tail of a log file
//   /faults        CPU write faults on tracked pages by 4 MB region since the previous call
//   /frames        ?n=600 the last n frame intervals with their time stamps
//   /periodic      last runs of periodic jobs (time and cost)
//   /policy        current readback policy switches (video_core/readback_policy.h)
//   /set           ?name=value changes one of them (development only)
//   /stats         figures published by the subsystems (Publish), latest values
//   other endpoints are registered by the subsystems (see Register)
namespace Core::DebugServer {

using Params = std::map<std::string, std::string>;
using Handler = std::function<nlohmann::json(const Params&)>;

/// Starts what every run gets, with or without the server (it opens no port): the crash files go to the user log folder, and a thread writes the counters every 20 s to
/// user/log/last_counters.json and stats_history.jsonl, and at once to rare_<kind>_counters.json (TLG_COUNTER_SNAPSHOT=0: no thread). A second call does nothing.
void StartFiles();

/// Starts the server on `port` (127.0.0.1). Does nothing if it already runs or the port is 0. StartFiles comes first: it registers the built-in endpoints.
void Start(u16 port);

/// Adds or replaces an endpoint. Can be called before the server starts.
void Register(const std::string& path, const std::string& description, Handler handler);

/// Stores the latest value of a named group of figures; /stats returns all groups. Any thread.
void Publish(const std::string& group, nlohmann::json value);
/// Everything published so far, as /stats answers it
nlohmann::json Published();
/// As Publish, but made only when /stats is asked for (by the thread that answers).
void Provide(const std::string& group, std::function<nlohmann::json()> make);

/// The report the 20 s snapshot file holds (rare events, /status, /zpassgen, /native, /stats, /invariants), built now. Any thread.
nlohmann::json CountersSnapshot();
/// The snapshot the 20 s thread took last (false before the first): what the glitch marker's counter delta is measured against. `age_s` is how old it is.
bool LastPeriodicSnapshot(nlohmann::json& out, double& age_s);

/// Milliseconds since the server's clock started (the time base of /frames and /periodic).
double UptimeMs();

/// Frames presented so far.
u64 PresentCount();

/// Called once per presented frame.
void NotePresent();

} // namespace Core::DebugServer

/// Rare events: situations the game was never seen to reach in the test scenes (the wet simulation's CPU readback, the instancing loop 1, the indexed data path's shared memory,
/// atomic image and mip level image resources). When one comes up it is recorded: the first five of each kind are appended to user/log/rare_events.txt with their details, an error
/// line goes to the log, and the counters are saved at once to user/log/rare_<kind>_counters.json (the first time). Any thread, cheap when nothing happens.
namespace Core::RareEvents {
/// `expected`: the path is known to run in ordinary play, so the log line is an info line instead of an error.
void Note(const std::string& kind, const std::string& detail, bool expected = false);
/// Open items: noted as the rare event
/// "open_item_<id>", so a hit lands in user/log/rare_events.txt like every rare event (each line has the time and the mission scene the game was in).
void OpenItem(const std::string& id, const std::string& detail);
}
