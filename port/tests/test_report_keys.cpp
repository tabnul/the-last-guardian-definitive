// SPDX-License-Identifier: GPL-2.0-or-later
// The picture gate reads the counters of draws, uploads and pictures that failed from the game's debug report (/stats). A counter that is no longer
// in the report makes every take of the gate unjudged, so this looks up every name the gate's own table holds in the report the game makes.
#include <cstdio>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>
#include "arico/device/draw_entries.h"
#include "arico/diag/native_debug_server.h"
#include "arico/output/aa_hooks.h"
#include "arico/vk/feature_calls.h"

namespace {

int failures = 0;
void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

struct Wanted {
    std::string name;
    std::vector<std::string> path;
};

/// The rows of COUNTERS in sweep.py: "name": ("key", "key", ...)
std::vector<Wanted> TableOf(const std::string& source) {
    const size_t begin = source.find("\nCOUNTERS = {"), end = source.find("\n}", begin);
    if (begin == std::string::npos || end == std::string::npos) {
        return {};
    }
    const std::string table = source.substr(begin, end - begin);
    std::vector<Wanted> out;
    const std::regex row{R"re("(\w+)":\s*\(([^)]*)\))re"}, key{R"re("([^"]+)")re"};
    for (std::sregex_iterator it{table.begin(), table.end(), row}, last; it != last; ++it) {
        Wanted wanted{(*it)[1].str(), {}};
        const std::string keys = (*it)[2].str();
        for (std::sregex_iterator k{keys.begin(), keys.end(), key}; k != last; ++k) {
            wanted.path.push_back((*k)[1].str());
        }
        out.push_back(std::move(wanted));
    }
    return out;
}

bool IsFigure(const nlohmann::json& value) {
    if (value.is_object()) { // a table of reasons: the gate adds them up
        for (const auto& [name, n] : value.items()) {
            if (!n.is_number()) {
                return false;
            }
        }
        return !value.empty();
    }
    return value.is_number();
}

/// The gate's own rule: a last key that ends in * stands for every key that begins with it
bool Resolves(const nlohmann::json& report, const std::vector<std::string>& path) {
    const nlohmann::json* node = &report;
    for (size_t i = 0; i + 1 < path.size(); ++i) {
        if (!node->is_object() || !node->contains(path[i])) {
            return false;
        }
        node = &node->at(path[i]);
    }
    if (path.empty() || !node->is_object()) {
        return false;
    }
    const std::string& last = path.back();
    if (!last.ends_with('*')) {
        return node->contains(last) && IsFigure(node->at(last));
    }
    bool found = false;
    for (const auto& [name, value] : node->items()) {
        if (name.starts_with(last.substr(0, last.size() - 1))) {
            found = true;
            if (!IsFigure(value)) {
                return false;
            }
        }
    }
    return found;
}

} // namespace

int main() {
    std::ifstream file{TLG_SWEEP_TOOL, std::ios::binary};
    std::string source{std::istreambuf_iterator<char>{file}, {}};
    std::erase(source, '\r');
    const std::vector<Wanted> table = TableOf(source);
    Check(table.size() >= 8, "the gate's table of counters was read from " TLG_SWEEP_TOOL);

    for (Core::Vk::ReportPart* part : Core::Output::ReportParts()) { // as the game does at its start (RegisterRenderFeatures)
        Check(Core::Vk::Register(*part), "a part of the report is registered");
    }
    Core::NativeDraw::Vkb::PublishNow();
    const nlohmann::json report = Core::DebugServer::Published();
    for (const Wanted& wanted : table) {
        std::string path;
        for (const std::string& key : wanted.path) {
            path += (path.empty() ? "" : ".") + key;
        }
        Check(Resolves(report, wanted.path), wanted.name + " is not in the report under " + path);
    }
    Check(!Resolves(report, {"vkb", "graphics", "no such counter"}), "a counter that is not there is noticed");
    std::printf("%zu counters of the picture gate looked up, %d wrong\n", table.size(), failures);
    return failures == 0 ? 0 : 1;
}
