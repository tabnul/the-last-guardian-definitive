// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <atomic>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace VkbVulkan {
class Instance;
}

/// V3b of the engine-to-Vulkan backend: the frame's command stream. The engine's work calls record into one command buffer (in the order the game makes them); a graphics submit
/// submits it to the graphics queue with the next value of our timeline. What must wait for the GPU (the queue's fences and interrupts, the flip) runs on the submitting thread
/// once the timeline has passed the frame's value.
namespace Core::Vkb {
/// Issue 74: the game queue of the jobs this thread makes now (native_vkb.h: QueueScope)
[[nodiscard]] u8 CurrentQueue();
bool LateDataNow(); ///< (native_vkb.h: LateDataScope)
} // namespace Core::Vkb

namespace Core::Vkb::Stream {

void Init(const VkbVulkan::Instance& instance);
[[nodiscard]] bool Ready();

/// What a recording does, for the GPU time per kind of work (diagnostic: a timestamp where the kind changes)
enum class Work : u8 { Draw, Dispatch, Copy, Clear, Other, Upload, CopyBuffer, CopyGds, Fill, UploadInitial, UploadCpuWritten, Count };
/// R5 itemized copies: Copy = the engine's texture copies, CopyBuffer / CopyGds / Fill = its buffer copies, GDS reads and pattern fills; Upload = our device copy at a static
/// buffer's first bind, UploadInitial = a new buffer's initial data, UploadCpuWritten = the Unmap / UpdateSubresource copies.
/// The bytes each kind moves (CPU side, counted where the job is made).
void NoteBytes(Work work, u64 bytes); ///< Upload (R5 meter): our own copies of engine data into our buffers (first bind, initial data, Unmap / UpdateSubresource)

/// V4g: an image's move to the general layout, decided where the engine's call is resolved and recorded in front of the next job of that thread
struct Transition {
    vk::Image image{};
    vk::ImageLayout old_layout{};
    vk::ImageAspectFlags aspect{};
};
void PendTransition(vk::Image image, vk::ImageLayout old_layout, vk::ImageAspectFlags aspect);

/// V4d: what a command reads or writes, for the barriers: a range of a buffer, or a whole image (by handle)
struct Use {
    u64 handle{};
    u64 begin{}, end{};
    bool write{};
};
[[nodiscard]] inline Use BufferUse(vk::Buffer buffer, u64 offset, u64 size, bool write) {
    return {reinterpret_cast<u64>(static_cast<VkBuffer>(buffer)), offset, size == VK_WHOLE_SIZE ? ~0ull : offset + size, write};
}
[[nodiscard]] inline Use ImageUse(vk::Image image, bool write) {
    return {reinterpret_cast<u64>(static_cast<VkImage>(image)), 0, ~0ull, write};
}
/// V4g: the recording thread. An engine call is resolved where it is made (its engine state read, our objects found) into a job; the job's Vulkan commands are recorded on
/// our recording thread, in the order the jobs were made (the stream lock held, the command buffer begun; a job that is not a draw ends an open pass). An unlocked job (a submit)
/// runs without the lock and gets no command buffer. `TLG_VKB_RECORDER=0` (or `TLG_VKB_OVERLAP=0`) runs every job at once on the calling thread.
struct Job {
    virtual ~Job() = default;
    virtual void Run(vk::CommandBuffer cmd) = 0;
    /// R4a (note 65): run in stream order on the resolver before the job goes to a recording thread (a draw's late buffers)
    virtual void Prepare() {}
    Work work{Work::Other};
    bool locked{true};
    s8 query{}; ///< R4a: +1 opens an occlusion query, -1 ends it (our splits never cut a submission inside one; an engine submit inside one carries it on, D4-10)
    u64 query_address{}; ///< D4-10: the query's block (for the continuation in the next submission)
    u32 weight{1}; ///< G2: the jobs it stands for in the submission split (a batch: its draws)
    bool past_runners{false}; ///< an unlocked job that touches nothing a pass still being prepared needs: it does not wait for the runners (the go for the physics question)
    bool splice{false}; ///< P1 (parallel passes): a Splice placeholder (the resolver waits for its jobs and handles them in its place)
    /// issue 74: the game queue the job belongs to: the one of the hook it is made in (Core::Vkb::CurrentQueue(); a draw batch: its first draw's). 0xff NoQueue: none.
    /// Uploads and unlocked jobs are set to NoQueue where they are enqueued.
    bool late_data{Core::Vkb::LateDataNow()}; ///< issue 85: the game may still write what it reads: it waits for the game's submit in every mode but 0
    u8 queue{Core::Vkb::CurrentQueue()};
    u8 mark{}; ///< issue 74: 0 work; 1 the queue signals a label here, 2 the queue waits for a label here (NoteSignal / NoteWait: no GPU work)
    std::vector<Transition> transitions;
    /// issue 111: buffer copies its Prepare asked for (CopyInStream): recorded in the stream in front of the job
    struct Copy {
        vk::Buffer source{}; ///< none: the destination is filled with zeros
        u64 source_offset{};
        vk::Buffer destination{};
        u64 bytes{};
    };
    std::vector<Copy> copies_first;
    /// issue 91 (two lanes): what its commands read and write, in the state after its Prepare. False: it does not say, so it counts as touching everything
    virtual bool Says(std::vector<Use>& out) const {
        out.insert(out.end(), said.begin(), said.end());
        return says;
    }
    /// The hash of the compute program it runs (0: none, or several)
    [[nodiscard]] virtual u64 Program() const {
        return 0;
    }
    std::vector<Use> said; ///< (a job made with DeferSaid)
    bool says{false};
    bool graphics_only{false}; ///< a command no compute queue can run (a copy of depth)
    u64 writes{}; ///< a copy of CPU-written data: the one buffer or image it writes (question_ways 16384 passes it when physics work does not use that); 0: not said
    std::atomic<Job*> queue_next{nullptr}; ///< note 60: the lock-free hand-over queue's link
    u64 census_tag{0}, census_program{0}; ///< decoupling stage 2 owner-2 census (/test_delay?own=1): generation | scene, program
};
/// A2 (note 46; TLG_VKB_JOB_POOL, default on, =0 off): the memory of jobs of one size is reused (a job is made on the engine's thread and freed on the recording thread,
/// thousands a frame; each was a heap block of several KB)
bool JobPoolOn();
/// note 60: changes whenever the recorder begins a command buffer (the draw state cache is per recording)
u64 RecordingGeneration();
template <size_t Size>
struct JobBlocks {
    static inline std::atomic_flag lock = ATOMIC_FLAG_INIT;
    static inline std::vector<void*> free_blocks;
    static void* Get() {
        if (JobPoolOn()) {
            void* p = nullptr;
            while (lock.test_and_set(std::memory_order_acquire)) {
            }
            if (!free_blocks.empty()) {
                p = free_blocks.back();
                free_blocks.pop_back();
            }
            lock.clear(std::memory_order_release);
            if (p != nullptr) {
                return p;
            }
        }
        return ::operator new(Size);
    }
    static void Put(void* p) {
        if (JobPoolOn()) {
            while (lock.test_and_set(std::memory_order_acquire)) {
            }
            const bool kept = free_blocks.size() < 16384;
            if (kept) {
                free_blocks.push_back(p);
            }
            lock.clear(std::memory_order_release);
            if (kept) {
                return;
            }
        }
        ::operator delete(p);
    }
};
template <class F>
struct FnJob final : Job {
    explicit FnJob(F&& f_) : f(std::move(f_)) {}
    static void* operator new(size_t) {
        return JobBlocks<sizeof(FnJob)>::Get();
    }
    static void operator delete(void* p) {
        JobBlocks<sizeof(FnJob)>::Put(p);
    }
    void Run(vk::CommandBuffer cmd) override {
        f(cmd);
    }
    F f;
};
void Enqueue(std::unique_ptr<Job> job);
/// P1 (parallel passes, TLG_VKB_PAR_ZPASS): a placeholder the engine's thread puts into the stream where a pass belongs; another thread makes the pass's jobs into it
/// (SinkTo), then Close. The resolver waits at the placeholder until it is closed and handles its jobs there, so the GPU order stays the API order.
struct Splice final : Job {
    Splice() {
        splice = true;
    }
    void Run(vk::CommandBuffer) override {}
    std::mutex m;
    std::vector<std::unique_ptr<Job>> jobs; ///< (under m) the filling thread appends; the resolver takes them in order as they come (P2: streamed, not at Close)
    std::atomic<u32> pushed{0};             ///< jobs appended so far (+ (1 << 31) once closed); the resolver waits on it
    std::atomic<u32> closed{0};
    std::atomic<u32> refs{2}; ///< the resolver and the filling thread: the last one done deletes it
    u64 open_serial{};        ///< OrderSerial() when the engine's thread put it into the stream (move census)
    bool short_run{false};    ///< a run of compute jobs: the resolver waits for it, it gets no submission of its own (HandToRunner)
    std::atomic<bool> keep_order{false}; ///< question_ways 16384: the question does not pass it (it holds work of the question's queue, or the heap mover's copies)
    u32 label{0};             ///< census: what the placeholder holds (parallel passes: the view, 15 = a G-buffer chunk), for the wait by label
};
/// Issue 130 (api-contract.md W5, 2026-11-27): the engine's heap mover (GpuHeap_MoveOneResource / GpuHeap_DropTopMipsOverBudget, on a game worker) copies a resource
/// to new memory and swaps the engine's pointers only once the copy has run on the GPU (on the PS4 the async copy runs ahead of the frame's graphics work). A pass drawn
/// on one of our workers sits in the stream at its placeholder but reads the engine's pointers later, so a draw made after the swap must find the copy done in front
/// of it: while the mover runs, each job it makes goes into the oldest placeholder not yet closed (behind the draws already in it, ahead of every later one), or into
/// the stream when none is open. Nothing waits (a placeholder closing first is skipped). TLG_LEGACY_MOVER_IN_STREAM=1: always the stream (the old order).
bool MoverSinkBegin();
void MoverSinkEnd(bool begun);
bool MoverIntoSplice(); ///< (move census) this thread runs the mover and a placeholder is open
/// Move census (debug, TLG_VKB_MOVE_CENSUS): a serial that orders stream events across threads; the placeholder this thread fills (its open serial, 0: none);
/// placeholders not yet closed
u64 OrderSerial();
u64 SinkOpenSerial();
u32 OpenSplices();
/// Jobs this thread has queued so far
u64 ThreadJobs();
/// Run-ahead placeholders (2026-12-02): a worker pass still being made gets a submission of its own, prepared and recorded by a runner thread, while the
/// resolver goes on with what follows. AheadSeqNow: on the resolver while a runner prepares, the newest runner's number (0: none); RunnerSeq: on a runner, its
/// number (0: not a runner). A device copy the resolver makes while runner N prepares is in a later submission than runner N's: runner N reads in place.
u64 AheadSeqNow();
u64 RunnerSeq();
/// The engine's thread: a new placeholder, enqueued now (the caller's open batch goes first). The pointer stays valid until Close.
Splice* OpenSplice();
/// The same without the hook of SetBeforeEnqueue (work that comes before the caller's open batch of draws)
Splice* OpenSpliceNoHook(bool keep_order = false);
/// `call` runs on this thread before its next job goes into the stream, once: what the thread has put aside so far goes first (nullptr: nothing is put aside)
void CallBeforeNextJob(void (*call)());
/// Now, if something is put aside
void RunBeforeNextJob();
/// The hook of SetBeforeEnqueue without a job: the caller's open batch of draws goes into the stream
void CloseDrawBatch(Work work);
/// The upload ring's bytes at `offset` (checks only: slow to read)
[[nodiscard]] const u8* HostRingAt(u64 offset);
/// The filling thread: its jobs go into `splice` (nullptr: into the stream again)
void SinkTo(Splice* splice);
/// The filling thread, after its last job (its open batch flushed): the resolver may handle the placeholder
void CloseSplice(Splice* splice);
/// R3b: called (on the enqueuing thread) before any job is enqueued or a submission is made: the caller's open batch of draws goes first (API order)
void SetBeforeEnqueue(void (*hook)(u32 work)); ///< (`work`: the job's Work kind, ~0u at a submission)
/// R3b: enqueue without calling the hook (the batch itself)
void EnqueueNoHook(std::unique_ptr<Job> job);
template <class F>
void Defer(Work work, F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = work;
    Enqueue(std::move(job));
}
/// As Defer, and says what it reads and writes (issue 91)
template <class F>
void DeferSaid(Work work, std::vector<Use> uses, F&& f, bool graphics_only = false) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = work, job->said = std::move(uses), job->says = true, job->graphics_only = graphics_only;
    Enqueue(std::move(job));
}
/// As Defer, for a copy that writes one buffer or image and says which (Job::writes)
template <class F>
void DeferCopy(Work work, u64 writes, std::vector<Use> uses, F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = work, job->writes = writes, job->said = std::move(uses), job->says = true;
    Enqueue(std::move(job));
}
/// Issue 111: a job with its own Prepare (run in stream order on the resolver, R4a; not run with the single recorder or without the recording thread)
template <class P, class F>
struct FnPrepJob final : Job {
    FnPrepJob(P&& p_, F&& f_) : p(std::move(p_)), f(std::move(f_)) {}
    static void* operator new(size_t) {
        return JobBlocks<sizeof(FnPrepJob)>::Get();
    }
    static void operator delete(void* ptr) {
        JobBlocks<sizeof(FnPrepJob)>::Put(ptr);
    }
    void Prepare() override {
        p();
    }
    void Run(vk::CommandBuffer cmd) override {
        f(cmd);
    }
    P p;
    F f;
};
template <class P, class F>
void DeferPrepared(Work work, std::vector<Use> uses, P&& prepare, F&& f) {
    auto job = std::make_unique<FnPrepJob<std::decay_t<P>, std::decay_t<F>>>(std::decay_t<P>(std::forward<P>(prepare)), std::decay_t<F>(std::forward<F>(f)));
    job->work = work, job->says = !uses.empty(), job->said = std::move(uses);
    Enqueue(std::move(job));
}
/// R4a: a job that begins (+1) or ends (-1) an occlusion query
template <class F>
void DeferQuery(s8 query, u64 address, F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = Work::Other;
    job->query = query, job->says = true;
    job->query_address = address;
    Enqueue(std::move(job));
}
template <class F>
void DeferUnlocked(F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->locked = false;
    Enqueue(std::move(job));
}
/// As DeferUnlocked, for the go of the physics question alone (AskGo): the resolver does not wait for the passes still being prepared in front of it
template <class F>
void DeferPastRunners(F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->locked = false, job->past_runners = true;
    Enqueue(std::move(job));
}
/// Issue 111: a buffer copy that must run in the stream in front of the job being resolved or recorded on our recording side now (a buffer's device copy made at
/// a first bind found there): from a job's Prepare (the resolver) it goes with that job, from a job's Run it is recorded at once. `source` none: zeros.
/// Elsewhere (not on the recording side) it is a job of its own (Defer).
void CopyInStream(vk::Buffer source, u64 source_offset, vk::Buffer destination, u64 bytes);
/// V4h (TLG_VKB_STAGE=1): a range of engine memory a command reads in place (guest memory over the bus) is copied, once per submission, into our device ring by a command
/// buffer that runs in front of the submission's; `buffer` / `offset` then name the copy. Not for a range our GPU work wrote earlier in the same submission. Lock held (a job).
/// False: left in place.
bool StageRead(vk::Buffer& buffer, u64& offset, u64 size);
/// U1 (TLG_VKB_HOIST_UPLOADS, default off while tested): a copy of CPU-written data into one of our buffers, from a job (lock held). When no command of the current
/// command buffer touched `dst` yet, the copy goes into the command buffer that runs in front of it (with the V4h copies, behind its one barrier; the current command
/// buffer's first barrier orders it before everything in it) and true is returned; else false (the caller records it in place, with its hazard check).
bool HoistCopy(vk::Buffer src, u64 src_offset, vk::Buffer dst, u64 dst_offset, u64 size);
/// V4i: our GPU work that writes engine memory in place says so: those ranges stay in place for the rest of the frame (a copy in front of a later submission would
/// miss the write). Lock held (a job). NewFrame: at the engine's graphics submit.
void NoteInPlaceWrite(vk::Buffer buffer, u64 offset, u64 size);
void NewFrame();

/// V5b: occlusion queries. The engine begins and ends counting for a result block (`address`: per counter pair a begin word and an end word, 16 bytes apart, bit 63
/// valid). Begin / End run in jobs (lock held, outside a pass): a Vulkan occlusion query counts the draws in between, in one command buffer (no split while it is open;
/// a submit in between ends it there). The answer (seen or not) is written into the block once the GPU has finished; a block never answered reads "visible".
void FirstAnswer(u64 address, u32 pairs);
void QueryBegin(vk::CommandBuffer cmd, u64 address, bool chained = false);
/// D4-10: ends this recording's open query at a submission's end; its interval goes on in a chained QueryBegin in the next submission
void QueryCut(vk::CommandBuffer cmd);
void QueryEnd(vk::CommandBuffer cmd, u64 address);
/// Writes the answers of the queries the GPU has finished (the recording thread, at a submit)
void PollQueries();

/// Waits until every job made so far has run
void Drain();
[[nodiscard]] bool RecorderOn();
/// True on the recording thread (or wherever jobs run at once)
[[nodiscard]] bool OnRecorder();
/// The value the GPU has passed on our timeline
[[nodiscard]] u64 CompletedValue();

/// The stream's command buffer, locked for the caller while it records
struct Recording {
    std::unique_lock<std::mutex> lock;
    vk::CommandBuffer cmd;
};
[[nodiscard]] Recording Record(Work work = Work::Other);
/// V4: the same for a draw: an open render pass stays open (Record ends it: every other command runs outside a pass)
[[nodiscard]] Recording RecordDraw();

/// V4d: before a command is recorded (lock held: the recording's): one full memory barrier when the command touches a range an earlier command wrote since the last barrier,
/// or writes a range one read since then (an open pass ends first); then the command's uses are noted. True: a barrier was recorded.
/// `TLG_LEGACY_VKB_BARRIERS=1` brings back the old rule (a barrier before every command but a draw, and at every pass change).
/// V4h: the barrier waits only for the kinds of GPU work (graphics, compute, transfer) that wrote what the command touches (or read what it writes); `agent` is the command's
/// kind (Current: the job's). `TLG_VKB_FULL_BARRIERS=1`: every barrier waits for all earlier work (V4d).
enum class Agent : u8 { Current = 0, Graphics = 1, Compute = 2, Transfer = 4 };
bool Hazard(vk::CommandBuffer cmd, std::span<const Use> uses, Agent agent = Agent::Current);
/// R5 census TLG_VKB_HAZARD_LOG=1: the shader hash the next Hazard calls belong to (recording thread), for log/vkb_hazards.txt
void SetHazardTag(u64 tag);
/// census (TLG_VKB_OVERLAP_CENSUS=1): the job being recorded is a dispatch of the engine's async compute context
void SetJobAsync(bool async);
/// Lantern waits, exact rule (our change to tabnul's #98): what one lantern particle dispatch writes, read by the CPU from the engine's own emitter records before it
/// runs: the emitter records it processes ([record_begin, record_end), its per-record output) and the particle slots they name (record dword 6; slot 0 left out: the
/// game's own throwaway slot, written by many emitters at once on the console too). `known` false: not readable (the dispatch keeps its wait).
struct LanternFootprint {
    bool known{false};
    u32 record_begin{}, record_end{};
    u32 slot_count{};
    std::array<u32, 16> slots{};
};
/// Set around the Hazard call of a lantern dispatch (null otherwise)
void SetLanternFootprint(const LanternFootprint* footprint);
/// One of the four lantern particle shaders (by program hash)
[[nodiscard]] bool IsLanternShader(u64 hash);
[[nodiscard]] bool LegacyBarriersOn();
inline bool Hazard(vk::CommandBuffer cmd, std::initializer_list<Use> uses, Agent agent = Agent::Current) {
    return Hazard(cmd, std::span<const Use>{uses.begin(), uses.size()}, agent);
}

/// V4: a render pass (dynamic rendering) of our attachments, in the general layout
struct Pass {
    std::array<vk::ImageView, 8> colors{};
    u32 color_count{};
    vk::ImageView depth{};
    bool depth_has_stencil{};
    vk::Extent2D extent{};
    u32 layers{1};
    bool operator==(const Pass&) const = default;
};
/// Makes `pass` the open pass of the recording (lock held): the same pass stays open; another ends the open one and begins, after a barrier when its attachments (`attachments`,
/// written) need one (V4d). Returns true when a new pass began.
bool UsePass(vk::CommandBuffer cmd, const Pass& pass, std::span<const Use> attachments);
/// R5 meter: what a draw in the open pass tests (bits: 1 depth attachment, 2 stencil attachment, 4 depth test, 8 stencil test, 16 depth bounds, 32 depth write), its pixel
/// shader and first color format (lock held, after UsePass). TLG_VKB_PASS_DUMP=1 writes one frame's passes with these to log/vkb_pass_dump.txt.
void NotePassDraw(u32 flags, u64 ps_hash, u32 format, const vk::Viewport& viewport, const vk::Rect2D& scissor);
/// Ends the open pass, if any (lock held): before a barrier or any command that is not a draw
void BreakPass(vk::CommandBuffer cmd);

/// Submits what was recorded since the last submit; returns the timeline value that is reached when it is done (the last value when nothing was recorded).
/// Issue 74: `queue` is the game queue whose submit this is (0 graphics, 1..64 a compute queue): its held jobs are released into the submission first, in stream order;
/// held jobs of other queues stay held (0xff: none released).
u64 Submit(u32 queue = 0xff);
/// Issue 74: the game's submit of `queue` (0 graphics, 1..64 a compute queue). Its held work is released (Submit(queue)); `done` runs with the timeline value after which
/// all of it is done: at once (on this thread), or, while part of it still waits behind another queue's signal the game has not submitted yet (NoteWait), at the later
/// submit that sends the last of it (on that submit's thread). `done`s run in the order of their submits.
void SubmitQueue(u32 queue, std::function<void(u64)> done);
/// Issue 74: the game's GPU waits between its queues, at their place in the stream: `queue`'s work signals `label` (a fence it writes) / waits until `label` is
/// signalled. A held job of a queue behind a wait for a label whose signal is still held stays held until that signal goes (the console's queue stops at the wait).
/// Nothing when TLG_VKB_RELEASE_AT_SUBMIT=0.
void NoteSignal(u32 queue, u64 label);
void NoteWait(u32 queue, u64 label);
/// /step_list: every job of the pictures drawn in the next `ms` milliseconds, with its time marks, waits and memory (issue 91)
[[nodiscard]] nlohmann::json StepList(u32 ms, bool every);
/// The picture effects beside the drawing (TLG_VKB_POST_QUEUE, a test, off by default): the first post stage's jobs between these two calls go to a compute queue of their own. False: they stay in
/// the stream, no EffectsEnd is due. EffectsWait: the game's graphics queue waits for `label` here
[[nodiscard]] bool EffectsBegin();
void EffectsEnd();
void EffectsWait(u64 label);
/// Two lanes on the card (issue 91, TLG_CARD_LANES=1): what went where, and why one lane waited for the other
[[nodiscard]] nlohmann::json LanesReport(bool full);
constexpr u32 NormalsScratches = 24;
[[nodiscard]] vk::Buffer NormalsScratch(u32 body, u64 size);
/// The game's physics question (compute queue 1) in a parcel of its own, on the card in front of the picture work that is not sent yet (TLG_VKB_QUESTION_FIRST, /test_delay?question_first=):
/// see "the physics question goes first" in native_vkb_stream.cpp. On the resolver, in the game's submit of that queue: true: its jobs are taken, `told` runs once the card has done them (on
/// the question's own thread); SubmitQueue follows as always, for the work behind it. False: nothing was done, the usual way.
[[nodiscard]] u64 QueuedJobs(); ///< in line in front of the resolver
/// (question_ways bit 512) The go alone, when all jobs of the question are in its parcel already: true, it is on its way and `told` will be called. Else AskFirst decides
[[nodiscard]] bool AskGo(u32 queue, const std::function<void()>& told, void* asked);
[[nodiscard]] bool AskFirst(u32 queue, std::function<void()> told, void* asked);
/// (the thread that shows pictures, before it takes the queue lock for up to a millisecond) A question that is being asked goes to the card first; 0.3 ms at most
void LetQuestionGo();
/// (the game's task that asks, as it begins; question_ways bit 256) The question's thread wakes now and watches for its jobs: asleep it starts them tens of us late
void QuestionSoon();
/// (question_ways bit 8192) True: the question's thread holds this copy of a hit list and records it later
bool CopyAnswerLater(vk::Buffer from, u64 from_offset, vk::Buffer to, u64 to_offset, u64 bytes);
/// (inside a copy job) One of the question's copies to the processor: a counter, or the list it counts right behind it. How many of `bytes` are copied now (all of them outside the question)
[[nodiscard]] u64 AnswerCopy(bool counter, vk::Buffer from, u64 from_offset, vk::Buffer to, u64 to_offset, u64 bytes, u64 host);
[[nodiscard]] nlohmann::json QuestionReport();
/// The last value handed out by Submit
[[nodiscard]] u64 LastValue();
/// R4a: the timeline value the command buffer being recorded on this thread goes out with (inside a job; LastValue() + 1 on the single recorder)
u64 RecordingValue();
/// On a recording worker: waits until every earlier submission is recorded and on the queue, so what they leave behind (the combine's upscale inputs) is
/// there. Nothing on the shared recorder (it records in order) or on a runner. Returns whether it had to wait.
bool WaitEarlierRecorded();
/// Waits until the GPU has passed `value`
void Wait(u64 value);
/// Submissions kept back to go together with the next one (issue 91) go to the queue. Under Scheduler::submit_mutex, before anything else is submitted to the graphics queue
void SendHeld();

/// A slice of the host ring (mapped, coherent; reused after the frames that use it are done)
struct Slice {
    vk::Buffer buffer{};
    u64 offset{};
    void* data{};
};
[[nodiscard]] Slice HostRing(u64 size, u64 alignment);
/// Scene on the GPU R1: the host ring's buffer (the record-mode row table)
vk::Buffer HostRingBuffer();
/// R3c: changes when the host ring wraps (a per-thread chunk taken before is not used further)
u64 HostRingGeneration();
/// The GDS stand-in (64 KiB, device local), a 64 KiB zero-initialised buffer for empty buffer slots, and a 1x1 image view in the general layout for empty image slots
[[nodiscard]] vk::Buffer GdsBuffer();
/// Kill-experiment TLG_VKB_HOST_SCRATCH=1 (wrong picture, fps bound only): a 256 MiB zeroed device-local buffer that stands in for every engine buffer read in place
/// (guest memory over the bus); null when the switch is off
[[nodiscard]] vk::Buffer HostScratch();
/// Decoupling stage 2 bound (test only, TLG_VKB_TEST_TICK_COPY_MB=N): once a tick, before the scene, N MB copied between two halves of a device buffer, as a copy
/// per tick of the tick outputs images read would cost (nothing reads the copy)
void TestTickCopy();
constexpr u64 HostScratchBytes = 256ull << 20;
/// Kill-experiment TLG_VKB_HOST_CACHE=1 (fps bound; the data is a snapshot of the first use, stale after): a 2 GiB device-local arena that holds a copy of every engine buffer
/// range read in place; null when the switch is off
[[nodiscard]] vk::Buffer HostCacheArena();
[[nodiscard]] bool HostCacheOn();
constexpr u64 HostCacheBytes = 2048ull << 20;
/// Kill-experiment TLG_VKB_NO_PASS_BARRIER=1: no full barrier when a render pass changes
[[nodiscard]] vk::Buffer NullBuffer();
[[nodiscard]] vk::ImageView NullImageView(bool storage);

/// GPU timestamps (diagnostic): a timestamp written into `cmd` (the recording's, lock held), its index in the current command buffer, or ~0u when there is no room
u32 Stamp(vk::CommandBuffer cmd);
/// R5: one timestamp at each submission's start and end only (the default); TLG_VKB_STAMPS=1 adds the per-kind, per-pass and per-dispatch ones
bool StampsLean();
/// The current command buffer's generation (lock held: the recording's)
[[nodiscard]] u64 Generation();
/// The timestamps (nanoseconds) of every submission the GPU has finished since the last call, with its generation
struct Stamps {
    u64 generation{};
    std::vector<u64> ns;
};
[[nodiscard]] std::vector<Stamps> FinishedStamps();

[[nodiscard]] nlohmann::json Report();
/// note 87: debugger mode's GPU submissions with their slowest passes (the slowest since debugger mode started, the newest); the frame walk freeze writes it (gpu_passes.json).
[[nodiscard]] nlohmann::json GpuPassReport();
/// note 90: debugger mode: a pass of 20 ms or more arms its pixel shader; the next draw with it dumps everything it uses (once per shader per recording). True once.
[[nodiscard]] bool TakeSlowPsArm(u64 ps_hash);
/// note 91: the one-frame capture of the frame walk freeze (debugger mode). The render thread turns it on for one frame (SetFrameCapture); each draw made then is
/// counted (CaptureDrawQueued) and, when recorded, noted with its row and buffers (NoteCapturedDraw, recording lock held); its pass's attachments and those buffers are
/// copied at the pass end. CaptureReport: the draw table (with per-draw GPU times).
void SetFrameCapture(bool on);
[[nodiscard]] bool FrameCaptureOn();
void CaptureDrawQueued();
[[nodiscard]] u64 CaptureJobsLeft();
u32 NoteCapturedDraw(nlohmann::json row, std::span<const vk::DescriptorBufferInfo> buffers);
[[nodiscard]] nlohmann::json CaptureReport();
/// note 91: debugger mode: a timestamp right after a draw (recording lock held), for the per-draw GPU times of gpu_passes.json and the capture
void StampDraw(u64 id, u64 vs, u64 ps, u32 count, u32 instances);

} // namespace Core::Vkb::Stream
