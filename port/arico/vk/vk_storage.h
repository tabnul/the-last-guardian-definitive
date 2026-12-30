// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/device/device_interface.h"
#include "arico/tracker/copy_rules.h"
#include "arico/vk/vk_common.h"

/// What the game's textures, views and memory are on the graphics card. The recording of the draw path (vk_transfer.cpp) asks here and nowhere else.
///
/// Every image keeps one layout for its life (general), so what is handed out here can be used as it is. Nothing here records work, and no lock is held when a function
/// returns: a caller may make a job of the command stream right after it.
namespace Core::Device::Storage {

struct Texture {
    vk::Image image{};
    vk::Format format{};
    Tracker::TextureShape shape;
    bool stencil{}; ///< its depth format has a stencil part
};
[[nodiscard]] bool TextureOf(TextureId id, Texture& out);
/// The texture a view looks at and the part of it that the view shows
[[nodiscard]] bool TextureOf(ViewId id, Texture& out, vk::ImageSubresourceRange& range);

/// Where a range of the game's memory is for the card
struct Memory {
    vk::Buffer buffer{};
    u64 offset{};
    bool own{};     ///< the card can use `buffer`; false: the range is only in the game's memory, which the card never touches itself
    bool passing{}; ///< `buffer` holds it for this use only: never remembered
    u8* game{};     ///< not own: where the processor reads it (Stream::Snapshot and GameRead copy it for the card); `offset` is then the address modulo 256
    u64 landing{};  ///< a landing (vk_landings.h): the job that writes it begins with Landings::Begin
    [[nodiscard]] bool Found() const {
        return buffer || game != nullptr;
    }
};
[[nodiscard]] bool MemoryOf(const MemoryRange& range, Memory& out);
/// The same for a range the card is going to write; always `own`. `partly`: the card may leave some of it as it is.
[[nodiscard]] bool OutputOf(const MemoryRange& range, bool partly, Memory& out);

/// The card writes this range from here on: what the processor sees there is old
void CardWrites(const MemoryRange& range);
/// The top level of `to` gets new contents: those of the top level of `from`, or (`same_picture` false) something else
void TopLevelCopied(TextureId to, TextureId from, bool same_picture);

/// Bytes of one texel; 0 for a compressed format
[[nodiscard]] u32 TexelBytes(vk::Format format);

/// The game deleted this object. Work recorded before the call still finds it: it goes in the order of the work.
void Deleted(u64 id);
/// Once a frame, on the thread that records: what waited for the end of a frame, and the reports
void Tick();

} // namespace Core::Device::Storage
