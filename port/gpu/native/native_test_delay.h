// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <string>

#include <nlohmann/json_fwd.hpp>

#include "common/types.h"

/// Sensitivity test switches (skill perf-leads, 2026-12-01; causal profiling in the style of Coz). Each adds a fixed amount of work to ONE part of the frame:
/// if the frame time grows by about that amount, the part is on the critical path; if it does not move, the part has slack and making it faster gains nothing.
/// Test only: never a default; all off unless set. CPU parts busy-wait (the thread stays on its core), the GPU part spins one invocation between two full barriers.
///
///   TLG_TEST_DELAY_RENDER_US=<us>    the engine's render thread, once a frame (the flip, before it waits for the recording side)
///   TLG_TEST_DELAY_RESOLVER_US=<us>  the resolver thread (vkb:Recorder), once a frame (a job of the frame's first graphics submit after the flip)
///   TLG_TEST_DELAY_RECORD_US=<us>    the recording thread that records that submission (vkb:Record1 / 2), once a frame
///   TLG_TEST_DELAY_GPU_US=<us>       the GPU, once a frame: a serial spin in that submission (its length per step is measured with
///                                    timestamps on the machine; at most 1 s a frame, below the GPU watchdog; the report says how long it really ran)
///   TLG_TEST_DELAY_PRESENT_US=<us>   the presenter thread, before each present
///   TLG_TEST_DELAY_TASK=<name>@<us>[+<name>@<us>...]   an engine task (a span of the spans file: copy CUSA03627.spans.json.study to .spans.json), at each run's end;
///                                    <name> with or without "Task:"
/// The environment gives the start values; /test_delay on the debug server changes them live (?render=us&resolver=us&record=us&gpu=us&present=us&task=name@us,
/// ?off=1 clears all) and reports what is on and how often each ran, so one run can take base and delayed windows in turn (perf-leads tools/delay_sweep.ps1).
namespace Core::TestDelay {

void BusyWaitUs(u64 us);

/// The render thread at the engine's flip (native_vkb.cpp Flip): its own delay, and the frame's delays for the recording side armed for the next graphics submit
void AtFlip();
/// The render thread at the engine's graphics submit, before the submission job is enqueued: the armed recording side / GPU delays go into the stream
void AtGraphicsSubmit();
/// The presenter thread, before a present
void AtPresent();

/// The spans file's tasks: `id` registered with `name` (native_hooks.cpp InstallSpans); its delay is looked up once
void RegisterTask(u32 id, const char* name);
/// A task span ends (every run, capture or not)
void AtTaskEnd(u32 id);
/// A task span starts (every run): K7 gate (/test_delay?k7=1, spans file on): the render thread's RenderDev_BeginRecording waits while the frame's physics
/// step runs (Task:PhysicsUpdatePhase0 entered, Task:PhysicsEndPhase0 not yet ended), at most k7_cap_us (default 3000). Test only.
void AtTaskStart(u32 id);

/// /task_profile: a job of the game's scheduler runs on this thread (`function`: its callback, Ghidra address), shown as "job <address>". Only while a profile runs
[[nodiscard]] bool TaskProfiling();
void ProfileJob(u32 function);
void ProfileJobEnd();

/// K2 (design review 2026-12-01): /test_delay?no_capture=1 makes every engine draw return before our capture, live (TLG_VKB_TEST_NO_CAPTURE=1 does it from
/// the start); ?off=1 clears it. Kill experiment only: nothing is drawn.
[[nodiscard]] bool NoCapture();

/// K3 (design review 2026-12-01): /test_delay?skip_dispatch_below=N skips every non-indirect compute dispatch (device context and async) with fewer than N
/// workgroups, live; 0 / ?off=1 = none skipped. Kill experiment only: the picture and the game's GPU results are wrong.
/// NOT a valid GPU bound (2026-12-01): the skipped dispatches include producers of counters / indirect arguments, so later indirect work explodes
/// (spears: 7.7 -> 68 ms frames, GPU 63 ms busy). Kept for reference.
/// Never skipped: the physics query pass the game's CPU reads back (rays e15f3156, boxes 9369a7f3, items 950403da / b664417a, their skinning b5a91460 /
/// bdcd8c92; skipping them leaves null objects in game code), plus ?skip_keep=hex+hex.
[[nodiscard]] bool SkipDispatch(u64 groups, bool indirect, u64 hash);
/// /test_delay?skip_list=0|1: TLG_VKB_TEST_SKIP_HASHES live (on when that is set)
[[nodiscard]] bool SkipList();

/// K3b: /test_delay?no_cs_waw=1 drops the barriers whose only hazard is compute buffer write-after-write (live form of TLG_VKB_TEST_SKIP_CS_WAW, note 32):
/// the GPU does the same work with more overlap; results in that window may be wrong. Kill experiment only.
[[nodiscard]] bool NoCsWaw();

/// Task manager prototype (design review 2026-12-01 section 21, /test_delay?sched_all=1): the engine's poll (FUN_01e4b060, on its task manager thread)
/// moves every ready node to the ready list in one pass and skips its yield when it moved any (the engine's moves one node per call and yields after
/// each). Same thread, same order. Off unless set.
[[nodiscard]] bool SchedAll();
void NoteSchedPoll(u32 moved);

/// Bound for running two engine tasks side by side (design review section 24, /test_delay?drop_dep=<task vtable>:<input vtable>+...; Ghidra
/// addresses, hex): the poll treats the input task as finished as soon as the input's own inputs are finished (the two run side by side, not
/// free). Implies sched_all. The game's data may not allow it: results in that window may be wrong. Kill experiment only.
[[nodiscard]] bool DropDepsOn();
[[nodiscard]] bool DropDep(u64 task_vtable, u64 input_vtable);

/// Redesign twin bound: /test_delay?twin=1 renders each frame's scene twice (RenderScene a second time, same state). Test only.
[[nodiscard]] bool Twin();
/// Decoupling stage 2 (/test_delay?publish_ids=1, or TLG_PUBLISH_OBJECT_IDS=1): the object id buffers (A6b-a) filled from ids computed at
/// SceneDraw for that frame data, not from the engine object list the game is already rebuilding for the next tick.
[[nodiscard]] bool PublishIds();
void NoteTwin();

/// Decoupling stage 1 ids (always on, one relaxed add each): simulation ticks (the frame loop's passes), images (RenderScene calls), query
/// generations (BeginRecording B5 label submits), flips. In "/test_delay" -> "ids"; normal play must read 1 : 1 : 1 : 1.
void NoteTick();
void NoteImage();
void NoteQueryGen();

/// Decoupling stage 2 census (/test_delay?twin_census=1, implies twin): bytes the scene copies at the draw (capture-time sites) hashed per image
/// and compared between the tick's two images by (site, address, size): a key whose bytes differ = data the game rewrote while the tick rendered
/// (a live read stage 2 must publish). Image index set at the RenderScene calls (capture on the render thread and the pass workers inside it).
void TwinImage(u32 image); ///< 0 = the tick's first image, 1 = the second, ~0u = outside
void TwinRead(u32 site, u64 address, u64 size);
void TwinPass(u64 dsv, u64 rtv0);
/// Decoupling stage 2, cross-tick probe (/test_delay?xtick=1): every read TwinRead sees while frame data of generation N is rendered is kept
/// (site, address, size, hash); once SceneDraw has published N+1 and N's capture is sealed, the same ranges are hashed again: changed = what an
/// image of N rendered after N+1's publication would read differently. Generations are SceneDraw publications.
void XtickPublished(u64 fd);           ///< SceneDraw (game worker), after the snapshot of `fd`
void XtickBegin(u64 fd);               ///< RenderFrame tail, before the RenderScene call(s) of `fd`
void XtickEnd();                       ///< RenderFrame tail, after them
[[nodiscard]] u64 XtickGenNow();       ///< the generation captured on this thread (a pass worker: the one that handed the pass over)
void XtickThread(bool on, u64 gen);
void XtickScene(bool in_scene);       ///< RenderFrame tail: inside the RenderScene call(s) (per-image work) or not (per-tick work)
void XtickTag(u64 tag);
/// Decoupling stage 2, owner 2 census (/test_delay?own=1): every GPU use the stream's hazard check sees, tagged with the generation and
/// scene / tick of the call that made the job: which resources per-tick work (outside RenderScene) writes and per-image work (inside) reads,
/// and how many bytes a tick would need a copy per tick for an image rendered after the next tick.
[[nodiscard]] bool OwnCensusOn();
/// CPU census of the engine's job workers (/test_delay?job_times=1): wall time per job callback, time in the worker loop outside jobs and semaphore sleeps
[[nodiscard]] bool JobTimesOn();
/// Decoupling prototype (/test_delay?extra_frames=N): up to N extra frames of the last tick rendered and presented in the render thread's gap
[[nodiscard]] u32 ExtraFrames();
/// Extra frames test (/test_delay?extra_s10=1 or TLG_EXTRA_FRAMES_S10=1): the extra frames run RenderScene's S10 particle step too (normally skipped)
[[nodiscard]] u32 ExtraS10();
/// Extra frames test (/test_delay?extra_still=1, or TLG_EXTRA_FRAMES_STILL=1): the tick's camera (no extrapolation); =2 restore the view right after capture (old order)
[[nodiscard]] u32 ExtraStill();
/// Extra frames: the objects' constant blocks (TLG_EXTRA_FRAMES_OBJECTS, /test_delay?xobj=N; default 0): 1 made again from the extra frame's camera (the tick's
/// blocks hold the tick's camera), 2 also with each object's model matrix moved on (tick + f x (tick - previous tick))
[[nodiscard]] u32 ExtraObjects();
/// Bound test (/test_delay?gbuf_half=1): the G-buffer pass a worker takes gets only the first half of its batches (wrong picture: measures the walk's cost on the chain)
[[nodiscard]] bool GbufHalf();
/// Issue 74 / 85 (TLG_VKB_RELEASE_AT_SUBMIT, live /test_delay?release=): 0 work goes at every cut; 1 held until the game's submit of its queue; 2 (default) in call order,
/// only what the game still fills is held (Stream::Hold)
[[nodiscard]] u32 ReleaseMode();
/// The physics question goes to the card in front of the unsent picture work (on with the new engine; TLG_VKB_QUESTION_FIRST=0|1, ?question_first=0|1)
[[nodiscard]] bool QuestionFirst();
/// How the question goes first (TLG_VKB_QUESTION_WAYS, /test_delay?question_ways=bits): 1 its jobs are recorded while the game still asks, 2 it waits only for work it needs, not for the
/// picture on the card, 4 its thread watches for the end instead of sleeping, 8 the jobs of one group run together on the card, as on the console, 16 the call that shows a picture gives way,
/// 32 only the filled part of the result lists is copied back, 64 it goes over a compute queue of its own, beside the picture (Instance::HasQuestionQueue), 128 our reader takes a group's
/// three locks once for a run of box hits of that group instead of once a hit (NativeReadbacks), 256 the question's thread is woken when the game's task begins to ask, not by its first job,
/// 512 the go does not wait until our helper threads have prepared the drawing passes in front of it (0.6 ms in spears at full speed), 1024 our reader takes every box group's locks once for the whole list, grows each group's list
/// once and writes the hits straight into it, 2048 the question's thread frees its finished command buffers after the parcel is sent, not in front of the send
/// 4096 the question's thread opens its next command buffer when a question is over, not when the first job of the next one comes.
/// 8192 the lists of hits are copied back beside the next group's dispatches, not in front of them: a list's copy is recorded just behind the next barrier a dispatch of the
/// question records (or in front of the parcel's end), so that the dispatches do not wait for it.
/// 16384 while the resolver waits for an open run of the compute thread, the question's jobs and (with 512) its go behind it go past (Stream::PassRun; needs 1).
enum QuestionWay : u32 { QuestionEarly = 1, QuestionNoWait = 2, QuestionWatch = 4, QuestionTogether = 8, PresentGivesWay = 16, QuestionShort = 32, QuestionLane = 64, QuestionRuns = 128, QuestionWake = 256, QuestionPastRunners = 512, QuestionBulk = 1024, QuestionFreeLate = 2048, QuestionReady = 4096, QuestionLateCopies = 8192, QuestionPastRuns = 16384 };
/// Test only (/test_delay?doorbell_us=N, ?doorbell_old_lock=1): the game's physics question waits N us before it is sent; with the lock it took until 29 December 2026
inline std::atomic<u32> doorbell_us{0};
inline std::atomic<bool> doorbell_old_lock{false};
[[nodiscard]] u32 QuestionWays();
/// (check) every question that goes first is worked out twice in its parcel, the second time one job after another with whole copies, and the hits are compared (/test_delay?question_check=1)
[[nodiscard]] bool QuestionCheck();
/// Bound test (/test_delay?gskip=1): the G-buffer worker passes make no jobs (the walk skipped; placeholders still opened and closed; wrong picture)
[[nodiscard]] bool GSkip();
/// The decal pass on a pass worker, live (/test_delay?par_decal=0|1|2 and ?par_decal_min=N; -1: not set, the environment variable counts)
[[nodiscard]] int ParDecal();
[[nodiscard]] int ParDecalMin();
/// The other live generated passes' draws on a pass worker (/test_delay?par_replay=0|1|2, ?par_replay_passes=bits 1 transparent 2 depth 4 G-buffer, ?par_replay_min=N)
[[nodiscard]] int ParReplay();
[[nodiscard]] int ParReplayPasses();
[[nodiscard]] int ParReplayMin();
/// /test_delay?par_sun=0|1: the sun's two near shadow maps on a pass worker (native_zpass_gen.cpp ParSunOn); -1 = TLG_VKB_PAR_SUN decides
[[nodiscard]] int ParSun();
/// /test_delay?post_queue=0|1: the picture effects on a compute queue of their own (native_vkb_stream.cpp Aside); without it TLG_VKB_POST_QUEUE decides, which also has to be 1 at the start
[[nodiscard]] bool PostQueue();
/// /test_delay?card_lanes=0|1: the light tasks on a lane of their own beside the drawing (issue 91); without it TLG_CARD_LANES decides, which also has to be 1 at the start
[[nodiscard]] bool CardLanes();
/// TLG_CARD_LANES=1, /test_delay?card_lanes=auto: the lanes are on while the card is the limit. A graphics submit of the game (made at `made_ns`) is finished on the card: when that takes about
/// as long as a picture, the card is behind all the time (measured: 99 % at 4K with and without the lanes, 54 and 28 % at 1080p where the processor is the limit and the lanes only cost)
void CardFinished(u64 made_ns, u64 done_ns);
[[nodiscard]] nlohmann::json CardAutoJson();
/// /test_delay?card_waves=0|1 (default 1): a side lane's jobs in waves instead of in the order of the calls, and a scratch of its own for each body's normals
[[nodiscard]] bool CardWaves();
/// /test_delay?card_parts=N (default 31), to see what each part costs: 1 the picture effects in front of the shadows, 2 side lane 1, 4 side lane 2, 8 a pass waits only for the parcels it shares memory with,
/// 16 submissions that are ready behind each other go to the card as one, 32 (off: no gain measured) a pass still being recorded counts only for memory its kind of pass has used before; without its bit a part's jobs stay in the drawing lane
[[nodiscard]] int CardParts();
/// /test_delay?present_mode=N: how pictures go to the screen: 0 as the settings say (default), 1 at once (immediate), 2 the newest at each refresh (mailbox), 3 each one, at the refresh (fifo)
[[nodiscard]] int PresentMode();
/// /test_delay?post_queue_check=1: what runs beside them must not touch what they use (counted: /stats effects_queue.check)
[[nodiscard]] bool PostQueueCheck();
/// /test_delay?post_queue_no_labels=1: a bound: the drawing does not wait for them at the game's labels, only before the next picture's (the picture may be wrong)
[[nodiscard]] bool PostQueueNoLabels();
/// Runs of compute jobs made on a thread of their own (/test_delay?compute_thread=0|1|2; -1: not set, TLG_VKB_COMPUTE_THREAD counts)
[[nodiscard]] int ComputeThread();
/// Pause instructions looked for work before sleeping: the resolver (?resolver_spin=, start TLG_VKB_RESOLVER_SPIN, 500), vkb:Compute (?compute_spin=, 2000),
/// vkb:Question while a parcel is open (?question_spin=, 20000)
[[nodiscard]] u32 ResolverSpin();
/// The graphics card is chosen: one inside the processor answers the physics question on the picture's queue, unless TLG_VKB_QUESTION_WAYS says otherwise
void QuestionCardKnown(bool inside_the_processor);
bool LanesCardKnown(bool inside_the_processor); ///< are the queues of the lanes to be made?
void NoLanes();                              ///< they were not made: nothing may count on them
/// The game's two waits for the frame data's state word (?wait_nap=, start TLG_WAIT_NAP): 0 the game's loop, 1 (default) naps
/// until 2 ms before the expected end, N > 1 awake for N us, then naps (tests)
[[nodiscard]] u32 WaitNap();
[[nodiscard]] u32 ComputeSpin();
[[nodiscard]] u32 QuestionSpin();
/// Run-ahead placeholders (TLG_VKB_SPLICE_AHEAD, default 1 since 2026-12-02, =0 the resolver waits at each placeholder as before; /test_delay?ahead=0|1): the resolver does not wait at a worker pass still being made
[[nodiscard]] bool SpliceAhead();
/// Frozen-input equivalence test (/test_delay?extra_frames=1&freeze_sim=1, test only): the extra-frame loop renders the last tick again and again, its camera
/// not extrapolated, and ignores the game's next request (the game waits on it: the simulation stands still) until freeze_sim=0
[[nodiscard]] bool FreezeSim();
/// The G-buffer worker pass split in two chunks for both pass workers (TLG_VKB_PAR_GSPLIT, default 1; /test_delay?gsplit=0|1 for the A/B)
[[nodiscard]] bool GSplit();
/// How many chunks a split G-buffer pass gets (TLG_VKB_PAR_GCHUNKS, default 2; /test_delay?gchunks=N; capped by the pass workers)
[[nodiscard]] u32 GChunks();
/// Extra frames test (/test_delay?xshots=N): the next N extra presents and N game presents each saved as a screenshot (user/screenshots/xshot_extra_K.png,
/// xshot_real_K.png); called on the present thread right before a present, returns the path when this present is one of them
[[nodiscard]] std::string XShotPath(bool extra);
/// Extra frames census (/test_delay?xcensus=1): draws and dispatches per program (XtickTag) counted per image kind, the tick's real image (0) vs
/// the extra frames (1); kind -1 outside RenderScene
void XCensusKind(int kind);
void XCensusNote(u64 key); ///< a marker counted like a program (key in the program column) ///< 0 skip S10 in extra frames, 1 run it whole, 2 run it without the simulation dispatches
[[nodiscard]] u64 OwnJobTag();              ///< at Enqueue (capture thread): generation | scene << 63
[[nodiscard]] u64 OwnJobProgram();          ///< at Enqueue: the program of the call (XtickTag)
void OwnUse(u64 handle, u64 begin, u64 end, bool write, u64 tag, u64 program); ///< recording thread, per use              ///< the program the next reads on this thread belong to (compute: its pgm hash), 0 = none    ///< a pass worker runs a pass of generation `gen` ///< the pass of the draws captured next on this thread (its depth / first colour target): the census per pass
[[nodiscard]] bool TwinCensusOn();
[[nodiscard]] u32 TwinImageNow(); ///< 0 / 1 inside the twin's images, ~0u outside (this thread's override first)
void TwinImageThread(bool on, u32 image); ///< a pass worker runs a pass handed over by `image` (it may outlive that image)

} // namespace Core::TestDelay
