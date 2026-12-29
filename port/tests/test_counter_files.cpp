// SPDX-License-Identifier: GPL-2.0-or-later
// The counter files and the crash files in user/log are written in every run, without the debug server: StartFiles alone, Start is never called here.
// Takes a little over 20 s, the time between two snapshots.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include "arico/diag/native_debug_server.h"
#include "arico/diag/native_flight.h"

namespace {

namespace fs = std::filesystem;

int failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void SetSwitch(const char* name, const std::string& value) { // an empty value unsets it
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    value.empty() ? unsetenv(name) : setenv(name, value.c_str(), 1);
#endif
}

nlohmann::json ReadJson(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return nlohmann::json::parse(file, nullptr, false);
}

bool WaitFor(const fs::path& path, int seconds) {
    for (int i = 0; i < seconds * 10 && !fs::exists(path); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return fs::exists(path);
}

int LinesOf(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    int lines = 0;
    for (std::string line; std::getline(file, line);) {
        lines += nlohmann::json::parse(line, nullptr, false).contains("uptime_s") ? 1 : 0;
    }
    return lines;
}

bool HasCrashFile(const fs::path& folder) {
    for (const auto& entry : fs::directory_iterator{folder}) {
        const auto name = entry.path().filename().string();
        if (name.starts_with("crash_") && name.ends_with(".txt") && fs::file_size(entry.path()) != 0) {
            return true;
        }
    }
    return false;
}

} // namespace

int main() {
    const fs::path user = fs::current_path() / "counter-files-test";
    const fs::path log = user / "log";
    fs::remove_all(user);
    fs::create_directories(log);
    SetSwitch("TLG_GPU_USER_DIR", user.string());
    SetSwitch("TLG_DEBUG_SERVER_PORT", "");
    SetSwitch("TLG_COUNTER_SNAPSHOT", "");

    Core::DebugServer::StartFiles();
    Core::DebugServer::StartFiles(); // still one writer: one history line per snapshot

    Core::Flight::DumpCrash("made up by the test");
    Check(HasCrashFile(log), "the crash file is in the user log folder");

    Core::DebugServer::NotePresent(); // a rare event is saved at once only after the first frame
    Core::RareEvents::Note("test", "made up by the test", true);
    Check(WaitFor(log / "rare_test_counters.json", 10), "the counters are saved at once when a rare event comes up");
    Check(!fs::exists(log / "last_counters.json"), "the regular snapshot is not due yet");

    Check(WaitFor(log / "stats_history.jsonl", 60), "the history line is written");
    std::this_thread::sleep_for(std::chrono::seconds(1)); // a second writer would have added its line by now
    Check(LinesOf(log / "stats_history.jsonl") == 1, "one history line for one snapshot");
    const nlohmann::json counters = ReadJson(log / "last_counters.json");
    for (const char* part : {"rare_events", "written_unix_s", "/status", "/zpassgen", "/native", "/stats", "/invariants"}) {
        Check(counters.contains(part), part);
    }
    Check(counters.contains("rare_events") && counters["rare_events"].value("test", 0) == 1, "the rare event is counted in the snapshot");

    std::printf("counter files without the debug server: %d wrong\n", failures);
    std::fflush(stdout);
    std::_Exit(failures == 0 ? 0 : 1); // as the game ends: the writer thread is still running
}
