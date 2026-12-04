// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace VkbVulkan {
class Instance;
}

/// Shadow resolution (Settings shadow_scale 1 / 2 / 4, the menu's "Shadow resolution") in the new engine, the normal renderer's way
/// (vk_scene_resolution.cpp SceneTargets::Upscale and its users): the game keeps its 2048 shadow maps and everything it computes from that size; the
/// maps themselves get a second, bigger image (a proxy, `scale` times the size):
///  - one rule picks the maps: depth, 2D, 2048 x 2048, up to 8 layers, one level, one sample (the normal renderer's Upscale);
///  - a pass that draws into such a map with depth only draws into its proxy, viewport, scissor and the screen-space transform scaled (native_vkb_graphics.cpp);
///  - a shader that reads the map by plain normalized sampling reads the proxy; one that reads texels or asks the size (the recompiler's `needs_native`)
///    reads the game's 2048 image, kept equal to a nearest shrink of the proxy (a resolve after each proxy pass once the map has such a reader);
///  - every other write of the 2048 image (a pass with colour targets, a copy into it) is copied up into the proxy after it (a fill), a clear clears both.
/// The shrink and the copy up are blits where the depth format can be blitted (asked once at start), else a small shader draw (depth_resample.frag, the
/// normal renderer's second path). Switch TLG_VKB_SHADOW_SCALE=0: no proxies, the setting is ignored (the old behaviour). Counts in /stats vkb.shadow_scale.
namespace Core::Vkb::ShadowProxy {

struct Proxy;

void Init(const VkbVulkan::Instance& instance);
/// The scale of this session (1, 2 or 4): the setting as it is when the game makes its first shadow map; 1 with the switch off. Proxies are made only
/// with their maps, so a new setting applies at the next start (the menu counts it among the changes for "Apply and restart": NeedsRestart)
[[nodiscard]] u32 Wanted();
/// The setting differs from the scale of this session
[[nodiscard]] bool NeedsRestart();
/// Whether the switch lets the setting through (the menu row is usable)
[[nodiscard]] bool SwitchOn();
/// The normal renderer's rule (SceneTargets::Upscale): a map that may get a proxy (any scale)
[[nodiscard]] bool Eligible(bool is_depth, bool is_2d, u32 width, u32 height, u32 mips, u32 layers, u32 samples);
/// A proxy of `native` (`scale` times its size; its views made at their first use). Null: refused (counted, the map stays at its size). No job is made here.
[[nodiscard]] std::shared_ptr<Proxy> Make(vk::Image native, vk::Format format, bool has_stencil, u32 width, u32 height, u32 layers, u32 scale);
[[nodiscard]] vk::Image ImageOf(const Proxy& p);
[[nodiscard]] u32 ScaleOf(const Proxy& p);
/// A view of the proxy with the range and type of one of the game's views (`key` names it: the engine view id and the kind of use), made once
[[nodiscard]] vk::ImageView View(Proxy& p, u64 key, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components, const vk::ImageSubresourceRange& range);
/// A shader (or a pass with colour targets) uses the 2048 image of a map with a proxy. True while no resolve is in the stream yet: the caller queues one in
/// front of that use (and calls MarkResolveQueued after); from then on every proxy pass of the map ends with a resolve
bool NoteNativeRead(Proxy& p);
void MarkResolveQueued(Proxy& p);
[[nodiscard]] bool NativeRead(const Proxy& p);
/// The proxy's first job (init) is in the stream (MarkReady, by the thread that queued it); before that, lookups answer with the 2048 image (counted)
[[nodiscard]] bool Ready(const Proxy& p);
void MarkReady(Proxy& p);
void CountNotReady();

/// Recording (outside a render pass). Each orders itself against all earlier and later work (full barriers: these run a few times a frame).
void RecordInit(vk::CommandBuffer cmd, Proxy& p);    ///< a new proxy: to the general layout, then filled from the 2048 image
void RecordResolve(vk::CommandBuffer cmd, Proxy& p); ///< proxy -> 2048 image (nearest)
void RecordFill(vk::CommandBuffer cmd, Proxy& p);    ///< 2048 image -> proxy (nearest)
/// A render pass into a map with a proxy ended (stream.cpp EndPassLocked): `proxy_pass` it drew into the proxy (a resolve when the map has a native reader), else
/// into the 2048 image (a fill)
void PassEnded(vk::CommandBuffer cmd, Proxy* p, bool proxy_pass);

/// Counters (any thread)
void CountProxyPass();
void CountNativePass();
void CountSample(bool native);
void CountRefused(u32 reason); ///< 0 late-images mode, 1 image failed, 2 no blit and no shader path, 3 a view of the proxy failed (the 2048 image used)
void CountClear();
void CountCopy();
void CountRetired(); ///< a proxy destroyed with its map
nlohmann::json Report();

} // namespace Core::Vkb::ShadowProxy
