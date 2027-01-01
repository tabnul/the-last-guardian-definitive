// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"
#include "arico/vk/vk_common.h"

#include <vk_mem_alloc.h>

/// Objects of ours the game (or our own code) is done with. They live on until the graphics card has finished every submit that can still use them.
namespace Core::Device::Retire {

/// What goes: any part may be empty. A buffer or image goes together with its memory.
struct Leaving {
    vk::ImageView view{};
    vk::Image image{};
    vk::Buffer buffer{};
    vk::AccelerationStructureKHR tree{}; ///< of ray tracing, in `buffer`
    VmaAllocation memory{}; ///< of the image or the buffer (one of the two)
};
void Later(const Leaving& leaving);
void Later(vk::ImageView view);
void Later(vk::Image image, VmaAllocation memory);
void Later(vk::Buffer buffer, VmaAllocation memory);

/// Once a frame: destroys what is due
void Tick();

/// How many objects wait, and how many went
struct Counts {
    u64 waiting{}, views{}, images{}, buffers{};
};
[[nodiscard]] Counts Report();

} // namespace Core::Device::Retire
