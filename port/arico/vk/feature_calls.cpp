// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/feature_calls.h"

#include <nlohmann/json.hpp>

#include "arico/vk/plug_in_list.h"

namespace Core::Vk {

namespace {
PlugInList<StartCall> starts;
PlugInList<ReportPart> reports;
SubmitIdSource submit_id = nullptr;
}

bool Register(StartCall& call) { return starts.Add(call); }
void Unregister(StartCall& call) { starts.Remove(call); }
void CallStarts(const Context& context) {
    for (const StartCall* call : starts) {
        call->start(context);
    }
}

bool Register(ReportPart& part) { return reports.Add(part); }
void Unregister(ReportPart& part) { reports.Remove(part); }
void AddReportParts(nlohmann::json& report) {
    for (const ReportPart* part : reports) {
        report[part->name] = part->make();
    }
}

void SetSubmitIdSource(SubmitIdSource source) { submit_id = source; }
u64 SubmitId() { return submit_id != nullptr ? submit_id() : 0; }

} // namespace Core::Vk
