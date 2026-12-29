// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// How long each job ran, for the timeline.

#include <cstring>
#include <string>
#include "arico/binding/game_addresses.h"
#include "arico/diag/switch_reader.h"
#include "arico/binding/job.h"
#include "arico/binding/native_hooks.h"
#include "arico/diag/native_timeline.h"
#include "arico/binding/game_image.h"
#include "arico/diag/job_spans.h"

namespace Core::NativeDraw {

namespace {

// The frame allocator (AllocFrameGarlic(allocator, size, align)) hands out memory from one ring: base at
// allocator + 0x18, size in the low half of the first qword. With native_draw_mode 3 and readbacks off the ring is taken out of page tracking.

// Frame profiler, job level: the engine runs every job through one function, RunJob(pool, job) (RunJob). While a
// capture runs, a call hook on it replaces the return address with the exit stub and times the call; the job's own function (the first entry of the table at job+0x30)
// and its setup function (job+8) are recorded as the job's identity. Jobs shorter than TLG_JOB_MIN_US (default 8) are not written.
constexpr u32 JobSpanId = 1000;
struct JobShadow {
    u64 ret;
    u64 start;
    u64 exec;
    u64 setup;
};
thread_local JobShadow job_shadow[512];
thread_local u32 job_depth = 0;

u64 PS4_SYSV_ABI JobSpanExit() {
    const u64 end = FrameTimeline::Now();
    const JobShadow e = job_shadow[--job_depth];
    static const u64 min_ns = Core::Diag::U64("TLG_JOB_MIN_US", 8) * 1000;
    if (end - e.start >= min_ns) {
        const u64 base = ImageBase();
        const auto in_game = [base](u64 place) { return place >= base ? Binding::GameAddressOf(place) : place; };
        FrameTimeline::Record(FrameTimeline::GuestSpanInfo, in_game(e.exec), end, in_game(e.setup));
        FrameTimeline::Record(FrameTimeline::GuestSpan, (end - e.start) | (u64{JobSpanId} << 48), end, e.start);
    }
    return e.ret;
}

u64 PS4_SYSV_ABI JobSpanEnter(u64 pool, u64 job, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    if (!FrameTimeline::capture_active.load(std::memory_order_relaxed) || job_depth >= 512) {
        return 0;
    }
    static const u64 exit_stub = [] {
        FrameTimeline::RegisterSpan(JobSpanId, "Job:Run");
        return GuestHooks::ExitStub(reinterpret_cast<u64>(&JobSpanExit));
    }();
    if (exit_stub == 0) {
        return 0;
    }
    JobShadow& e = job_shadow[job_depth++];
    e.ret = ret;
    e.exec = 0;
    e.setup = 0;
    if (job != 0) {
        e.setup = *reinterpret_cast<const u64*>(job + offsetof(Binding::JobRecord, callback));
        if (const u64 table = *reinterpret_cast<const u64*>(job + offsetof(Binding::JobRecord, payload_functions)); table != 0) {
            e.exec = *reinterpret_cast<const u64*>(table);
        }
    }
    e.start = FrameTimeline::Now();
    *reinterpret_cast<u64*>(caller_rsp - Core::GuestHooks::ReturnPlaceBelow) = exit_stub; // the function returns into the exit stub
    return 0;
}

} // namespace

u64 FindSpanHandler(const std::string& name) {
    if (name == "span_job") {
        return reinterpret_cast<u64>(&JobSpanEnter);
    }
    return 0;
}

} // namespace Core::NativeDraw
