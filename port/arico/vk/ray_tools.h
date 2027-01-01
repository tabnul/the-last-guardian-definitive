// SPDX-License-Identifier: GPL-2.0-or-later
// What the ray traced passes share: a buffer with an address, a compute pass, a picture of our own, a barrier.
#pragma once

#include <array>
#include <initializer_list>
#include <span>
#include <string>

#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"
#include "base/types.h"

#include <vk_mem_alloc.h>

namespace Core::Vk::RayTools {

/// The run log, so a player's log shows what ray tracing did
void Say(const std::string& line);

[[nodiscard]] const Context& Card();

struct CardBuffer {
    vk::Buffer buffer{};
    VmaAllocation memory{};
    u64 bytes{};
    vk::DeviceAddress address{};
};

[[nodiscard]] bool Make(CardBuffer& out, u64 bytes, vk::BufferUsageFlags usage);

struct Pass {
    vk::DescriptorSetLayout set{};
    vk::PipelineLayout layout{};
    vk::Pipeline pipeline{};
    std::array<vk::DescriptorType, 12> kinds{};
    u32 count{}, constant_bytes{};
};

/// `kinds`: the kind of each binding, from 0 up, twelve at most. They are pushed with the work, no sets are kept.
[[nodiscard]] Pass MakePass(std::span<const u32> code, std::span<const vk::DescriptorType> kinds, u32 constant_bytes, const char* name);

/// What goes on one binding of a pass
struct Given {
    Given(vk::ImageView view) : image{.imageView = view, .imageLayout = vk::ImageLayout::eGeneral} {}
    Given(const vk::DescriptorBufferInfo& part) : buffer{part} {}
    Given(vk::AccelerationStructureKHR scene) : tree{scene} {}
    vk::DescriptorImageInfo image{};
    vk::DescriptorBufferInfo buffer{};
    vk::AccelerationStructureKHR tree{};
};
/// Records one pass: what it is given in the order of its bindings, its constants, and how many groups
void Run(vk::CommandBuffer cmd, const Pass& pass, std::initializer_list<Given> given, const void* constants, u32 across, u32 down);


/// A picture of our own that a pass writes before it is copied into the game's
struct Picture {
    vk::Image image{};
    vk::ImageView view{};
    VmaAllocation memory{};
    u32 width{}, height{};
};

/// Makes the picture, or makes it again when the size changed. `fresh` tells that there is nothing in it yet.
[[nodiscard]] bool Fit(Picture& picture, u32 width, u32 height, vk::Format format, bool* fresh = nullptr);
void Drop(Picture& picture);

void Barrier(vk::CommandBuffer cmd, vk::PipelineStageFlags2 from, vk::AccessFlags2 made, vk::PipelineStageFlags2 to, vk::AccessFlags2 used);

} // namespace Core::Vk::RayTools
