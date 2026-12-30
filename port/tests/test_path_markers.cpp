// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/diag/native_c_path.h"

#include <cassert>
#include <cstdio>
#include <vector>

namespace {
struct Line {
    std::string kind, detail;
    bool expected;
};
std::vector<Line> lines;
} // namespace

namespace Core::RareEvents {
void Note(const std::string& kind, const std::string& detail, bool expected) {
    lines.push_back({kind, detail, expected});
}
} // namespace Core::RareEvents

int main() {
    for (int i = 0; i < 8; ++i) {
        TLG_C_PATH("never_seen", "run {}", i);
        TLG_C_PATH_EXPECTED("ordinary", "ordinary work");
    }
    assert(lines.size() == 10); // the first five runs of each, then nothing
    for (size_t i = 0; i < lines.size(); i += 2) {
        assert(lines[i].kind == "c_never_seen" && lines[i].detail == "run " + std::to_string(i / 2) && !lines[i].expected);
        assert(lines[i + 1].kind == "c_ordinary" && lines[i + 1].detail == "ordinary work" && lines[i + 1].expected);
    }
    lines.clear();
    TLG_RARE("fault", "a real fault");
    assert(lines.size() == 1 && lines[0].kind == "fault" && !lines[0].expected); // stays an error line
    std::puts("path markers: ok");
}
