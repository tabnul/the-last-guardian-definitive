// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_card_memory.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <vk_mem_alloc.h>

#ifndef _WIN32
#include <sys/mman.h>
#endif

#include "base/log.h"

#include "arico/device/frame_blocks.h"
#include "arico/device/long_lived_constants.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/diag/switch_reader.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_upload.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"

extern "C" unsigned char* runtime_memory_view(uintptr_t address, uint64_t size); // the runtime's own view of the game's memory: never faults
#ifndef _WIN32
extern "C" void* runtime_low_map(size_t size, int prot); // the runtime's own memory below 40 bits
#endif

namespace Core::Device::CardMemory {

namespace {

/// The game may bind a range that reaches past the ring's end (the memory behind it was readable): our ring is that much larger
constexpr u64 RingSlack = 16ull << 20;
/// Behind the ring, in the same buffer: memory the game's allocator never gives out (constants that do not change, device/frame_blocks.h)
constexpr u64 SteadyBytes = 2ull << 20;
/// behind that: constants that live longer than a lap of the ring (device/long_lived_constants.h)
constexpr u64 LongLivedBytes = 8ull << 20;
constexpr u64 AddressLimit = 1ull << 40; ///< the game's buffer descriptions hold 40 bit addresses

const Vk::Context* instance{};
std::atomic<bool> open{false};
std::mutex open_mutex;
std::atomic<u64> too_early{0}, ring_straddled{0};

std::atomic<u64> placed_begin{0}, placed_end{0}; ///< our ring's addresses (0: not placed)
VkBuffer placed_buffer{};
VmaAllocation placed_memory{};

/// Where the ring is
struct Placement {
    std::string way{"not placed yet"};
    std::string refused; ///< why it could not be mapped at an address of our choice
};
std::mutex placement_mutex;
Placement placement;
void Decide(std::string way) {
    const std::scoped_lock lock{placement_mutex};
    placement.way = std::move(way);
}

/// Our ring's memory at an address the game's descriptions can hold. The driver chooses the address unless it can map where we ask (Linux): then the runtime reserves a place
/// below the limit. Null: `refused` says why.
#ifndef _WIN32
void* MapAtLowAddress(VmaAllocation memory, std::string& refused) {
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(instance->GetAllocator(), memory, &info);
    const u64 align = instance->PlacedMapAlignment();
    if (info.offset != 0 || info.size % align != 0) {
        refused = fmt::format("the memory (offset {:#x}, {} bytes) is not a whole allocation aligned to {}", info.offset, info.size, align);
        return nullptr;
    }
    // the runtime hands out pages; a stricter alignment is reached by asking for more and using the aligned part
    const u64 bytes = info.size + (align > 4096 ? align : 0);
    void* const low = runtime_low_map(bytes, PROT_NONE);
    if (low == nullptr) {
        refused = fmt::format("no free range of {} MiB below 40 bits", bytes >> 20);
        return nullptr;
    }
    const u64 at = (reinterpret_cast<u64>(low) + align - 1) & ~(align - 1);
    const vk::MemoryMapPlacedInfoEXT place{.pPlacedAddress = reinterpret_cast<void*>(at)};
    const vk::MemoryMapInfo map{.pNext = &place, .flags = vk::MemoryMapFlagBits::ePlacedEXT, .memory = info.deviceMemory, .offset = 0, .size = VK_WHOLE_SIZE};
    void* mapped = nullptr;
    const vk::Result result = instance->GetDevice().mapMemory2KHR(&map, &mapped);
    if (result == vk::Result::eSuccess && reinterpret_cast<u64>(mapped) == at) {
        return mapped;
    }
    refused = fmt::format("the driver did not map it at {:#x} ({}, got {})", at, vk::to_string(result), mapped);
    if (result == vk::Result::eSuccess) {
        (void)instance->GetDevice().unmapMemory2KHR(vk::MemoryUnmapInfo{.memory = info.deviceMemory});
    }
    munmap(low, bytes);
    return nullptr;
}
#endif

bool PlaceNow(u64 bytes, u64& base) {
    if (bytes == 0) {
        Decide("the game's memory: its ring has no size");
        return false;
    }
#ifndef _WIN32
    static const bool may_place = Core::Diag::On("TLG_VKB_RING_PLACED", true);
    const bool choose = may_place && instance->IsMapMemoryPlacedSupported();
    const u64 align = choose ? instance->PlacedMapAlignment() : 1;
#else
    constexpr bool choose = false;
    constexpr u64 align = 1;
#endif
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                .size = (bytes + RingSlack + SteadyBytes + LongLivedBytes + align - 1) / align * align,
                                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                         VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                .sharingMode = instance->BufferSharing(), .queueFamilyIndexCount = instance->BufferFamilyCount(), .pQueueFamilyIndices = instance->BufferFamilies()};
    VmaAllocationCreateInfo want{
        .flags = VmaAllocationCreateFlags{VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT} | (choose ? 0u : VmaAllocationCreateFlags{VMA_ALLOCATION_CREATE_MAPPED_BIT}),
        .usage = VMA_MEMORY_USAGE_UNKNOWN,
        .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    VmaAllocationInfo info{};
    VmaAllocator const vma = instance->GetAllocator();
    bool on_card = vmaCreateBuffer(vma, &ci, &want, &placed_buffer, &placed_memory, &info) == VK_SUCCESS;
    if (!on_card) { // no (or too little) card memory that the processor can write: the computer's own does, the card reads it over the bus
        want.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (vmaCreateBuffer(vma, &ci, &want, &placed_buffer, &placed_memory, &info) != VK_SUCCESS) {
            Decide("the game's memory: there is no memory for our own ring");
            LOG_ERROR(Render_Vulkan, "no memory for the frame ring ({} bytes): it stays in the game's memory and is copied at every use", bytes);
            return false;
        }
    }
    void* host = info.pMappedData;
    bool mapped_here = false; // (a mapping VMA made with the buffer goes with it)
    std::string refused;
#ifndef _WIN32
    if (choose && (host = MapAtLowAddress(placed_memory, refused)) == nullptr) {
        LOG_WARNING(Render_Vulkan, "draw path: the frame ring cannot be mapped below 40 bits: {}; the driver's own address is tried", refused);
        mapped_here = vmaMapMemory(vma, placed_memory, &host) == VK_SUCCESS;
        host = mapped_here ? host : nullptr;
    }
#endif
    const u64 at = reinterpret_cast<u64>(host);
    if (host == nullptr || at + bytes + RingSlack + SteadyBytes + LongLivedBytes > AddressLimit) {
        Decide(host == nullptr ? "the game's memory: ours could not be mapped" : "the game's memory: the driver's address is above 40 bits");
        LOG_ERROR(Render_Vulkan, "our memory for the frame ring ({} bytes, mapped at {:#x}) cannot be used: it stays in the game's memory and is copied at every use", bytes, at);
        if (mapped_here) {
            vmaUnmapMemory(vma, placed_memory);
        }
        vmaDestroyBuffer(vma, placed_buffer, placed_memory);
        placed_buffer = VK_NULL_HANDLE;
        return false;
    }
    std::memset(host, 0, bytes + RingSlack + SteadyBytes + LongLivedBytes);
    placed_end.store(at + bytes + RingSlack + SteadyBytes + LongLivedBytes, std::memory_order_relaxed);
    Core::NativeDraw::KeepSteadyConstants(at + bytes + RingSlack, SteadyBytes);
    Core::NativeDraw::KeepLongLivedConstants(at + bytes + RingSlack + SteadyBytes, LongLivedBytes);
    placed_begin.store(at, std::memory_order_release);
    base = at; // the game's next allocations are in our ring
    Decide(fmt::format("{} memory, at {}", on_card ? "card" : "computer", choose && refused.empty() ? "an address below 40 bits" : "the driver's address"));
    {
        const std::scoped_lock lock{placement_mutex};
        placement.refused = std::move(refused);
    }
    LOG_INFO(Render_Vulkan, "the frame ring ({} MiB) is in {} memory at {:#x}", bytes >> 20, on_card ? "card" : "computer", at);
    return true;
}

} // namespace

bool Open() {
    if (open.load(std::memory_order_acquire)) {
        return true;
    }
    if (!Vkb::Device::Ready()) {
        too_early.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const std::scoped_lock lock{open_mutex};
    if (open.load(std::memory_order_relaxed)) {
        return true;
    }
    instance = &Vkb::Device::Instance();
    Vkb::Upload::Init(*instance);
    Vkb::Stream::Init(*instance);
    open.store(true, std::memory_order_release);
    LOG_INFO(Render_Vulkan, "storage on the card is open; the processor copies what the card needs of the game's memory");
    return true;
}

bool IsOpen() noexcept {
    return open.load(std::memory_order_acquire);
}

bool InRing(u64 address, u64 bytes, Storage::Memory& out) {
    const u64 begin = placed_begin.load(std::memory_order_acquire);
    if (begin == 0 || address < begin) {
        return false;
    }
    const u64 end = placed_end.load(std::memory_order_relaxed);
    if (address >= end) {
        return false;
    }
    if (bytes > end - address) {
        ring_straddled.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    out = {vk::Buffer{placed_buffer}, address - begin, true};
    return true;
}

Storage::Memory GameMemory(u64 address, u64 bytes) {
    Storage::Memory out;
    if (InRing(address, bytes, out)) {
        return out;
    }
    if (u64 base = 0, size = 0; Core::A18::ArenaRange(base, size) && address >= base && address + bytes <= base + size) { // ours, given to the game: read where it is
        out = {.offset = address & 255, .game = reinterpret_cast<u8*>(address)};
    } else if (u8* const game = runtime_memory_view(address, bytes); game != nullptr) {
        out = {.offset = address & 255, .game = game};
    }
    return out;
}

bool PlaceRing(u32 bytes, u64& start) {
    if (!IsOpen()) {
        return false;
    }
    static std::once_flag once;
    static std::atomic<bool> placed{false};
    std::call_once(once, [&] { placed.store(PlaceNow(bytes, start), std::memory_order_release); });
    return placed.load(std::memory_order_acquire);
}

nlohmann::json Report() {
    const std::scoped_lock lock{placement_mutex};
    return {{"open", IsOpen()}, {"asked_too_early", too_early.load()}, {"frame_ring", placement.way},
            {"frame_ring_not_below_40_bits", placement.refused}, {"past_the_ring", ring_straddled.load()}};
}

} // namespace Core::Device::CardMemory
