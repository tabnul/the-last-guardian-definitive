// SPDX-License-Identifier: GPL-2.0-or-later
// The start calls, the report parts and the id of sent work: the order, and what happens with nothing registered.
#include <cassert>
#include <cstdio>
#include <string>

#include <nlohmann/json.hpp>

#include "arico/vk/feature_calls.h"

namespace Core::Vk {
class Context {};
}
using namespace Core::Vk;

namespace {
std::string calls;

void Starts() {
    const Context context;
    CallStarts(context);
    assert(calls.empty());
    StartCall last{"a", 7, [](const Context&) { calls += "last "; }}, first{"z", 1, [](const Context&) { calls += "first "; }}, again{"a", 0, nullptr};
    assert(Register(last) && Register(first) && !Register(again));
    CallStarts(context);
    assert(calls == "first last ");
    Unregister(first), Unregister(last);
    CallStarts(context);
    assert(calls == "first last ");
}

void Reports() {
    nlohmann::json report = nlohmann::json::object();
    report["own"] = 1;
    AddReportParts(report);
    assert(report.size() == 1);
    ReportPart part{"part", 0, [] { return nlohmann::json(nlohmann::json::object({{"count", 3}})); }};
    assert(Register(part) && !Register(part));
    AddReportParts(report);
    assert(report.size() == 2 && report["own"] == 1 && report["part"]["count"] == 3);
    Unregister(part);
}

void Ids() {
    assert(SubmitId() == 0);
    SetSubmitIdSource([]() -> u64 { return 42; });
    assert(SubmitId() == 42);
    SetSubmitIdSource(nullptr);
    assert(SubmitId() == 0);
}
} // namespace

int main() {
    Starts();
    Reports();
    Ids();
    std::puts("feature-calls-test: ok");
}
