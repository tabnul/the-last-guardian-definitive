// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_draw_batch.h"

#include <atomic>
#include <memory>
#include <vector>

#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"

namespace Core::Device::Draws {

namespace {

namespace Stream = Vkb::Stream;

std::atomic<u64> batches{0}, batched_draws{0}, cut_by_pass{0}, cut_by_other_work{0}, cut_full{0};

void Count(std::atomic<u64>& counter, u64 n = 1) { counter.fetch_add(n, std::memory_order_relaxed); }

struct BatchJob final : Stream::Job {
    static void* operator new(size_t) { return Stream::JobBlocks<sizeof(BatchJob)>::Get(); }
    static void operator delete(void* p) { Stream::JobBlocks<sizeof(BatchJob)>::Put(p); }

    void Run(vk::CommandBuffer cmd) override {
        for (RowDraw& draw : draws) {
            CopyFromGame(draw.index, draw.amounts);
        }
        Stream::Hazard(cmd, std::span<const Stream::Use>{uses.data(), uses.size()});
        (void)Stream::UsePass(cmd, targets.pass, {targets.uses.data(), targets.uses.size()});
        Recorder& recorder = Recorder::For(cmd);
        recorder.VertexInputs({}); // these shaders read their vertices themselves
        for (const RowDraw& draw : draws) {
            recorder.Pipeline(*draw.look.program);
            recorder.GlobalSet(*draw.look.program);
            recorder.Settings(draw.look, targets.pass, targets.pass);
            recorder.Push(draw.look, draw.inputs);
            recorder.Index(draw.index.buffer, draw.index.offset, draw.index_type);
            RecordIndexed(cmd, draw.amounts);
        }
    }

    bool Says(std::vector<Stream::Use>& out) const override {
        out.insert(out.end(), uses.begin(), uses.end());
        out.insert(out.end(), targets.uses.begin(), targets.uses.end());
        return true;
    }

    u64 group{};
    PassTargets targets;
    std::vector<Stream::Use> uses;
    std::vector<RowDraw> draws;
};

/// Draws of one thread only; the job leaves this pointer when it goes into the stream
thread_local BatchJob* open = nullptr;

/// Every other job of this thread comes after the draws made before it
void BeforeOtherWork(u32 /*work*/) {
    if (open != nullptr) {
        Count(cut_by_other_work);
        FlushBatch();
    }
}

/// So that the recording thread can begin before a very long pass is complete; zero: no limit
u64 MostDraws() {
    static const u64 most = Diag::IsSet("TLG_VKB_BATCH_MAX") ? Diag::U64("TLG_VKB_BATCH_MAX", 0) : 128;
    return most;
}

} // namespace

u64 OpenGroup(const Stream::Pass& pass) {
    return open != nullptr && open->targets.pass == pass ? open->group : 0;
}

void AddToBatch(u64 group, const PassTargets& targets, const Uses& uses, const RowDraw& draw) {
    [[maybe_unused]] static const bool hooked = (Stream::SetBeforeEnqueue(&BeforeOtherWork), true);
    if (open != nullptr && !(open->targets.pass == targets.pass)) {
        Count(cut_by_pass);
        FlushBatch();
    }
    if (open == nullptr) {
        auto job = std::make_unique<BatchJob>();
        job->work = Stream::Work::Draw;
        job->group = group;
        job->targets = targets;
        job->draws.reserve(MostDraws() != 0 ? MostDraws() : 1024);
        job->uses.reserve(2048);
        open = job.release();
    }
    open->uses.insert(open->uses.end(), uses.begin(), uses.end());
    open->draws.push_back(draw);
    if (MostDraws() != 0 && open->draws.size() >= MostDraws()) {
        Count(cut_full);
        FlushBatch();
    }
}

void FlushBatch() {
    if (open == nullptr) {
        return;
    }
    std::unique_ptr<BatchJob> job{open};
    open = nullptr; // first: handing the job over must not find it here again
    job->weight = static_cast<u32>(job->draws.size());
    Count(batches);
    Count(batched_draws, job->draws.size());
    Stream::EnqueueNoHook(std::move(job));
}

void RecordIndexed(vk::CommandBuffer cmd, const Amounts& amounts) {
    if (amounts.arguments) {
        cmd.drawIndexedIndirect(amounts.arguments, amounts.arguments_offset, 1, sizeof(vk::DrawIndexedIndirectCommand));
    } else {
        cmd.drawIndexed(amounts.count, amounts.instances, amounts.first, amounts.first_vertex, 0);
    }
}

nlohmann::json ReportBatches() {
    return {{"batches", batches.load()}, {"draws", batched_draws.load()}, {"cut_by_another_pass", cut_by_pass.load()}, {"cut_by_other_work", cut_by_other_work.load()},
            {"cut_when_full", cut_full.load()}};
}

} // namespace Core::Device::Draws
