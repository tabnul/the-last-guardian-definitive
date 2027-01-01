// SPDX-License-Identifier: GPL-2.0-or-later
// Plug-in point for features that act around single draws and dispatches of the game (upscaling, frame generation): they register here, and the code that records the
// game's work calls them without knowing them.
//
// When to register: Register and Unregister only while no work is recorded, so before the Vulkan context is made (RegisterRenderFeatures, app/tlggpu.cpp) or after
// the last work is done. The recording threads start at the first piece of work, later than that, so they see the finished list and it needs no lock.
//
// Which thread calls:
// - OnQueueDispatch: the thread of the game that makes the dispatch, in the order of its calls. Nothing is recorded yet.
// - WantsDraw: that thread when the draw is made. SeesDraw: the thread that records it.
// - All others: the thread that records the command buffer `cmd`. Up to four recording threads and their helpers work at the same time, each on its own command buffer:
//   one listener can be called from several threads at once, and a later frame's work before an earlier one's. Within one command buffer calls come in the game's order.
//   A listener guards what it keeps between calls itself.
//
// Every listener is called, in the order of the list, also after one has answered true: a listener that replaces a draw cannot hide it from one that only watches.
#pragma once

#include <array>
#include <memory>
#include <span>

#include "arico/vk/vk_common.h"
#include "base/types.h"

namespace Core::Vk {

/// One draw. Valid during the call only.
struct PassContext {
    vk::CommandBuffer cmd;
    u64 vs_hash{}, ps_hash{};
    vk::Extent2D extent;                          ///< of the draw's render pass; from OnDrawInPass on: of the pass that is really open
    std::span<const vk::Image> color_attachments; ///< as the game bound them; the place in the list is the target's number (null: that target is not drawn to)
    vk::Image depth_image;                        ///< null: none
    std::span<const vk::Image> sampled_images;    ///< the colour images the draw reads, each once
};

/// What a dispatch takes along from the moment the game makes it to the moment it is recorded
struct DispatchNotes {
    std::array<float, 2> jitter{}; ///< the sub-pixel shift this frame's scene was drawn with
    bool camera_cut{};
    bool more_work{}; ///< a listener records work of its own in front of this dispatch, with memory the dispatch does not have in its own list: the lanes on the card must know
    u64 queued_ns{}; ///< when the game queued it (steady clock): the game's own frame time, whichever thread records the dispatch and when
    std::shared_ptr<const void> fg_camera; ///< the frame's camera for frame generation: the type is the feature's own, the dispatch keeps it alive
};

struct PassListener {
    const char* const name; ///< unique
    const int order;        ///< lower comes first; equal: by name

    PassListener(const char* name_, int order_) : name{name_}, order{order_} {}
    PassListener(const PassListener&) = delete;
    PassListener& operator=(const PassListener&) = delete;
    virtual ~PassListener() = default;

    /// Whether the three draw callbacks must see the draws of these shaders. Such a draw is recorded by itself instead of in a batch, which costs time: name only the few
    /// shaders the feature needs. The callbacks also see the draws another listener asked for, so they look at the hashes too.
    virtual bool WantsDraw([[maybe_unused]] u64 vs_hash, [[maybe_unused]] u64 ps_hash) { return false; }
    /// Whether the callbacks see a draw of these shaders that is recorded by itself for another reason. That costs no batch, so a feature can name more shaders here.
    virtual bool SeesDraw(u64 vs_hash, u64 ps_hash) { return WantsDraw(vs_hash, ps_hash); }
    /// Before the draw's render pass begins; what the draw reads is ready to be read. The pass of the draw before it can still be open: a listener that records commands
    /// which may not stand in a pass ends it first (Stream::BreakPass). True: the draw is left out, with its pass.
    virtual bool OnBeforeDraw(const PassContext&) { return false; }
    /// Inside the draw's render pass, in place for the draw command itself. True: the draw command is left out, and what the listener recorded stands in its place.
    virtual bool OnDrawInPass(const PassContext&) { return false; }
    /// After the draw, or after what took its place. The render pass can still be open. Not called for a draw that could not be made.
    virtual void OnAfterDraw(const PassContext&) {}
    // The draw callbacks leave the graphics state of `cmd` as it was (pipeline, dynamic settings, vertex and index buffers, descriptor sets): the next draw sets only what
    // differs from the one before. Compute state is free.

    /// The game makes a dispatch: the place to note, once per frame and in the game's order, what OnBeforeDispatch needs later
    virtual void OnQueueDispatch([[maybe_unused]] u64 cs_hash, DispatchNotes&) {}
    /// The dispatch is about to be recorded: outside a render pass, before the barriers for what it reads. So a listener may still write that. It records only when it set
    /// `more_work` as the game made the dispatch.
    virtual void OnBeforeDispatch(vk::CommandBuffer, [[maybe_unused]] u64 cs_hash, const DispatchNotes&) {}
};

/// False: a listener of that name is there already
[[nodiscard]] bool Register(PassListener& listener);
void Unregister(PassListener& listener);

namespace Detail {
extern bool any_pass_listener;
}
/// The test in front of every call below: without a listener a draw or dispatch costs this one branch
[[nodiscard]] inline bool AnyPassListener() { return Detail::any_pass_listener; }

/// These call all listeners. A bool: true when any of them said so.
[[nodiscard]] bool WantsDraw(u64 vs_hash, u64 ps_hash);
[[nodiscard]] bool SeesDraw(u64 vs_hash, u64 ps_hash);
[[nodiscard]] bool BeforeDraw(const PassContext& context);
[[nodiscard]] bool DrawInPass(const PassContext& context);
void AfterDraw(const PassContext& context);
void QueueDispatch(u64 cs_hash, DispatchNotes& notes);
void BeforeDispatch(vk::CommandBuffer cmd, u64 cs_hash, const DispatchNotes& notes);

} // namespace Core::Vk
