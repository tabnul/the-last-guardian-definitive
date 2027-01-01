// SPDX-License-Identifier: GPL-2.0-or-later
// Questions the drawing code asks the antialiasing about single draws. The answers come from one object above this layer; without one the game's picture is left as it is.
//
// When to set: as a pass listener is registered (pass_listener.h), so while no work is recorded.
#pragma once

#include <array>
#include <span>

#include "arico/vk/vk_common.h"
#include "base/types.h"

namespace Core::Vk {

/// The pixel shaders' and vertex shaders' numbers the drawing code itself looks at
constexpr u64 SmaaVs = 0x0a449aef;    ///< the vertex shader of the game's own antialiasing
constexpr u64 CombineCs = 0x252f2091; ///< the compute shader that combines the scene with its post-processing: the end of a frame's scene

/// How a draw's samplers are made: the extra mip bias in quarter steps and the anisotropy setting (0: the game's own filter)
struct SamplerLook {
    s32 bias_q = 0;
    u32 aniso = 0;
};
/// The look of one sampler of the draw: a depth compare read gets no extra bias; the anisotropy setting goes on, the one rule (Core::NativeDesc::ForcedAnisotropy)
/// already leaves depth reads out
[[nodiscard]] constexpr SamplerLook ForSampler(SamplerLook look, bool is_depth) noexcept {
    if (is_depth) {
        look.bias_q = 0;
    }
    return look;
}

/// Asked on the thread of the game that draws, in the order of its calls. As every draw asks, the answers must be cheap.
struct SceneRules {
    SceneRules() = default;
    SceneRules(const SceneRules&) = delete;
    SceneRules& operator=(const SceneRules&) = delete;
    virtual ~SceneRules() = default;

    /// An antialiasing of ours is chosen: only then the questions about the picture shift are asked
    virtual bool On() { return false; }
    /// `mrt_mask`: the colour outputs of the pixel shader; 0 for a dispatch
    virtual SamplerLook LookFor([[maybe_unused]] u32 mrt_mask) { return {}; }

    /// Every draw while On(), before the questions below: its pixel shader and the texture of its depth target
    virtual void SeeDraw([[maybe_unused]] u64 ps_hash, [[maybe_unused]] u64 depth) {}
    /// Whether that texture is the depth of the scene
    virtual bool IsSceneDepth([[maybe_unused]] u64 depth) { return false; }
    /// A mesh is known by its index data (else by its counts and its vertex shader)
    virtual bool MeshByIndexData() { return true; }
    /// The sub-pixel shift of the draw. False: it is drawn unshifted. `geometry`: no full-screen quad; `samples_depth`: it draws to the scene depth and reads it too
    virtual bool DrawShift([[maybe_unused]] u64 depth, [[maybe_unused]] bool depth_written, [[maybe_unused]] bool geometry, [[maybe_unused]] bool samples_depth,
                           [[maybe_unused]] u64 mesh, [[maybe_unused]] std::array<float, 2>& shift) {
        return false;
    }

    /// The image that holds the scene's motion, for a feature that must know when it is drawn to; 0: none. These two are asked on the recording threads, for every
    /// render pass that begins.
    virtual u64 MotionImage() { return 0; }
    virtual void OnMotionImageWritten() {}

    /// The game's draw that enlarges its picture, while an upscaler of ours may take it over or frame generation copies from it: it then also uses memory it does not have in its own list
    virtual bool EnlargesInDraw([[maybe_unused]] u64 ps_hash) { return false; }

    /// The game's own antialiasing leaves nothing behind in this frame (noted for a recorded frame; the pass listener does it)
    virtual bool LeavesOutGameSmaa() { return false; }
    /// The draws of the game's own antialiasing are never made with a row, also not alone
    virtual bool GameSmaaWithoutRow() { return true; }
};

/// The full-size picture that takes the place of the game's small one
struct HdrUiTargets {
    vk::Image color_image{};
    vk::ImageView color{};
    vk::Image depth_image{};
    vk::ImageView depth{};
    vk::Extent2D extent{};
};

/// With HDR output the game enlarges its picture in its last pass, after the interface: a feature that enlarges it itself hands the drawing code other images.
/// Asked on the recording threads, but for TakesInterfaceDraw without `count`.
struct HdrPicture {
    HdrPicture() = default;
    HdrPicture(const HdrPicture&) = delete;
    HdrPicture& operator=(const HdrPicture&) = delete;
    virtual ~HdrPicture() = default;

    /// The game draws at a smaller size than the output: OutputPass must be asked
    virtual bool Enlarges() { return false; }
    /// Before the game's HDR output pass. `reads`: the images it reads, each once. True: it must read `enlarged` where it reads `source`
    virtual bool OutputPass(vk::CommandBuffer, [[maybe_unused]] std::span<const vk::Image> reads, [[maybe_unused]] vk::Image& source,
                            [[maybe_unused]] vk::ImageView& enlarged) {
        return false;
    }
    /// Whether a draw into the small float picture is one of the interface, to judge by the width of its viewport. `count`: the draw is being recorded, not only asked about
    virtual bool TakesInterfaceDraw([[maybe_unused]] float width, [[maybe_unused]] bool clip_disabled, [[maybe_unused]] bool count) { return false; }
    /// The targets such a draw goes into instead of `frame` and `depth` (null: it has none). False: it stays where it is
    virtual bool InterfaceTargets(vk::CommandBuffer, [[maybe_unused]] vk::Image frame, [[maybe_unused]] vk::Image depth, [[maybe_unused]] HdrUiTargets& out) { return false; }
};

/// Null: back to the answers above. The object is not owned.
void SetSceneRules(SceneRules* rules);
void SetHdrPicture(HdrPicture* picture);

namespace Detail {
extern SceneRules* scene_rules;
extern HdrPicture* hdr_picture;
}
[[nodiscard]] inline SceneRules& Scene() { return *Detail::scene_rules; }
[[nodiscard]] inline HdrPicture& Hdr() { return *Detail::hdr_picture; }

} // namespace Core::Vk
