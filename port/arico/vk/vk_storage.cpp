// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_storage.h"

#include <atomic>

#include <nlohmann/json.hpp>

#include "arico/diag/native_debug_server.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_upload.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_readback.h"
#include "arico/vk/vk_retire.h"
#include "arico/vk/vk_samplers.h"
#include "arico/vk/vk_texture_formats.h"
#include "arico/vk/vk_landings.h"
#include "arico/vk/vk_writes.h"

namespace Core::Device::Storage {

namespace {

std::atomic<u64> c_deleted_in_order{0};

void Erase(u64 id) {
    if (!Buffers::Erase(id) && Images::Erase(id)) {
        Readback::Forget(TextureId{id});
    }
}

void Publish() {
    static std::atomic<u64> frames{0};
    if ((frames.fetch_add(1, std::memory_order_relaxed) & 63) != 0) {
        return;
    }
    const Retire::Counts retired = Retire::Report();
    nlohmann::json report = nlohmann::json::object();
    report["images"] = Images::Report();
    report["buffers"] = Buffers::Report();
    report["samplers"] = Samplers::Report();
    report["card_memory"] = CardMemory::Report();
    report["results_for_the_game"] = Landings::Report();
    report["readback"] = Readback::Report();
    report["deleted_in_order"] = c_deleted_in_order.load(std::memory_order_relaxed);
    report["retired"] = {{"waiting", retired.waiting}, {"views", retired.views}, {"images", retired.images}, {"buffers", retired.buffers}};
    DebugServer::Publish("device_storage", std::move(report));
    Writes::Publish();
}

} // namespace

bool TextureOf(TextureId id, Texture& out) {
    Images::Facts facts;
    if (!Images::Of(id, facts)) {
        return false;
    }
    out = facts.texture;
    return true;
}

bool TextureOf(ViewId id, Texture& out, vk::ImageSubresourceRange& range) {
    Images::Facts facts;
    if (!Images::Of(id, facts, range)) {
        return false;
    }
    out = facts.texture;
    return true;
}

bool MemoryOf(const MemoryRange& range, Memory& out) {
    return Buffers::FindOnce(range, out);
}

bool OutputOf(const MemoryRange& range, bool partly, Memory& out) {
    return Buffers::FindOutput(range, partly, out);
}

void CardWrites(const MemoryRange& range) {
    Buffers::CardWrote(range);
}

void TopLevelCopied(TextureId to, TextureId from, bool same_picture) {
    Images::TopLevelCopied(to, from, same_picture ? Images::Carried::All : Images::Carried::None);
}

u32 TexelBytes(vk::Format format) {
    return Formats::TexelBytes(format);
}

void Deleted(u64 id) {
    if (!CardMemory::IsOpen()) {
        return;
    }
    if (!Vkb::Stream::RecorderOn()) {
        Erase(id);
        return;
    }
    // The game frees the memory after this call and can read the next texture's file into it before the erase below has its turn: from here on the memory is no longer this
    // texture's, so that file does not end up in it.
    Images::Ending(id);
    c_deleted_in_order.fetch_add(1, std::memory_order_relaxed);
    Vkb::Stream::DeferUnlocked([id](vk::CommandBuffer) { Erase(id); });
}

void Tick() {
    if (!CardMemory::IsOpen()) {
        return;
    }
    Retire::Tick();
    Images::Tick();
    Buffers::Tick();
    Landings::Tick();
    Vkb::Upload::Submit();
    Publish();
}

} // namespace Core::Device::Storage
