// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <span>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "arico/vk/vk_storage.h"

/// The game's textures as images on the card, and the views of them.
///
/// Every image gets its one layout (general) when it is made and keeps it, so nothing here or at a use ever moves a layout. The layout and the first zeros are one job of the
/// command stream, made after the store's lock is released: no function makes a job while it holds the lock.
///
/// The end of an object arrives in two steps: `Ending` at the game's call, `Erase` in the order of the work, after every draw recorded before it.
namespace Core::Device::Images {

/// Makes the image of a texture and gives it the contents the game's memory holds. True also when it exists already.
bool Create(const TextureDescription& texture);
/// Makes a view, and the image when it is not there yet. A view of a buffer needs nothing here (true).
bool CreateView(const ViewDescription& view, const TextureDescription& texture);
void Ending(u64 id);
/// False: no texture or view of ours has this id
bool Erase(u64 id);
/// Once a frame
void Tick();

/// What one image is
struct Facts {
    TextureId id;
    Storage::Texture texture;
    MemoryRange memory; ///< the game's memory of it; `bytes` 0: not known
    bool cube{};
    bool card_writes{}; ///< the game's draws or dispatches can write it
    bool ending{};      ///< the game has deleted it
};
[[nodiscard]] bool Of(TextureId id, Facts& out);
[[nodiscard]] bool Of(ViewId id, Facts& out, vk::ImageSubresourceRange& range);
[[nodiscard]] bool OfHandle(vk::Image image, Facts& out);
/// The textures the game fills in [address, address + bytes): not the ones the card writes, whose contents are ours alone
/// (but a light grid whose memory starts at `address`), and not depth
[[nodiscard]] std::vector<Facts> FilledFrom(const MemoryRange& memory);
[[nodiscard]] std::vector<TextureId> Volumes();

/// The view for a shader that declares it as `shape` (made at the first use when it differs from the game's), or our own picture in place of it. Answers are remembered per
/// thread. False: there is no such view, or it cannot be shown that way.
[[nodiscard]] bool Shown(ViewId id, vk::ImageViewType shape, vk::ImageView& out, vk::Image* image = nullptr);

/// The view as a target of a pass, in `format` when that is given (its texels must have the same size)
struct Target {
    vk::ImageView view{};
    vk::Extent2D extent{}; ///< of the view's mip
    u32 layers{};
    bool stencil{};
    vk::Image image{};
};
[[nodiscard]] bool AsTarget(ViewId id, vk::Format format, Target& out);

/// The target at a display address; its texture is remembered as the one on the screen
[[nodiscard]] bool OnDisplay(u64 address, Facts& out);
[[nodiscard]] vk::Format FormatOf(ViewId id);

/// These go up whenever an earlier answer for a view may have become wrong. `PictureEpoch` counts only our own pictures; `ViewEpoch` counts those too.
[[nodiscard]] u64 ViewEpoch() noexcept;
[[nodiscard]] u64 PictureEpoch() noexcept;

/// The top level of a texture has new contents: from the game's memory, or `file` when they came straight from a file. Our own pictures go by them.
void NewContents(TextureId id, std::span<const u8> file);
/// The same after a copy between textures: which of the source's own-picture keys the destination takes over
enum class Carried : u8 { None, Button, All };
void TopLevelCopied(TextureId to, TextureId from, Carried carried);

[[nodiscard]] std::string Describe(ViewId id);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Device::Images
