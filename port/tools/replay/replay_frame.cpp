// SPDX-License-Identifier: GPL-2.0-or-later
// What the blocks hold: tools/replay/README.md; who writes them: arico/vk/vk_trace.cpp.
#include "tools/replay/replay_frame.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#include <fmt/format.h>
#include <vk_mem_alloc.h>

#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_decisions.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_queue_lock.h"
#include "arico/vk/vk_retire.h"
#include "tools/replay/replay_crash.h"
#include "tools/replay/replay_formats.h"
#include "tools/replay/replay_memory.h"

namespace Core::Replay {
namespace {

namespace Stream = Core::Vkb::Stream;
using Device::GraphicsQueue;
using Trace::Block;

constexpr u64 CounterBytes = 65536;

} // namespace

/// A Texture, Smoothed, Scene or Picture block
struct Frame::Contents {
    u64 id{};
    u32 queue{}, format{}, width{}, height{};
    std::vector<vk::BufferImageCopy> regions;
    std::span<const u8> texels;

    bool Read(std::span<const u8> block) {
        Trace::Unpack in{block};
        u32 count = 0;
        in.Raw(id), in.Raw(queue), in.Raw(format), in.Raw(width), in.Raw(height), in.Raw(count);
        for (u32 i = 0; i < count && in.Ok(); ++i) {
            u32 aspect = 0, mip = 0, layers = 0;
            vk::BufferImageCopy r;
            in.Raw(aspect), in.Raw(mip), in.Raw(layers), in.Raw(r.imageExtent.width), in.Raw(r.imageExtent.height), in.Raw(r.imageExtent.depth), in.Raw(r.bufferOffset);
            r.imageSubresource = {.aspectMask = static_cast<vk::ImageAspectFlags>(aspect), .mipLevel = mip, .layerCount = layers};
            regions.push_back(r);
        }
        if (!in.Ok() || regions.empty()) {
            return false;
        }
        const u64 head = 28 + u64{count} * 32;
        texels = block.subspan(head);
        for (const vk::BufferImageCopy& r : regions) { // (the exact size of a part is the driver's business; its first byte has to be there)
            if (r.bufferOffset >= texels.size()) {
                return false;
            }
        }
        return queue <= 64 || queue == Vkb::NoQueue;
    }
};

/// Memory the card and this program both see, for one copy
struct Frame::Staging {
    VkBuffer buffer{};
    VmaAllocation allocation{};
    u8* data{};

    Staging(u64 bytes, bool to_card) {
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = bytes,
                                    .usage = static_cast<VkBufferUsageFlags>(to_card ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT)};
        const VmaAllocationCreateInfo want{.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(Vkb::Device::Instance().GetAllocator(), &ci, &want, &buffer, &allocation, &info) == VK_SUCCESS) {
            data = static_cast<u8*>(info.pMappedData);
        }
    }
    Staging(const Staging&) = delete;
    Staging& operator=(const Staging&) = delete;
    ~Staging() {
        if (data != nullptr) {
            Device::Retire::Later(vk::Buffer{buffer}, allocation);
        }
    }
    void Written() const { vmaFlushAllocation(Vkb::Device::Instance().GetAllocator(), allocation, 0, VK_WHOLE_SIZE); }
    void Read() const { vmaInvalidateAllocation(Vkb::Device::Instance().GetAllocator(), allocation, 0, VK_WHOLE_SIZE); }
};

void Frame::Warn(std::string text) { ++seen[std::move(text)]; }

void Frame::At(size_t block, u64 call) const {
    const Trace::BlockView& b = file.blocks[block];
    const char* name = Trace::Name(b.kind);
    if (b.kind == Block::Call && !b.bytes.empty() && b.bytes[0] < static_cast<u8>(Device::Call::Count_)) {
        name = Device::Counts(static_cast<Device::Call>(b.bytes[0])).name;
    }
    Crash::At(block, name, call);
    if (verbose) {
        call != 0 ? std::fprintf(stderr, "block %zu: call %llu %s\n", block, static_cast<unsigned long long>(call), name)
                  : std::fprintf(stderr, "block %zu: %s, %zu bytes\n", block, name, b.bytes.size());
    }
}

bool Frame::Prepare(std::string& error) {
    const auto note = [](u64 address, u64 bytes) {
        Memory::Note(address, bytes);
        return address;
    };
    Trace::Player reader{device, note};
    reader.only_read = true;
    reader.vertex_format = Formats::Known;
    for (size_t i = 0; i < file.blocks.size(); ++i) {
        const auto& [kind, bytes] = file.blocks[i];
        bool good = true;
        if (kind == Block::Call) {
            Trace::Player::Made made;
            good = reader.PlayCall(bytes, made, error);
        } else if (kind == Block::Object) {
            good = reader.PlayObject(bytes, error);
        } else if (kind == Block::Program) {
            good = TracePrograms::Read(bytes, note);
            error = "a program cannot be read";
        } else if (kind == Block::Memory) {
            Trace::Unpack in{bytes, note};
            Device::MemoryRange range;
            in.Range(range);
            (void)in.Take(range.bytes);
            good = in.Whole();
            error = "a piece of memory does not have the size it names";
        } else if (kind == Block::Picture) {
            Contents c;
            std::string why;
            good = c.Read(bytes);
            error = "the recorded picture cannot be read";
            if (good && ToPicture(static_cast<VkFormat>(c.format), c.width, c.height, c.texels, recorded, why)) {
                has_recorded = true;
            } else if (good) {
                Warn("no comparison: " + why);
            }
        } else if (kind == Block::Scene || kind == Block::Smoothed) {
            Contents c;
            good = c.Read(bytes);
            error = "the recorded picture of the scene cannot be read";
            if (good && kind == Block::Scene) {
                good = ToPicture(static_cast<VkFormat>(c.format), c.width, c.height, c.texels, scenes.emplace_back().game, error, true);
            }
        } else if (kind == Block::Look) {
            good = Look(bytes, error);
        }
        if (!good) {
            error = fmt::format("block {} ({}): {}", i, Trace::Name(kind), error);
            return false;
        }
    }
    return Memory::Build(error);
}

/// Waits until the card is done with everything it was given
bool Frame::Settle(std::string& error) {
    Stream::Drain();
    const u64 last = Stream::LastValue();
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{20}; Stream::CompletedValue() < last;) {
        if (std::chrono::steady_clock::now() > until) {
            error = "the graphics card did not finish the work within 20 seconds";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds{200});
    }
    if (const std::scoped_lock lock{Vk::queue_mutex}; Vkb::Device::Instance().GetGraphicsQueue().waitIdle() == vk::Result::eErrorDeviceLost) {
        error = "the graphics card gave up on the work it was handed since the last wait (device lost): a shader that does not end, or that got wrong contents";
        return false;
    }
    running = false;
    return true;
}

bool Frame::Memory(std::span<const u8> block, std::string& error) {
    Trace::Unpack in{block, [](u64 address, u64) { return Memory::At(address); }};
    Device::MemoryRange range;
    in.Range(range);
    const u8* const from = in.Take(range.bytes);
    if (from == nullptr || range.address == 0) {
        error = "a piece of memory without a place";
        return false;
    }
    void* const to = reinterpret_cast<void*>(range.address);
    if (std::memcmp(to, from, range.bytes) == 0) {
        return true;
    }
    if (running && !Settle(error)) { // the card may still be reading what stood there
        return false;
    }
    std::memcpy(to, from, range.bytes);
    return true;
}

bool Frame::Texture(std::span<const u8> block, bool in_place, std::string& error) {
    Contents c;
    if (!c.Read(block)) {
        error = "a texture's contents cannot be read";
        return false;
    }
    Device::Images::Facts facts;
    if (!Device::Images::Of(Device::TextureId{c.id}, facts) || !facts.texture.image) {
        Warn("a texture was not made: its contents are left out");
        return true;
    }
    if (static_cast<u32>(facts.texture.format) != c.format) {
        Warn("a texture has another format here than on the card it was recorded on: its contents are left out");
        return true;
    }
    const auto staging = std::make_shared<Staging>(c.texels.size(), true);
    if (staging->data == nullptr) {
        error = "no memory for a texture's contents";
        return false;
    }
    std::memcpy(staging->data, c.texels.data(), c.texels.size());
    staging->Written();
    // The first contents belong to no queue: they are there for whoever comes first. Later ones keep their place among the work of the queue they were read on.
    // (Work of the kind Upload belongs to no queue, whatever the scope says; a Copy goes where the scope says.)
    const bool first = filled.insert(c.id).second && !in_place;
    const Vkb::QueueScope scope{first ? Vkb::NoQueue : c.queue};
    Stream::Defer(first ? Stream::Work::Upload : Stream::Work::Copy, [staging, image = facts.texture.image, regions = std::move(c.regions)](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(image, true)}, Stream::Agent::Transfer);
        cmd.copyBufferToImage(vk::Buffer{staging->buffer}, image, vk::ImageLayout::eGeneral, regions);
    });
    return true;
}

bool Frame::Counters(std::span<const u8> block, std::string& error) {
    if (block.size() != CounterBytes) {
        error = "the counters do not have the expected size";
        return false;
    }
    const auto staging = std::make_shared<Staging>(CounterBytes, true);
    if (staging->data == nullptr) {
        error = "no memory for the counters";
        return false;
    }
    std::memcpy(staging->data, block.data(), CounterBytes);
    staging->Written();
    const Vkb::QueueScope scope{Vkb::NoQueue};
    Stream::Defer(Stream::Work::Upload, [staging, to = Stream::GdsBuffer()](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::BufferUse(to, 0, CounterBytes, true)}, Stream::Agent::Transfer);
        cmd.copyBuffer(vk::Buffer{staging->buffer}, to, vk::BufferCopy{0, 0, CounterBytes});
    });
    return true;
}

/// The replay draws without an antialiasing: what the one in the game changed about the calls comes from the file
bool Frame::Look(std::span<const u8> block, std::string& error) {
    Trace::Unpack in{block};
    Device::Decisions::Look look;
    u32 jittered = 0;
    s32 smaa = 0;
    in.Raw(look.bias_quarters), in.Raw(look.anisotropy), in.Raw(jittered), in.Raw(look.jitter[0]), in.Raw(look.jitter[1]), in.Raw(smaa);
    if (!in.Whole()) {
        error = "what the antialiasing changed cannot be read";
        return false;
    }
    look.jittered = jittered != 0, look.smaa_left_out = static_cast<s8>(smaa);
    Device::Decisions::given = look;
    return true;
}

std::shared_ptr<Frame::Staging> Frame::ReadBack(const Contents& like, std::string& error) {
    Device::Images::Facts facts;
    if (!Device::Images::Of(Device::TextureId{like.id}, facts) || !facts.texture.image || static_cast<u32>(facts.texture.format) != like.format) {
        error = "the texture with the picture was not made";
        return nullptr;
    }
    auto staging = std::make_shared<Staging>(like.texels.size(), false);
    if (staging->data == nullptr) {
        error = "no memory for the picture";
        return nullptr;
    }
    const Vkb::QueueScope scope{like.queue};
    Stream::Defer(Stream::Work::Copy, [staging, image = facts.texture.image, regions = like.regions](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(image, false)}, Stream::Agent::Transfer);
        cmd.copyImageToBuffer(image, vk::ImageLayout::eGeneral, vk::Buffer{staging->buffer}, regions);
        const vk::MemoryBarrier2 to_host{.srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                                         .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                                         .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
    });
    return staging;
}

bool Frame::SceneBeforeAa(std::span<const u8> block, std::string& error) {
    Contents c;
    if (!c.Read(block)) {
        error = "the recorded picture of the scene cannot be read";
        return false;
    }
    std::shared_ptr<Staging> copy = ReadBack(c, error);
    if (!copy) {
        return false;
    }
    scene_copies.push_back(std::move(copy)), scene_blocks.push_back(block);
    return true;
}

/// Everything that is left goes to the card; then the same texture is read back that the recorder took the picture from
bool Frame::Finish(std::span<const u8> block, std::string& error) {
    Contents c;
    if (!c.Read(block)) {
        error = "the recorded picture cannot be read";
        return false;
    }
    c.queue = GraphicsQueue.value;
    const std::shared_ptr<Staging> finished = ReadBack(c, error);
    if (!finished) {
        return false;
    }
    device.Submit(GraphicsQueue, 0);
    if (!Settle(error)) {
        return false;
    }
    for (size_t i = 0; i < scene_copies.size(); ++i) {
        Contents game;
        (void)game.Read(scene_blocks[i]);
        const u8* const here = scene_copies[i]->data;
        scene_copies[i]->Read();
        for (size_t at = 0; at + 4 <= game.texels.size(); at += 4) {
            scenes[i].unequal += std::memcmp(here + at, game.texels.data() + at, 4) != 0;
        }
        if (!ToPicture(static_cast<VkFormat>(game.format), game.width, game.height, {here, game.texels.size()}, scenes[i].here, error, true)) {
            return false;
        }
    }
    finished->Read();
    return ToPicture(static_cast<VkFormat>(c.format), c.width, c.height, {finished->data, c.texels.size()}, picture, error);
}

bool Frame::Play(std::string& error) {
    const auto place = [](u64 address, u64) { return Memory::At(address); };
    Trace::Player player{device, place};
    player.fixed_state = [this](std::span<const u8> bytes) { return programs.State(bytes); };
    Device::Programs::source = &programs;
    Formats::Open();
    Device::Decisions::given = Device::Decisions::Look{};

    u64 calls = 0, objects = 0, textures = 0, pipelines = 0, number = 0; // (`number`: of the call, also when it is left out)
    bool finished = false;
    for (size_t i = 0; i < file.blocks.size() && !finished; ++i) {
        const auto& [kind, bytes] = file.blocks[i];
        At(i, kind == Block::Call ? ++number : 0);
        bool good = true;
        switch (kind) {
        case Block::Object:
            good = player.PlayObject(bytes, error);
            ++objects;
            break;
        case Block::Memory: good = Memory(bytes, error); break;
        case Block::Texture:
            good = Texture(bytes, false, error);
            ++textures;
            break;
        case Block::Look: good = Look(bytes, error); break;
        case Block::Scene: good = SceneBeforeAa(bytes, error); break;
        case Block::Smoothed: good = Texture(bytes, true, error); break;
        case Block::Counters: good = Counters(bytes, error); break;
        case Block::Program: {
            std::string why;
            if (programs.Add(bytes, place, why)) {
                ++pipelines;
            } else {
                Warn(why + ": its draws or dispatches are left out");
            }
            break;
        }
        case Block::Call: {
            Trace::Player::Made made;
            good = player.PlayCall(bytes, made, error);
            if (good && !made.left_out) {
                ++calls;
                running |= made.call == Device::Call::Submit;
                if (made.answer != made.recorded) {
                    Warn(fmt::format("{} answered {} here and {} in the game", Device::Counts(made.call).name, static_cast<int>(made.answer), static_cast<int>(made.recorded)));
                }
            }
            break;
        }
        case Block::Picture:
            for (const u8 queue : player.queues) { // what the game handed over but had not submitted yet at the frame's end
                if (queue != GraphicsQueue.value) {
                    device.Submit(Device::QueueId{queue}, 0);
                }
            }
            good = Finish(bytes, error);
            finished = true;
            break;
        case Block::Info:
        case Block::End: break;
        }
        if (!good) {
            error = kind == Block::Call ? fmt::format("call {}, block {}: {}", number, i, error) : fmt::format("block {} ({}): {}", i, Trace::Name(kind), error);
            return false;
        }
    }
    Crash::At("comparing the pictures");
    for (const auto& [text, times] : seen) {
        warnings.push_back(times == 1 ? text : fmt::format("{} ({} times)", text, times));
    }
    summary = fmt::format("frame {}: {} calls, {} objects, {} texture contents, {} programs, {} MB of the game's memory", file.header.frame, calls, objects, textures, pipelines,
                          Memory::Bytes() >> 20);
    if (!finished) {
        error = "the trace holds no picture: the recorder did not find the texture the frame ended in";
    }
    return finished;
}

} // namespace Core::Replay
