// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/output/aa_hooks.h"

#include <algorithm>
#include <chrono>

#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

#include "arico/output/native_vkb_aa.h"
#include "arico/output/native_vkb_dlss_glue.h"
#include "arico/output/native_vkb_postfx.h"
#include "arico/vk/feature_calls.h"
#include "arico/vk/pass_listener.h"
#include "arico/vk/scene_rules.h"

namespace Core::Output {

namespace {

namespace Aa = Vkb::Aa;
using boost::container::small_vector;

/// The game's last quad, while an upscaler of ours may take it over or frame generation copies from it
bool WorksInLastQuad(u64 ps_hash) {
    return ps_hash == Aa::UpscalePs && (Aa::UpscaleSession() || Vkb::DlssGlue::FgWanted());
}

struct AaListener final : Vk::PassListener {
    AaListener() : PassListener{"Antialiasing", 0} {}

    bool WantsDraw(u64 vs_hash, u64 ps_hash) override {
        return vs_hash == Aa::SmaaVs || ps_hash == Aa::MotionPassPs || WorksInLastQuad(ps_hash);
    }
    /// The game's final quad also gives frame generation its picture without interface, so it is looked at whenever it is recorded by itself
    bool SeesDraw(u64 vs_hash, u64 ps_hash) override { return vs_hash == Aa::SmaaVs || ps_hash == Aa::MotionPassPs || ps_hash == Aa::UpscalePs; }

    bool OnBeforeDraw(const Vk::PassContext& draw) override {
        if (draw.ps_hash == Aa::MotionPassPs) {
            if (Aa::FgInputsWanted()) {
                NoteMotionPass(draw);
            }
            return false;
        }
        return draw.ps_hash == Aa::UpscalePs && OneColor(draw) && Aa::UpscaleSession() && Upscale(draw);
    }
    /// While the game's own antialiasing is off its passes leave nothing behind
    bool OnDrawInPass(const Vk::PassContext& draw) override {
        if (draw.vs_hash != Aa::SmaaVs || !Aa::ClearGameSmaa()) {
            return false;
        }
        const vk::ClearAttachment clear{.aspectMask = vk::ImageAspectFlagBits::eColor, .colorAttachment = 0, .clearValue = {}};
        draw.cmd.clearAttachments(clear, vk::ClearRect{.rect = {{0, 0}, draw.extent}, .baseArrayLayer = 0, .layerCount = 1});
        return true;
    }
    /// The finished picture, before the menus are drawn over it
    void OnAfterDraw(const Vk::PassContext& draw) override {
        if (draw.ps_hash == Aa::UpscalePs && OneColor(draw)) {
            Aa::NoteFinalQuad(draw.cmd, draw.color_attachments[0]);
        }
    }

    void OnQueueDispatch(u64 cs_hash, Vk::DispatchNotes& notes) override {
        if (cs_hash != Aa::CombineCs) {
            return;
        }
        Aa::FollowMenu(); // the player's choice of antialiasing, taken at one place of the frame
        notes.more_work = Aa::FgInputsWanted() || Aa::SwitchDue();
        if (Aa::On()) {
            notes.jitter = Aa::OnCombineQueued();
        }
        if (Aa::FgInputsWanted()) {
            notes.queued_ns = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
            notes.camera_cut = Aa::TakeFrameCut();
            notes.fg_camera = Vkb::FgCamera::Take(notes.camera_cut);
        }
    }
    /// Our own antialiasing writes the scene colour the combine reads
    void OnBeforeDispatch(vk::CommandBuffer cmd, u64 cs_hash, const Vk::DispatchNotes& notes) override {
        if (cs_hash == Aa::CombineCs && notes.more_work) {
            Aa::BeforeCombine(cmd, notes.jitter, notes.camera_cut, std::static_pointer_cast<const Vkb::FgCamera::Frame>(notes.fg_camera), notes.queued_ns);
        }
    }

private:
    static bool OneColor(const Vk::PassContext& draw) { return draw.color_attachments.size() == 1 && draw.color_attachments[0]; }

    static void NoteMotionPass(const Vk::PassContext& draw) {
        small_vector<vk::Image, 9> attachments;
        std::ranges::copy_if(draw.color_attachments, std::back_inserter(attachments), [](vk::Image image) { return static_cast<bool>(image); });
        if (draw.depth_image) {
            attachments.push_back(draw.depth_image);
        }
        Aa::NoteMotionPass({attachments.data(), attachments.size()}, static_cast<u32>(draw.color_attachments.size()), static_cast<bool>(draw.depth_image));
    }
    /// The game enlarges its picture with one quad: with a smaller render size our upscaler does that instead
    static bool Upscale(const Vk::PassContext& draw) {
        const vk::Image target = draw.color_attachments[0];
        small_vector<vk::Image, 4> reads;
        std::ranges::copy_if(draw.sampled_images, std::back_inserter(reads), [&](vk::Image image) { return image != target; });
        return Aa::RunUpscale(draw.cmd, {reads.data(), reads.size()}, target);
    }
};

struct AaRules final : Vk::SceneRules {
    bool On() override { return Aa::On(); }
    Vk::SamplerLook LookFor(u32 mrt_mask) override { return Aa::LookFor(mrt_mask); }
    void SeeDraw(u64 ps_hash, u64 depth) override {
        if (ps_hash == Aa::MotionPassPs) {
            Aa::NoteSceneDepth(depth);
        }
    }
    bool IsSceneDepth(u64 depth) override { return Aa::IsSceneDepth(depth); }
    bool MeshByIndexData() override { return Aa::MeshKeySwitch(); }
    bool DrawShift(u64 depth, bool depth_written, bool geometry, bool samples_depth, u64 mesh, std::array<float, 2>& shift) override {
        return Aa::DrawJitter(depth, depth_written, geometry, samples_depth, mesh, shift);
    }
    u64 MotionImage() override { return Aa::MotionImageHandle(); }
    void OnMotionImageWritten() override { Aa::NoteMotionWritten(); }
    bool EnlargesInDraw(u64 ps_hash) override { return WorksInLastQuad(ps_hash); }
    bool LeavesOutGameSmaa() override { return Aa::GameSmaaLeftOut(); }
    bool GameSmaaWithoutRow() override { return Aa::SmaaRowOffSwitch(); }
};

struct AaHdrPicture final : Vk::HdrPicture {
    bool Enlarges() override { return Aa::UpscaleSession(); }
    bool OutputPass(vk::CommandBuffer cmd, std::span<const vk::Image> reads, vk::Image& source, vk::ImageView& enlarged) override {
        const bool done = !reads.empty() && Aa::RunUpscaleHdr(cmd, reads, source, enlarged);
        Aa::HdrOutputPassRecorded();
        return done;
    }
    bool TakesInterfaceDraw(float width, bool clip_disabled, bool count) override { return Aa::HdrUiDraw(width, clip_disabled, count); }
    bool InterfaceTargets(vk::CommandBuffer cmd, vk::Image frame, vk::Image depth, Vk::HdrUiTargets& out) override { return Aa::HdrUiTarget(cmd, frame, depth, out); }
};

Vk::StartCall start{"Antialiasing", 0, &Aa::Init};
Vk::ReportPart aa_report{"aa", 0, &Aa::Report}, filter_report{"postfx", 10, &Vkb::PostFx::Report};

} // namespace

Vk::StartCall& AntialiasingStart() { return start; }
std::array<Vk::ReportPart*, 2> ReportParts() { return {&aa_report, &filter_report}; }

Vk::PassListener& AntialiasingListener() {
    static AaListener listener;
    return listener;
}

Vk::SceneRules& AntialiasingRules() {
    static AaRules rules;
    return rules;
}

Vk::HdrPicture& AntialiasingHdrPicture() {
    static AaHdrPicture picture;
    return picture;
}

} // namespace Core::Output
