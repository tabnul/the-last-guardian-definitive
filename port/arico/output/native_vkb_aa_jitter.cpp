// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The camera shift of our antialiasing: which draws of the scene take it, the scene depth they are known by, and the frame's camera cut.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/output/native_vkb_aa_session.h"
#include "base/log.h"

namespace Core::Vkb::Aa {
namespace {
/// K4: the frame this thread records (OpenFrame), and a cut of an earlier frame of this thread that no combine took
struct RecordedFrame {
    CutOf cut_of = nullptr;
    u64 frame = 0;
    bool combined = false;
    bool cut_at_open = false;
};
thread_local RecordedFrame t_frame_recorded;
thread_local bool t_cut_carried = false;
std::atomic<u64> c_cut_frames{0}, c_cut_carried{0}, c_combines_outside_frame{0}, c_second_combines{0}, c_starts_without_frame{0};

bool JitterWanted() {
    static const bool on = Core::Diag::On("TLG_VKB_AA_JITTER", true);
    return on;
}

bool PassFrameSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_AA_PASS_FRAME", true);
    return on;
}

// F1c state: written by the game's render thread only (NoteSceneDepth, OnCombineQueued); a pass worker reads its hand-over's copy (FrameState)
u64 scene_depth_view = 0;
u64 scene_depth_other = 0; ///< the scene depth is double-buffered (frames alternate two textures, census 2026-11-16): both recent ones count
std::array<float, 2> frame_jitter{};
u32 jitter_index = 0;
u64 frame_number = 0;                    ///< combines queued so far: the frame the render thread's draws belong to
std::unordered_set<u64> jittered_meshes; ///< TLG_VKB_AA_PASS_FRAME=0 only: the old set, shared by all drawing threads
std::atomic<u64> c_jittered{0}, c_jittered_meshes{0};
thread_local const FrameState* t_frame = nullptr; ///< a worker's pass: the state of its hand-over (UseFrameState)
/// The meshes this thread drew jittered with depth writes in its frame (the redraw rule in DrawJitter). Each drawing thread keeps its own and empties it on a new
/// frame number, on its own thread: nothing is shared, and nothing is cleared under another thread's insert (the crash: free() of a node a worker was inserting,
/// in OnCombineQueued). Measured 2026-12-04 (garden and canyon, G-buffer passes on the workers, 2700 frames): every matched redraw was on the thread that drew the
/// mesh first, and no redraw missed a mesh another thread drew later in the frame, so the decisions are the same as with the shared set.
struct MeshMemory {
    u64 frame{~0ull};
    std::unordered_set<u64> keys;
};
thread_local MeshMemory t_meshes;

FrameState LiveFrame() {
    return {frame_number, frame_jitter, scene_depth_view, scene_depth_other};
}

float Halton(u32 index, u32 base) {
    float f = 1.0f, r = 0.0f;
    for (u32 i = index; i > 0; i /= base) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
    }
    return r;
}

std::atomic<u64> c_depth_notes_on_workers{0};
std::unordered_map<u64, std::array<u64, 4>> depth_census; ///< TLG_VKB_AA_CENSUS=1: depth id -> draws [write+geometry, write, test only, total] (drawing threads)
std::mutex census_mutex; ///< TLG_VKB_AA_CENSUS=1 only: the drawing threads and the combine share depth_census
bool CensusOn() {
    static const bool on = Core::Diag::On("TLG_VKB_AA_CENSUS", false, Core::Diag::Off::NotOne);
    return on;
}
} // namespace

bool MeshKeySwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_AA_MESH_KEY", true);
    return on;
}

void NoteSceneDepth(u64 depth_view_id) {
    if (t_frame != nullptr) [[unlikely]] {
        // the motion pass drawn by a pass worker: the frame state is the render thread's alone (a worker writing it would race its reads). Never seen (counters
        // 2026-12-04, 2 and 4 workers): counted, reported (aa.scene_depth_notes_on_workers) and left out; a hit means the motion pass moved to the workers and the
        // hand-over has to carry it back to the render thread
        if (c_depth_notes_on_workers.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_ERROR(Render_Vulkan, "vkb aa: the motion pass was drawn by a pass worker; its scene depth is not taken (aa.scene_depth_notes_on_workers)");
        }
        return;
    }
    if (depth_view_id != scene_depth_view) {
        scene_depth_other = scene_depth_view;
        scene_depth_view = depth_view_id;
    }
}

FrameState TakeFrameState() {
    return LiveFrame();
}

void UseFrameState(const FrameState* state) {
    t_frame = PassFrameSwitch() ? state : nullptr;
}

bool IsSceneDepth(u64 depth_view_id) {
    const FrameState now = t_frame != nullptr ? *t_frame : LiveFrame();
    return depth_view_id != 0 && (depth_view_id == now.scene_depth || depth_view_id == now.scene_depth_other);
}

bool DrawJitter(u64 depth_view_id, bool depth_write, bool geometry, bool samples_depth, u64 mesh_key, std::array<float, 2>& jitter) {
    if (CensusOn()) {
        std::scoped_lock lock{census_mutex};
        auto& c = depth_census[depth_view_id];
        c[0] += depth_write && geometry, c[1] += depth_write, c[2] += !depth_write, c[3] += 1;
    }
    const FrameState now = t_frame != nullptr ? *t_frame : LiveFrame();
    if (!JitterWanted() || !Running() || depth_view_id == 0 || (depth_view_id != now.scene_depth && depth_view_id != now.scene_depth_other)) {
        return false;
    }
    std::unordered_set<u64>* meshes = &jittered_meshes;
    if (PassFrameSwitch()) {
        if (t_meshes.frame != now.frame) {
            t_meshes.keys.clear();
            t_meshes.frame = now.frame;
        }
        meshes = &t_meshes.keys;
    }
    bool on = false;
    if (geometry && !samples_depth) {
        on = true;
        if (depth_write) {
            meshes->insert(mesh_key);
        }
    } else if (mesh_key != 0 && meshes->contains(mesh_key)) {
        on = true; // a redraw of a mesh drawn jittered into this depth takes the same shift (water over its pre-pass)
        c_jittered_meshes.fetch_add(1, std::memory_order_relaxed);
    }
    if (on) {
        jitter = now.jitter;
        c_jittered.fetch_add(1, std::memory_order_relaxed);
    }
    return on;
}

void OpenFrame(CutOf cut_of, u64 frame) {
    RecordedFrame& last = t_frame_recorded;
    if (last.cut_of != nullptr && !last.combined && last.cut_at_open) { // a cut frame without a combine (the AA did not run): the AA's next run still follows the cut
        t_cut_carried = true;
        c_cut_carried.fetch_add(1, std::memory_order_relaxed);
    }
    last = {.cut_of = cut_of, .frame = frame, .combined = false, .cut_at_open = cut_of(frame)};
}

void StartWithoutFrame() {
    c_starts_without_frame.fetch_add(1, std::memory_order_relaxed);
}

bool TakeFrameCut() {
    RecordedFrame& open = t_frame_recorded;
    if (open.cut_of == nullptr) { // a combine on a thread that starts no frames: no frame to take the cut of (counted)
        c_combines_outside_frame.fetch_add(1, std::memory_order_relaxed);
        return std::exchange(t_cut_carried, false);
    }
    if (std::exchange(open.combined, true)) {
        c_second_combines.fetch_add(1, std::memory_order_relaxed); // a second combine in one frame takes the frame's cut too
    }
    const bool cut = open.cut_of(open.frame) || std::exchange(t_cut_carried, false);
    if (cut) {
        c_cut_frames.fetch_add(1, std::memory_order_relaxed);
    }
    return cut;
}

std::array<float, 2> OnCombineQueued() {
    const std::array<float, 2> used = frame_jitter;
    if (CensusOn()) {
        std::scoped_lock lock{census_mutex};
        static u32 frames = 0;
        if (++frames % 300 == 0) {
            std::string line;
            for (const auto& [id, c] : depth_census) {
                line += fmt::format(" [{:#x}: wg {} w {} t {} all {}]", id, c[0], c[1], c[2], c[3]);
            }
            LOG_WARNING(Render_Vulkan, "vkb aa census (300 frames): scene depth {:#x}, running {}:{}", scene_depth_view, Running(), line);
        }
        if (frames % 300 == 0) {
            depth_census.clear();
        }
    }
    if (!PassFrameSwitch()) {
        jittered_meshes.clear();
    }
    ++frame_number; // the render thread's mesh memory starts again at its next draw; a worker's at its next pass of a newer frame
    if (JitterWanted() && Running()) {
        // the Classic Engine's JitterPhases: 8 at native size; issue 188: upscaling, 8 x (output / render)^2 (render width 1280 of 1920: 18)
        u32 phases = 8;
        if (UpscaleNow()) {
            const double ratio = static_cast<double>(Sizes().ow) / Sizes().rw;
            phases = static_cast<u32>(std::clamp(std::ceil(8.0 * ratio * ratio), 8.0, 256.0));
        }
        jitter_index = jitter_index % phases + 1;
        frame_jitter = {Halton(jitter_index, 2) - 0.5f, Halton(jitter_index, 3) - 0.5f};
    } else {
        frame_jitter = {};
    }
    return used;
}

void ReportJitter(nlohmann::json& report) {
    report["jitter"] = JitterWanted();
    report["jittered_draws"] = c_jittered.load();
    report["jittered_mesh_redraws"] = c_jittered_meshes.load();
    report["scene_depth_notes_on_workers"] = c_depth_notes_on_workers.load();
    report["camera_cut"] = {{"cut_frames", c_cut_frames.load()}, {"carried_to_next_combine", c_cut_carried.load()},
                            {"combines_outside_a_frame", c_combines_outside_frame.load()}, {"second_combines_in_a_frame", c_second_combines.load()},
                            {"starts_without_frame_data", c_starts_without_frame.load()}};
    report["mesh_key_index_data"] = MeshKeySwitch(); // issue 54
}

} // namespace Core::Vkb::Aa
