// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_writes.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/diag/switch_reader.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/diag/native_debug_server.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_upload.h"
#include "arico/tracker/changed_pages.h"
#include "arico/tracker/copy_rules.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_texture_formats.h"

namespace Core::Device::Writes {

namespace {

namespace Stream = Core::Vkb::Stream;
using Stream::Work;
using Tracker::Extent;
using Kind = Tracker::TextureShape::Kind;

std::atomic<u64> by_writer[static_cast<u32>(Writer::Count)];
std::atomic<u64> copies{0}, copy_bytes{0}, no_source{0}, compared{0}, compared_bytes{0}, changed_bytes{0}, texture_changes{0}, texture_files{0}, texture_by_hand{0}, no_texture{0},
    phantom_refused{0}, rows_taken{0}, rows_refused{0}, files{0}, file_textures{0}, file_buffers{0}, texture_moves{0}, texture_moves_refused{0}, memory_moves{0},
    memory_moves_on_card{0};
void Count(std::atomic<u64>& counter, u64 n = 1) {
    counter.fetch_add(n, std::memory_order_relaxed);
}

void RecordCopy(vk::CommandBuffer cmd, vk::Buffer from, u64 from_offset, vk::Buffer to, u64 to_offset, u64 bytes) {
    if (Stream::HoistCopy(from, from_offset, to, to_offset, bytes)) {
        return; // nothing in this command buffer used the buffer yet: the copy runs in front of it
    }
    Stream::Hazard(cmd, {Stream::BufferUse(from, from_offset, bytes, false), Stream::BufferUse(to, to_offset, bytes, true)});
    cmd.copyBuffer(from, to, vk::BufferCopy{from_offset, to_offset, bytes});
}
/// From the game's memory into the card's copy of it
void CopyToCard(const Buffers::Part& part) {
    const Storage::Memory from = CardMemory::GameMemory(part.memory.address, part.memory.bytes);
    if (!from.Found()) {
        Count(no_source);
        return;
    }
    Count(copies);
    Count(copy_bytes, part.memory.bytes);
    Stream::NoteBytes(Work::UploadCpuWritten, part.memory.bytes);
    std::vector<Stream::Use> uses{Stream::BufferUse(part.buffer, part.offset, part.memory.bytes, true)};
    if (from.game == nullptr) { // (else the processor copies it: no buffer of the card)
        uses.push_back(Stream::BufferUse(from.buffer, from.offset, part.memory.bytes, false));
    }
    Stream::DeferCopy(Work::UploadCpuWritten, Stream::BufferUse(part.buffer, 0, 0, true).handle, std::move(uses),
                  [from = Storage::Memory{from}, to = part.buffer, offset = part.offset, bytes = part.memory.bytes](vk::CommandBuffer cmd) mutable {
                      if (Buffers::ForReading(from, bytes)) {
                          RecordCopy(cmd, from.buffer, from.offset, to, offset, bytes);
                      }
                  });
}

/// Copies the part of a large buffer that changed since its last map. The comparison runs when the work is prepared, away from the game's thread.
struct ChangedCopy final : Stream::Job {
    ChangedCopy(const Buffers::Part& part_, const Storage::Memory& from_) : part(part_), from(from_) {
        work = Work::UploadCpuWritten;
    }
    void Prepare() override {
        if (prepared) {
            return;
        }
        prepared = true;
        static std::mutex mutex;
        static std::unordered_map<u64, std::vector<u8>> before; // what each of them held, by the start of its memory
        const std::scoped_lock lock{mutex};
        runs = Tracker::ChangedPages(before[part.memory.address], from.game != nullptr ? from.game : reinterpret_cast<const u8*>(part.memory.address), part.memory.bytes);
        Count(compared);
        Count(compared_bytes, part.memory.bytes);
        for (const Tracker::ByteRun& run : runs) {
            Count(changed_bytes, run.bytes);
        }
    }
    bool Says(std::vector<Stream::Use>& out) const override {
        for (const Tracker::ByteRun& run : runs) {
            out.push_back(Stream::BufferUse(part.buffer, part.offset + run.offset, run.bytes, true));
            if (from.game == nullptr) {
                out.push_back(Stream::BufferUse(from.buffer, from.offset + run.offset, run.bytes, false));
            }
        }
        return prepared;
    }
    void Run(vk::CommandBuffer cmd) override {
        Prepare(); // with one recording thread there is no preparation
        for (const Tracker::ByteRun& run : runs) {
            Storage::Memory piece = from;
            piece.offset += run.offset;
            piece.game = from.game != nullptr ? from.game + run.offset : nullptr;
            if (!Buffers::ForReading(piece, run.bytes)) {
                continue;
            }
            Stream::Hazard(cmd, {Stream::BufferUse(piece.buffer, piece.offset, run.bytes, false), Stream::BufferUse(part.buffer, part.offset + run.offset, run.bytes, true)});
            cmd.copyBuffer(piece.buffer, part.buffer, vk::BufferCopy{piece.offset, part.offset + run.offset, run.bytes});
        }
    }
    Buffers::Part part;
    Storage::Memory from;
    std::vector<Tracker::ByteRun> runs;
    bool prepared{};
};
u64 LeastToCompare() {
    static const u64 bytes = Diag::IsSet("TLG_VKB_CHANGED_MIN") ? Diag::U64("TLG_VKB_CHANGED_MIN", 1 << 20) : 1 << 20;
    return bytes;
}

} // namespace

void Buffer(const MemoryRange& range, Writer writer) {
    if (range.bytes == 0) {
        return;
    }
    Count(by_writer[static_cast<u32>(writer) < static_cast<u32>(Writer::Count) ? static_cast<u32>(writer) : 0]);
    if (Buffers::Part part; Buffers::ProcessorWrote(range, part)) {
        CopyToCard(part);
    }
}

void Unmapped(const MemoryRange& range) {
    if (range.bytes >= LeastToCompare() && !Buffers::HasCopy(range)) {
        const std::vector<Buffers::Part> owned = Buffers::Owned(range);
        if (owned.size() == 1 && owned[0].memory == range) {
            if (const Storage::Memory from = CardMemory::GameMemory(range.address, range.bytes); from.Found()) {
                Stream::NoteBytes(Work::UploadCpuWritten, 0);
                Stream::Enqueue(std::make_unique<ChangedCopy>(owned[0], from));
                return;
            }
        }
    }
    Buffer(range, Writer::Game);
}

bool TextureChanged(TextureId id, u32 subresource, std::span<const u8> file) {
    Images::Facts texture;
    if (!Images::Of(id, texture) || texture.texture.shape.depth_target) {
        Count(no_texture);
        return false;
    }
    Count(texture_changes);
    const auto refused = [&](const char* why) {
        Count(phantom_refused);
        A18::CountGuestReadRefused(fmt::format("texture {:#x}: {}", id.value, why));
        return false;
    };
    // a file texture without memory of the game: only the file itself has the contents
    const bool no_memory = A18::IsPhantom(texture.memory.address);
    if (no_memory && file.empty()) {
        return refused("contents changed without data");
    }
    const auto& [image, format, shape, stencil] = texture.texture;
    const bool top_level = subresource == AllSubresources || subresource == 0;
    if (Stream::Ready()) {
        std::span<const u8> used = file;
        bool done = Vkb::Upload::TextureContentsInStream(id.value, image, format, shape.mips, shape.layers, subresource, file);
        if (!done && !file.empty() && !no_memory) {
            used = {};
            done = Vkb::Upload::TextureContentsInStream(id.value, image, format, shape.mips, shape.layers, subresource);
        }
        if (done) {
            Count(texture_files, used.empty() ? 0 : 1);
            if (top_level) {
                Images::NewContents(id, used);
            }
            return true;
        }
    }
    if (no_memory) {
        return refused("its file could not be read as this texture");
    }
    Count(texture_by_hand);
    const bool done = Vkb::Upload::TextureContents(id.value, image, format, shape.mips, shape.layers, vk::ImageLayout::eGeneral, subresource);
    if (top_level) {
        Images::NewContents(id, {});
    }
    return done;
}

Result TextureRows(TextureId id, u32 subresource, const TextureData& data) {
    Storage::Texture texture;
    const auto refuse = [] {
        Count(rows_refused);
        return Result::Failed;
    };
    if (data.data == nullptr || !Storage::TextureOf(id, texture) || texture.shape.depth_target || !Stream::Ready()) {
        return refuse();
    }
    const Tracker::Subresource part = Tracker::SubresourceAt(texture.shape, subresource);
    const bool volume = texture.shape.kind == Kind::Volume;
    if (!Tracker::Has(texture.shape, part)) {
        return refuse();
    }
    const Extent extent = texture.shape.At(part.mip);
    const Formats::Block block = Formats::BlockOf(texture.format);
    const Tracker::RowLayout layout = Tracker::LayoutOf({data.row_bytes, data.slice_bytes}, extent, volume, block.bytes, block.width, block.height);
    // a texture we made in another size than the game's cannot take the game's rows (`data` has the size of mip 0, whichever mip is written)
    const Extent whole = texture.shape.At(0);
    if (layout.bytes == 0 || data.width != whole.width || data.height != whole.height) {
        return refuse();
    }
    const Stream::Slice slice = Stream::HostRing(layout.bytes, 256);
    if (slice.data == nullptr) {
        return refuse();
    }
    std::memcpy(slice.data, data.data, layout.bytes);
    const vk::BufferImageCopy copy{.bufferOffset = slice.offset,
                                   .bufferRowLength = layout.row_texels,
                                   .bufferImageHeight = layout.slice_rows,
                                   .imageSubresource = {vk::ImageAspectFlagBits::eColor, part.mip, volume ? 0u : part.layer, 1},
                                   .imageExtent = {extent.width, extent.height, extent.depth}};
    Stream::NoteBytes(Work::Copy, layout.bytes);
    Stream::DeferSaid(Work::Copy, {Stream::ImageUse(texture.image, true)}, [rows = slice.buffer, to = texture.image, copy](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(to, true)});
        cmd.copyBufferToImage(rows, to, vk::ImageLayout::eGeneral, copy);
    });
    Count(rows_taken);
    return Result::Done;
}

void FileLoaded(const MemoryRange& range, bool texture_file, const u8* data) {
    if (range.bytes == 0) {
        return;
    }
    Count(files);
    const std::span<const u8> bytes{data != nullptr ? data : reinterpret_cast<const u8*>(range.address), range.bytes};
    const bool no_memory = A18::IsPhantom(range.address);
    for (const Images::Facts& t : Images::FilledFrom(range)) {
        const Kind kind = t.texture.shape.kind;
        const bool phantom = A18::IsPhantom(t.memory.address);
        const bool whole = texture_file && t.memory.address == range.address && t.memory.bytes <= range.bytes && (kind == Kind::Flat || (kind == Kind::Volume && phantom)) &&
                           (t.texture.shape.layers == 1 || phantom);
        if (phantom) {
            A18::CountUpload(whole);
            if (!whole) {
                continue; // a part of a file, and no memory where the parts come together
            }
        }
        (void)TextureChanged(t.id, AllSubresources, whole ? bytes : std::span<const u8>{});
        Count(file_textures);
    }
    if (no_memory) {
        if (data == nullptr) {
            return;
        }
        const std::vector<Buffers::Part> parts = Buffers::Owned(range);
        for (const Buffers::Part& part : parts) {
            const bool done = Vkb::Upload::BufferBytesInStream(part.buffer, part.offset, bytes.subspan(part.memory.address - range.address, part.memory.bytes));
            A18::CountBufferLoad(part.memory.bytes, done);
            Count(file_buffers);
        }
        if (parts.empty()) {
            A18::CountBufferLoad(0, false);
        }
        return;
    }
    for (const Buffers::Part& part : Buffers::Copies(range)) {
        CopyToCard(part);
        Count(file_buffers);
    }
}

Result TextureMoved(TextureId to_id, TextureId from_id, u32 first_mip) {
    Storage::Texture to, from;
    const auto refuse = [] {
        Count(texture_moves_refused);
        return Result::Failed;
    };
    if (!to_id || to_id == from_id || !Storage::TextureOf(to_id, to) || !Storage::TextureOf(from_id, from) || to.image == from.image) {
        return refuse();
    }
    const Formats::Block block = Formats::BlockOf(to.format);
    if (to.shape.depth_target != from.shape.depth_target || to.shape.kind != from.shape.kind || block != Formats::BlockOf(from.format)) {
        return refuse();
    }
    const vk::ImageAspectFlags aspect = !to.shape.depth_target      ? vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor}
                                        : to.stencil && from.stencil ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                                                                     : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth};
    const u32 layers = to.shape.kind == Kind::Volume ? 1 : std::min(to.shape.layers, from.shape.layers);
    std::vector<vk::ImageCopy> regions;
    u64 bytes = 0;
    for (u32 mip = 0; mip < to.shape.mips && mip + first_mip < from.shape.mips; ++mip) {
        const Extent a = to.shape.At(mip), b = from.shape.At(mip + first_mip);
        vk::Extent3D common{std::min(a.width, b.width), std::min(a.height, b.height), std::min(a.depth, b.depth)};
        if (a != b) {
            common.width = Tracker::InWholeBlocks(common.width, a.width, b.width, block.width);
            common.height = Tracker::InWholeBlocks(common.height, a.height, b.height, block.height);
        }
        if (common.width == 0 || common.height == 0) {
            continue;
        }
        regions.push_back({.srcSubresource = {aspect, mip + first_mip, 0, layers}, .dstSubresource = {aspect, mip, 0, layers}, .extent = common});
        bytes += u64{common.width} * common.height * common.depth * layers * block.bytes / (block.width * block.height);
    }
    if (regions.empty()) {
        return refuse();
    }
    // our own pictures go by the top level: a picture of the whole texture only fits when the size is the same
    const bool same_top = first_mip == 0;
    Images::TopLevelCopied(to_id, from_id, !same_top ? Images::Carried::None : to.shape.At(0) == from.shape.At(0) ? Images::Carried::All : Images::Carried::Button);
    Stream::NoteBytes(Work::Copy, bytes);
    Stream::DeferSaid(Work::Copy, {Stream::ImageUse(from.image, false), Stream::ImageUse(to.image, true)}, [from = from.image, to = to.image, regions = std::move(regions)](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(from, false), Stream::ImageUse(to, true)});
        cmd.copyImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, regions);
    }, aspect != vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor}); // (no compute queue can copy depth)
    Count(texture_moves);
    return Result::Done;
}

bool MoveNow(u64 destination, u64 source, u64 bytes) {
    if (bytes == 0 || Tracker::Overlap(destination, bytes, source, bytes)) {
        return false;
    }
    if (Buffers::NewerOnCard({source, bytes})) {
        Count(memory_moves_on_card);
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(destination), reinterpret_cast<const void*>(source), bytes);
    Count(memory_moves);
    Buffer({destination, bytes}, Writer::Game);
    return true;
}

u32 VolumesAgain() {
    u32 n = 0;
    for (const TextureId id : Images::Volumes()) {
        n += TextureChanged(id, AllSubresources, {}) ? 1 : 0;
    }
    return n;
}

u64 RowsRefused() noexcept { return rows_refused.load(std::memory_order_relaxed); }
u64 MovesRefused() noexcept { return texture_moves_refused.load(std::memory_order_relaxed); }

void Publish() {
    constexpr const char* writers[] = {"game", "loader", "skinning", "light", "scene_slot", "frame_start"};
    static_assert(std::size(writers) == static_cast<u32>(Writer::Count));
    nlohmann::json report{{"copies", copies.load()}, {"copies_mb", copy_bytes.load() >> 20}, {"no_source", no_source.load()},
                          {"large_buffers_compared", compared.load()}, {"compared_mb", compared_bytes.load() >> 20}, {"changed_mb", changed_bytes.load() >> 20},
                          {"textures", texture_changes.load()}, {"textures_from_file", texture_files.load()}, {"textures_outside_the_stream", texture_by_hand.load()},
                          {"unknown_texture", no_texture.load()}, {"texture_without_memory_refused", phantom_refused.load()}, {"texture_rows", rows_taken.load()},
                          {"texture_rows_refused", rows_refused.load()}, {"files", files.load()}, {"file_textures", file_textures.load()}, {"file_buffers", file_buffers.load()},
                          {"texture_moves", texture_moves.load()}, {"texture_moves_refused", texture_moves_refused.load()}, {"memory_moves", memory_moves.load()},
                          {"memory_moves_left_to_the_card", memory_moves_on_card.load()}};
    nlohmann::json& by = report["buffer_writes_by"] = nlohmann::json::object();
    for (u32 i = 0; i < std::size(writers); ++i) {
        by[writers[i]] = by_writer[i].load(std::memory_order_relaxed);
    }
    DebugServer::Publish("device_writes", std::move(report));
}

} // namespace Core::Device::Writes
