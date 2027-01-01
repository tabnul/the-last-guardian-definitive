// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_transfer.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <mutex>
#include <span>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/native_debug_server.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/tracker/copy_rules.h"
#include "arico/vk/shaders/fill_pattern_comp.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_landings.h"
#include "arico/vk/vk_shader_module.h"
#include "arico/vk/vk_storage.h"

namespace Core::Device::Transfer {

namespace {

namespace Stream = Core::Vkb::Stream;
using Stream::Work;
using Tracker::CopyVerdict;
using Tracker::Extent;
using Tracker::Subresource;

constexpr u64 CounterMemoryBytes = 64u << 10;

std::atomic<u64> refused[static_cast<u32>(Refused::Count)];
std::atomic<u64> clears{0}, image_copies{0}, memory_copies{0}, memory_copy_bytes{0}, fills{0}, pattern_dispatches{0}, pattern_doublings{0};

Result Refuse(Refused why) {
    refused[static_cast<u32>(why)].fetch_add(1, std::memory_order_relaxed);
    return Result::Failed;
}
void Count(std::atomic<u64>& counter, u64 n = 1) {
    counter.fetch_add(n, std::memory_order_relaxed);
}

Stream::Use Reads(const Storage::Memory& m, u64 bytes) {
    return Stream::BufferUse(m.buffer, m.offset, bytes, false);
}
Stream::Use Writes(const Storage::Memory& m, u64 bytes) {
    return Stream::BufferUse(m.buffer, m.offset, bytes, true);
}
/// Hands work to the stream that writes `bytes` at `to` and reads `from_bytes` at `from`, and says so (all of a landing is written here, so its beginning reads nothing else).
template <class F>
void Give(Work work, const Storage::Memory& to, u64 bytes, const Storage::Memory* from, u64 from_bytes, F&& f) {
    std::vector<Stream::Use> uses{Writes(to, bytes)};
    if (from != nullptr && from->game == nullptr) { // (else the processor copies it: no buffer of the card)
        uses.push_back(Reads(*from, from_bytes));
    }
    Stream::DeferSaid(work, std::move(uses), std::forward<F>(f));
}
void RecordImageCopy(vk::Image from, vk::Image to, vk::Format format, const vk::ImageCopy& region) {
    Stream::NoteBytes(Work::Copy, u64{region.extent.width} * region.extent.height * region.extent.depth * Storage::TexelBytes(format));
    const bool depth = (region.srcSubresource.aspectMask | region.dstSubresource.aspectMask) != vk::ImageAspectFlagBits::eColor;
    Stream::DeferSaid(Work::Copy, {Stream::ImageUse(from, false), Stream::ImageUse(to, true)}, [from, to, region](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(from, false), Stream::ImageUse(to, true)});
        cmd.copyImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, region);
    }, depth); // (no compute queue can copy depth)
    Count(image_copies);
}

/// The pattern fill's pipeline: destination[i] = pattern[i mod its length]
struct PatternPipeline {
    vk::DescriptorSetLayout set_layout{};
    vk::PipelineLayout layout{};
    vk::Pipeline pipeline{};
};
const PatternPipeline& Pattern() {
    static PatternPipeline p;
    static std::once_flag once;
    std::call_once(once, [] {
        const vk::Device device = Vkb::Device::Instance().GetDevice();
        std::array<vk::DescriptorSetLayoutBinding, 2> bindings;
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        p.set_layout = device.createDescriptorSetLayout({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
        const vk::PushConstantRange constants{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 5 * sizeof(u32)};
        p.layout = device.createPipelineLayout({
            .setLayoutCount = 1, .pSetLayouts = &p.set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &constants}).value;
        const vk::ShaderModule module = Vk::CompileSPV(std::span<const u32>{FILL_PATTERN_COMP}, device);
        const auto [result, pipeline] = device.createComputePipeline(
            VK_NULL_HANDLE, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = p.layout});
        device.destroyShaderModule(module);
        if (result == vk::Result::eSuccess) {
            p.pipeline = pipeline;
        }
    });
    return p;
}

void RecordPatternDispatch(vk::CommandBuffer cmd, const Storage::Memory& to, u64 bytes, const Storage::Memory& from, u64 pattern_bytes, u64 alignment) {
    Stream::Hazard(cmd, {Reads(from, pattern_bytes), Writes(to, bytes)}, Stream::Agent::Compute);
    const PatternPipeline& p = Pattern();
    // a storage buffer may only start at the card's alignment: the rest goes into the shader's own offsets
    const u64 from_base = from.offset & ~(alignment - 1), to_base = to.offset & ~(alignment - 1);
    const vk::DescriptorBufferInfo from_info{.buffer = from.buffer, .offset = from_base, .range = from.offset - from_base + pattern_bytes};
    const vk::DescriptorBufferInfo to_info{.buffer = to.buffer, .offset = to_base, .range = to.offset - to_base + bytes};
    const std::array<vk::WriteDescriptorSet, 2> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &from_info},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &to_info},
    }};
    const Tracker::PatternFill fill = Tracker::PatternGroups(bytes);
    const std::array<u32, 5> constants{static_cast<u32>((from.offset - from_base) / 4), static_cast<u32>((to.offset - to_base) / 4), static_cast<u32>(pattern_bytes / 4), fill.words,
                                       fill.groups_x};
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, p.pipeline);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, p.layout, 0, writes);
    cmd.pushConstants(p.layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(constants), constants.data());
    cmd.dispatch(fill.groups_x, fill.groups_y, 1);
}

/// Without the shader: the pattern once, then what is there is copied behind itself until the range is full
void RecordPatternDoubling(vk::CommandBuffer cmd, const Storage::Memory& to, u64 bytes, const Storage::Memory& from, u64 pattern_bytes) {
    Stream::Hazard(cmd, {Reads(from, pattern_bytes), Writes(to, bytes)}, Stream::Agent::Transfer);
    cmd.copyBuffer(from.buffer, to.buffer, vk::BufferCopy{from.offset, to.offset, pattern_bytes});
    const vk::MemoryBarrier2 step{.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                  .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite};
    for (u64 done = pattern_bytes; done < bytes;) {
        const u64 n = std::min(done, bytes - done);
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &step});
        cmd.copyBuffer(to.buffer, to.buffer, vk::BufferCopy{to.offset, to.offset + done, n});
        done += n;
    }
}

/// A copy to where a range of the game's memory is for the card
Result RecordMemoryCopy(Work work, u64 destination, const Storage::Memory& to, const Storage::Memory& from, u64 bytes) {
    Stream::NoteBytes(work, bytes);
    Give(work, to, bytes, &from, bytes, [work, destination, to, from = Storage::Memory{from}, bytes](vk::CommandBuffer cmd) mutable {
        if (!Buffers::ForReading(from, bytes)) {
            return;
        }
        Landings::Begin(cmd, to);
        // an answer of the physics question: only the part that holds hits is copied
        const u64 part = Stream::AnswerCopy(work == Work::CopyGds, from.buffer, from.offset, to.buffer, to.offset, bytes, to.landing != 0 ? destination : 0);
        Stream::Hazard(cmd, {Reads(from, bytes), Writes(to, bytes)});
        cmd.copyBuffer(from.buffer, to.buffer, vk::BufferCopy{from.offset, to.offset, part});
    });
    Storage::CardWrites({destination, bytes});
    Count(memory_copies);
    Count(memory_copy_bytes, bytes);
    return Result::Done;
}

} // namespace

Result ClearColor(ViewId view, const std::array<float, 4>& color) {
    Storage::Texture texture;
    vk::ImageSubresourceRange range;
    if (!Storage::TextureOf(view, texture, range)) {
        return Refuse(Refused::NoTexture);
    }
    if (texture.shape.depth_target) {
        return Refuse(Refused::WrongTarget);
    }
    range.aspectMask = vk::ImageAspectFlagBits::eColor;
    Stream::DeferSaid(Work::Clear, {Stream::ImageUse(texture.image, true)}, [image = texture.image, value = vk::ClearColorValue{color}, range](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(image, true)});
        cmd.clearColorImage(image, vk::ImageLayout::eGeneral, value, range);
    });
    Count(clears);
    return Result::Done;
}

Result ClearDepthStencil(ViewId view, bool depth, bool stencil, float depth_value, u8 stencil_value) {
    if (!depth && !stencil) {
        return Refuse(Refused::Nothing);
    }
    Storage::Texture texture;
    vk::ImageSubresourceRange range;
    if (!Storage::TextureOf(view, texture, range)) {
        return Refuse(Refused::NoTexture);
    }
    if (!texture.shape.depth_target) {
        return Refuse(Refused::WrongTarget);
    }
    range.aspectMask = {};
    if (depth) {
        range.aspectMask |= vk::ImageAspectFlagBits::eDepth;
    }
    if (stencil && texture.stencil) {
        range.aspectMask |= vk::ImageAspectFlagBits::eStencil;
    }
    if (!range.aspectMask) {
        return Refuse(Refused::Nothing); // only the stencil part was named, and there is none
    }
    const vk::ClearDepthStencilValue value{Tracker::ClearDepth(depth_value), stencil_value};
    Stream::DeferSaid(Work::Clear, {Stream::ImageUse(texture.image, true)}, [image = texture.image, value, range](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(image, true)});
        cmd.clearDepthStencilImage(image, vk::ImageLayout::eGeneral, value, range);
    }, true); // (no compute queue can clear depth)
    Count(clears);
    return Result::Done;
}

Result Fill(const MemoryRange& destination, u32 value) {
    if (destination.bytes == 0) {
        return Refuse(Refused::Nothing);
    }
    if (((destination.address | destination.bytes) & 3) != 0) {
        return Refuse(Refused::Unaligned);
    }
    Storage::Memory to;
    if (!Storage::OutputOf(destination, false, to)) {
        return Refuse(Refused::NoMemory);
    }
    if ((to.offset & 3) != 0) {
        return Refuse(Refused::Unaligned);
    }
    // (a fill, not a clear as of a picture: any queue can run it, so the game's physics question takes it along when it goes first)
    Give(Work::Fill, to, destination.bytes, nullptr, 0, [to, bytes = destination.bytes, value](vk::CommandBuffer cmd) {
        Landings::Begin(cmd, to);
        Stream::Hazard(cmd, {Writes(to, bytes)});
        cmd.fillBuffer(to.buffer, to.offset, bytes, value);
        });
    Storage::CardWrites(destination);
    Count(fills);
    return Result::Done;
}

Result FillPattern(const MemoryRange& destination, const MemoryRange& pattern) {
    const u64 bytes = destination.bytes, pattern_words = pattern.bytes / 4;
    if (bytes == 0 || pattern_words == 0 || pattern_words > Tracker::MaxPatternWords) {
        return Refuse(Refused::Nothing);
    }
    if (((destination.address | bytes) & 3) != 0) {
        return Refuse(Refused::Unaligned);
    }
    const u64 pattern_bytes = std::min(pattern_words * 4, bytes);
    Storage::Memory to, from;
    if (!Storage::MemoryOf({pattern.address, pattern_bytes}, from) || !Storage::OutputOf(destination, false, to)) {
        return Refuse(Refused::NoMemory);
    }
    if (to.buffer == from.buffer && Tracker::Overlap(to.offset, bytes, from.offset, pattern_bytes)) {
        return Refuse(Refused::Overlap);
    }
    Stream::NoteBytes(Work::Fill, bytes);
    const u64 alignment = std::max<u64>(Vkb::Device::Instance().StorageMinAlignment(), 4);
    const bool shader = Pattern().pipeline && ((from.offset | to.offset) & 3) == 0 && bytes / 4 <= ~0u;
    Give(Work::Fill, to, bytes, &from, pattern_bytes, [to, from, bytes, pattern_bytes, alignment, shader](vk::CommandBuffer cmd) mutable {
        if (!Buffers::ForReading(from, pattern_bytes)) {
            return;
        }
        Landings::Begin(cmd, to);
        if (shader) {
            RecordPatternDispatch(cmd, to, bytes, from, pattern_bytes, alignment);
        } else {
            RecordPatternDoubling(cmd, to, bytes, from, pattern_bytes);
        }
    });
    Storage::CardWrites(destination);
    Count(shader ? pattern_dispatches : pattern_doublings);
    return Result::Done;
}

Result CopyMemory(u64 destination, const MemoryRange& source) {
    if (source.bytes == 0) {
        return Refuse(Refused::Nothing);
    }
    Storage::Memory to, from;
    if (!Storage::MemoryOf(source, from) || !Storage::OutputOf({destination, source.bytes}, false, to)) {
        return Refuse(Refused::NoMemory);
    }
    if (to.buffer == from.buffer && Tracker::Overlap(to.offset, source.bytes, from.offset, source.bytes)) {
        return Refuse(Refused::Overlap);
    }
    return RecordMemoryCopy(Work::CopyBuffer, destination, to, from, source.bytes);
}

Result CopyCounterMemory(u64 destination, const MemoryRange& counters) {
    if (counters.bytes == 0) {
        return Refuse(Refused::Nothing);
    }
    if (counters.address + counters.bytes > CounterMemoryBytes) {
        return Refuse(Refused::OutOfRange);
    }
    Storage::Memory to;
    if (!Storage::OutputOf({destination, counters.bytes}, false, to)) {
        return Refuse(Refused::NoMemory);
    }
    return RecordMemoryCopy(Work::CopyGds, destination, to, {.buffer = Stream::GdsBuffer(), .offset = counters.address, .own = true}, counters.bytes);
}

Result CopySubresource(TextureId to_id, u32 to_index, TextureId from_id, u32 from_index) {
    Storage::Texture to, from;
    if (!Storage::TextureOf(to_id, to) || !Storage::TextureOf(from_id, from)) {
        return Refuse(Refused::NoTexture);
    }
    if (to.image == from.image) {
        return Refuse(Refused::SameTexture);
    }
    const Subresource to_part = Tracker::SubresourceAt(to.shape, to_index), from_part = Tracker::SubresourceAt(from.shape, from_index);
    switch (Tracker::MayCopy(to.shape, to_part, from.shape, from_part)) {
    case CopyVerdict::Copy: break;
    case CopyVerdict::WrongKind: return Refuse(Refused::WrongKind);
    case CopyVerdict::OutOfRange: return Refuse(Refused::OutOfRange);
    case CopyVerdict::OtherExtent: {
        const Extent a = from.shape.At(from_part.mip), b = to.shape.At(to_part.mip);
        Core::RareEvents::OpenItem("D4-11", fmt::format("CopyResource subresource {} -> {}: {}x{}x{} {} -> {}x{}x{} {}, refused (the engine copies the source extent)", from_index, to_index,
                                                        a.width, a.height, a.depth, vk::to_string(from.format), b.width, b.height, b.depth, vk::to_string(to.format)));
        return Refuse(Refused::OtherExtent);
    }
    }
    // the stencil part goes along where both have one
    const vk::ImageAspectFlags aspect = !to.shape.depth_target      ? vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor}
                                        : to.stencil && from.stencil ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                                                                     : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth};
    const bool volume = to.shape.kind == Tracker::TextureShape::Kind::Volume;
    const Extent extent = to.shape.At(to_part.mip);
    const vk::ImageCopy region{.srcSubresource = {aspect, from_part.mip, volume ? 0u : from_part.layer, 1},
                               .dstSubresource = {aspect, to_part.mip, volume ? 0u : to_part.layer, 1},
                               .extent = {extent.width, extent.height, extent.depth}};
    if (to_part == Subresource{0, 0}) {
        Storage::TopLevelCopied(to_id, from_id, from_part == Subresource{0, 0});
    }
    RecordImageCopy(from.image, to.image, to.format, region);
    return Result::Done;
}

Result CopyTexture(TextureId to_id, TextureId from_id) {
    Storage::Texture to, from;
    if (!Storage::TextureOf(to_id, to) || !Storage::TextureOf(from_id, from)) {
        return Refuse(Refused::NoTexture);
    }
    const Subresource count = Tracker::WholeCopyCount(to.shape, from.shape);
    if (count.mip == 0) {
        return Refuse(Refused::OutOfRange);
    }
    Result result = Result::Done;
    for (u32 i = 0; i < count.mip * count.layer; ++i) {
        if (CopySubresource(to_id, i, from_id, i) != Result::Done) {
            result = Result::Failed;
        }
    }
    return result;
}

Result CopyLayer(TextureId to_id, u32 to_layer, TextureId from_id, u32 from_layer, u32 mip) {
    Storage::Texture to, from;
    if (!Storage::TextureOf(to_id, to) || !Storage::TextureOf(from_id, from)) {
        return Refuse(Refused::NoTexture);
    }
    if (to_id == from_id) {
        return Refuse(Refused::SameTexture);
    }
    using Kind = Tracker::TextureShape::Kind;
    if (to.shape.depth_target || from.shape.depth_target || to.shape.kind == Kind::Volume || from.shape.kind == Kind::Volume) {
        return Refuse(Refused::WrongKind);
    }
    if (!Tracker::Has(to.shape, {mip, to_layer}) || !Tracker::Has(from.shape, {mip, from_layer})) {
        return Refuse(Refused::OutOfRange);
    }
    if (to.format != from.format) {
        return Refuse(Refused::OtherFormat);
    }
    const Extent a = to.shape.At(mip), b = from.shape.At(mip);
    const vk::ImageCopy region{.srcSubresource = {vk::ImageAspectFlagBits::eColor, mip, from_layer, 1},
                               .dstSubresource = {vk::ImageAspectFlagBits::eColor, mip, to_layer, 1},
                               .extent = {std::min(a.width, b.width), std::min(a.height, b.height), 1}};
    RecordImageCopy(from.image, to.image, to.format, region);
    return Result::Done;
}

void Publish() {
    constexpr const char* names[] = {"nothing_named", "no_texture", "wrong_target", "wrong_kind", "out_of_range", "other_extent", "other_format", "same_texture", "no_memory",
                                     "unaligned", "overlap"};
    static_assert(std::size(names) == static_cast<u32>(Refused::Count));
    nlohmann::json report{{"clears", clears.load()}, {"image_copies", image_copies.load()}, {"memory_copies", memory_copies.load()}, {"memory_copy_mb", memory_copy_bytes.load() >> 20},
                          {"fills", fills.load()}, {"pattern_fills_by_shader", pattern_dispatches.load()}, {"pattern_fills_by_copies", pattern_doublings.load()}};
    nlohmann::json& reasons = report["refused"] = nlohmann::json::object();
    for (u32 i = 0; i < std::size(names); ++i) {
        if (const u64 n = refused[i].load(std::memory_order_relaxed); n != 0) {
            reasons[names[i]] = n;
        }
    }
    DebugServer::Publish("device_transfer", std::move(report));
}

} // namespace Core::Device::Transfer
