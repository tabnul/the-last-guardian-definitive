// SPDX-License-Identifier: GPL-2.0-or-later
// tlg-native, N7.5: see vk_host_import.h.

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "common/logging/log.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_host_import.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"

extern "C" {
// runtime_memory.c: where [address, address + size) lives in the backing view (one mapped region), the view's base address and the section's size; 0 when it is not inside one.
int runtime_memory_backing_window(uintptr_t address, uint64_t size, void** base, uint64_t* offset, uint64_t* section_bytes);
#ifndef _WIN32
// runtime_memory.c: the GPU pool provider (accepted only before the pool exists) and whether the pool is GPU memory
typedef int (*RuntimePoolProvider)(uint64_t bytes, uint64_t phys);
int runtime_memory_set_pool_provider(RuntimePoolProvider provider, int whole);
int runtime_memory_pool_is_gpu(uint64_t* exec_dropped);
uint64_t runtime_memory_gpu_refused(uint64_t* gpu_bytes);
#endif
}

namespace Core::A18 {
bool ArenaRange(u64& base, u64& bytes); // native_a18_phantom.cpp
}

namespace VkbVulkan {

namespace GpuPool {
namespace {
u32 g_type = ~0u;
bool g_on = false;
bool g_whole = false;
/// The GPU parts, appended by the provider (under the runtime's map lock) and published by the count
std::array<Part, MaxParts> g_parts{};
std::atomic<u32> g_part_count{0};
const char* g_reason = "not decided";
std::atomic<VkDeviceMemory> g_arena_memory{VK_NULL_HANDLE};

#ifndef _WIN32
const Instance* g_instance = nullptr;
constexpr vk::BufferUsageFlags WindowUsage =
    vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eIndirectBuffer;

/// The trial the in place import gets on this driver with the kind of memory the runtime makes (a touched page range of a shared memfd)
bool SharedImportWorks(const Instance& instance) {
    if (!instance.IsExternalMemoryHostSupported()) {
        return false;
    }
    constexpr size_t Bytes = 2u << 20;
    const int fd = memfd_create("tlg-import-trial", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, Bytes) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return false;
    }
    void* view = mmap(nullptr, Bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (view == MAP_FAILED) {
        return false;
    }
    std::memset(view, 1, Bytes);
    bool ok = false;
    const auto device = instance.GetDevice();
    const auto host = device.getMemoryHostPointerPropertiesEXT(vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, view);
    if (host.result == vk::Result::eSuccess && host.value.memoryTypeBits != 0) {
        const vk::ImportMemoryHostPointerInfoEXT import_info{.handleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, .pHostPointer = view};
        auto memory = device.allocateMemory(vk::MemoryAllocateInfo{
            .pNext = &import_info, .allocationSize = Bytes, .memoryTypeIndex = static_cast<u32>(__builtin_ctz(host.value.memoryTypeBits))});
        if (memory.result == vk::Result::eSuccess) {
            device.freeMemory(memory.value);
            ok = true;
        }
    }
    munmap(view, Bytes);
    return ok;
}

/// A host visible, coherent memory type for exportable window buffers: cached first (the CPU reads the game's memory), never the AMD device-coherent kinds
u32 PickType(const Instance& instance) {
    const auto device = instance.GetDevice();
    const vk::ExternalMemoryBufferCreateInfo external{.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT};
    auto buffer = device.createBuffer(vk::BufferCreateInfo{.pNext = &external, .size = 1u << 20, .usage = WindowUsage, .sharingMode = vk::SharingMode::eExclusive});
    if (buffer.result != vk::Result::eSuccess) {
        return ~0u;
    }
    const u32 bits = device.getBufferMemoryRequirements(buffer.value).memoryTypeBits;
    device.destroyBuffer(buffer.value);
    const auto& properties = instance.GetMemoryProperties();
    using F = vk::MemoryPropertyFlagBits;
    const vk::MemoryPropertyFlags avoid = F::eDeviceCoherentAMD | F::eDeviceUncachedAMD;
    for (const vk::MemoryPropertyFlags want : {F::eHostVisible | F::eHostCoherent | F::eHostCached, vk::MemoryPropertyFlags{F::eHostVisible | F::eHostCoherent}}) {
        for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
            const auto flags = properties.memoryTypes[i].propertyFlags;
            if ((bits & (1u << i)) && (flags & want) == want && !(flags & avoid)) {
                return i;
            }
        }
    }
    return ~0u;
}

/// Exportable memory of `bytes` bytes and its dma-buf file; the memory is null on failure
vk::DeviceMemory Allocate(u64 bytes, int& fd) {
    fd = -1;
    const auto device = g_instance->GetDevice();
    const vk::ExportMemoryAllocateInfo export_info{.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT};
    auto memory = device.allocateMemory(vk::MemoryAllocateInfo{.pNext = &export_info, .allocationSize = bytes, .memoryTypeIndex = g_type});
    if (memory.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "GPU pool: allocation of {} MiB failed ({})", bytes >> 20, vk::to_string(memory.result));
        return {};
    }
    auto file = device.getMemoryFdKHR(vk::MemoryGetFdInfoKHR{.memory = memory.value, .handleType = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT});
    if (file.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "GPU pool: export of {} MiB as a dma-buf failed ({})", bytes >> 20, vk::to_string(file.result));
        device.freeMemory(memory.value);
        return {};
    }
    fd = file.value;
    return memory.value;
}

/// The trial of the pool itself: a small exported memory mapped twice at different offsets must show one CPU write at both addresses
bool PoolTrial() {
    constexpr u64 Bytes = 4u << 20, Half = Bytes / 2;
    int fd = -1;
    const vk::DeviceMemory memory = Allocate(Bytes, fd);
    if (!memory) {
        return false;
    }
    bool ok = false;
    void* whole = mmap(nullptr, Bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void* second = mmap(nullptr, Half, PROT_READ | PROT_WRITE, MAP_SHARED, fd, Half);
    if (whole != MAP_FAILED && second != MAP_FAILED) {
        static_cast<volatile u8*>(whole)[Half + 5] = 0x5a;
        ok = static_cast<volatile u8*>(second)[5] == 0x5a;
        if (!ok) {
            LOG_ERROR(Render_Vulkan, "GPU pool: trial: two mappings of the exported memory do not show the same bytes");
        }
    } else {
        LOG_ERROR(Render_Vulkan, "GPU pool: trial: the exported memory cannot be mapped ({})", std::strerror(errno));
    }
    if (whole != MAP_FAILED) {
        munmap(whole, Bytes);
    }
    if (second != MAP_FAILED) {
        munmap(second, Half);
    }
    close(fd);
    g_instance->GetDevice().freeMemory(memory);
    return ok;
}

/// The runtime's provider: called on the game thread that makes the pool (whole mode) or maps an allocation for the GPU for the first time (parts mode)
int Provide(uint64_t bytes, uint64_t phys) {
    const u32 count = g_part_count.load(std::memory_order_relaxed);
    if (count == MaxParts) {
        LOG_ERROR(Render_Vulkan, "GPU pool: more than {} GPU parts asked for", MaxParts);
        return -1;
    }
    int fd = -1;
    const vk::DeviceMemory memory = Allocate(bytes, fd);
    if (!memory) {
        g_reason = "the driver refused a GPU part's allocation or export (see the log)";
        return -1;
    }
    g_parts[count] = Part{.phys = phys, .bytes = bytes, .memory = memory};
    g_part_count.store(count + 1, std::memory_order_release);
    LOG_INFO(Render_Vulkan, "GPU pool: guest memory {:#x} +{} MiB is our memory (memory type {}), handed to the runtime as a dma-buf", phys, bytes >> 20, g_type);
    return fd;
}
#endif
} // namespace

void Setup(const Instance& instance) {
#ifdef _WIN32
    (void)instance;
    g_reason = "not on Windows";
#else
    g_instance = &instance;
    const char* sw = std::getenv("TLG_VKB_GPU_POOL");
    const bool force = sw != nullptr && sw[0] == '1';
    // TLG_VKB_GPU_POOL_WHOLE=1: one GPU block for all of the guest memory, made with it (the way before 2026-11-20, issue 45). Default: GPU memory only for the
    // allocations the game maps for the GPU, made at their first mapping; memory the game maps for the CPU only stays ordinary shared memory.
    const char* whole_sw = std::getenv("TLG_VKB_GPU_POOL_WHOLE");
    const bool whole = whole_sw != nullptr && whole_sw[0] == '1';
    if (sw != nullptr && sw[0] == '0') {
        g_reason = "off (TLG_VKB_GPU_POOL=0)";
    } else if (!instance.IsExternalMemoryDmaBufSupported()) {
        g_reason = "the driver has no dma-buf export (VK_KHR_external_memory_fd, VK_EXT_external_memory_dma_buf)";
    } else if (!force && SharedImportWorks(instance)) {
        g_reason = "not needed: this driver imports shared guest memory in place";
    } else if ((g_type = PickType(instance)) == ~0u) {
        g_reason = "no host visible memory type for exportable buffers";
    } else if (!PoolTrial()) {
        g_reason = "the trial of the pool failed (see the log)";
    } else if (runtime_memory_set_pool_provider(Provide, whole ? 1 : 0) != 0) {
        g_reason = "too late: the guest pool existed before the device";
    } else {
        g_on = true;
        g_whole = whole;
        g_reason = force ? "on (TLG_VKB_GPU_POOL=1)" : "on: this driver cannot import shared guest memory in place";
        LOG_INFO(Render_Vulkan, "GPU pool: {}; {}", g_reason, whole ? "one block for all guest memory (TLG_VKB_GPU_POOL_WHOLE=1)" : "GPU memory only for allocations the game maps for the GPU");
        return;
    }
    if (force || (sw == nullptr && instance.IsExternalMemoryDmaBufSupported() && g_type != ~0u)) {
        LOG_ERROR(Render_Vulkan, "GPU pool: NOT used: {}", g_reason);
    } else {
        LOG_INFO(Render_Vulkan, "GPU pool: not used: {}", g_reason);
    }
#endif
}

bool On() noexcept {
    return g_on;
}
bool Whole() noexcept {
    return g_whole;
}
int PartAt(u64 phys, u64 size, Part& out) noexcept {
    const u32 count = g_part_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        const Part& p = g_parts[i];
        if (phys >= p.phys && phys - p.phys < p.bytes) {
            if (size > p.phys + p.bytes - phys) {
                return -1; // the range leaves the part
            }
            out = p;
            return static_cast<int>(i);
        }
    }
    return -1;
}

void* CommitArena(u64 at, u64 bytes) {
#ifdef _WIN32
    (void)at;
    (void)bytes;
    return nullptr;
#else
    if (!g_on) {
        return nullptr; // the guest pool is not our memory: the arena's own pages are imported like the guest memory
    }
    int fd = -1;
    const vk::DeviceMemory memory = Allocate(bytes, fd);
    if (!memory) {
        LOG_WARNING(Render_Vulkan, "GPU pool: the A18 arena could not be made our memory: its own pages are imported instead (slower)");
        return nullptr;
    }
    void* view = mmap(reinterpret_cast<void*>(at), bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
    close(fd);
    if (view == MAP_FAILED || view != reinterpret_cast<void*>(at)) {
        if (view != MAP_FAILED) {
            munmap(view, bytes);
        }
        g_instance->GetDevice().freeMemory(memory);
        LOG_WARNING(Render_Vulkan, "GPU pool: the A18 arena could not be mapped at {:#x} ({}): its own pages are imported instead (slower)", at,
                    view == MAP_FAILED ? std::strerror(errno) : "other address");
        return nullptr;
    }
    g_arena_memory.store(static_cast<VkDeviceMemory>(memory), std::memory_order_release);
    LOG_INFO(Render_Vulkan, "GPU pool: the A18 arena is our memory too ({} MiB, memory type {}) at {:#x}", bytes >> 20, g_type, at);
    return view;
#endif
}
vk::DeviceMemory ArenaMemory() noexcept {
    return vk::DeviceMemory{g_arena_memory.load(std::memory_order_acquire)};
}
u64 Bytes() noexcept {
    u64 bytes = 0;
    const u32 count = g_part_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        bytes += g_parts[i].bytes;
    }
    return bytes;
}
u32 Parts() noexcept {
    return g_part_count.load(std::memory_order_acquire);
}
u64 Refused() noexcept {
#ifdef _WIN32
    return 0;
#else
    return runtime_memory_gpu_refused(nullptr);
#endif
}
u32 MemoryType() noexcept {
    return g_type;
}
const char* Reason() noexcept {
    return g_reason;
}
u64 ExecDropped() noexcept {
#ifdef _WIN32
    return 0;
#else
    uint64_t dropped = 0;
    runtime_memory_pool_is_gpu(&dropped);
    return dropped;
#endif
}
} // namespace GpuPool

HostImport::HostImport(const Instance& instance_) : instance{instance_} {
    if (instance.IsExternalMemoryHostSupported()) {
        auto properties = instance.GetPhysicalDevice().getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>();
        const u64 import_alignment = properties.get<vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>().minImportedHostPointerAlignment;
        host_pointer = import_alignment != 0 && ChunkBytes % import_alignment == 0;
        if (host_pointer) {
            alignment = import_alignment;
        }
    }
    if (GpuPool::On()) {
        gpu_pool = true;
        available = true;
        LOG_INFO(Render_Vulkan, "in place buffers: guest memory the game maps for the GPU is GPU memory: chunks are bound into its parts");
        return;
    }
    if (!instance.IsExternalMemoryHostSupported()) {
        LOG_INFO(Render_Vulkan, "in place buffers: VK_EXT_external_memory_host is not available");
        return;
    }
    available = host_pointer;
    LOG_INFO(Render_Vulkan, "in place buffers: host pointer import available, alignment {}", alignment);
}

HostImport::~HostImport() {
    const auto device = instance.GetDevice();
    for (auto& chunk : own_chunks) {
        if (chunk.buffer) {
            device.destroyBuffer(chunk.buffer);
        }
        if (chunk.memory) {
            device.freeMemory(chunk.memory);
        }
    }
    for (auto& chunk : chunks) {
        if (chunk.buffer) {
            device.destroyBuffer(chunk.buffer);
        }
        if (chunk.memory) {
            device.freeMemory(chunk.memory);
        }
    }
}

bool HostImport::BindPoolChunk(u32 index, Chunk& chunk, u64 begin, vk::DeviceMemory memory) {
    const auto device = instance.GetDevice();
    const vk::ExternalMemoryBufferCreateInfo external_info{.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT};
    auto buffer = device.createBuffer(vk::BufferCreateInfo{
        .pNext = &external_info,
        .size = chunk.bytes,
        .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eIndirectBuffer,
        .sharingMode = static_cast<vk::SharingMode>(instance.BufferSharing()),
        .queueFamilyIndexCount = instance.BufferFamilyCount(),
        .pQueueFamilyIndices = instance.BufferFamilies(),
    });
    if (buffer.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "in place buffers: pool chunk {}: buffer creation failed ({})", index, vk::to_string(buffer.result));
        return false;
    }
    const auto requirements = device.getBufferMemoryRequirements(buffer.value);
    if (!(requirements.memoryTypeBits & (1u << GpuPool::MemoryType())) || begin % requirements.alignment != 0) {
        LOG_ERROR(Render_Vulkan, "in place buffers: pool chunk {}: the window buffer cannot be bound into the pool (types {:#x}, alignment {})", index, requirements.memoryTypeBits,
                  requirements.alignment);
        device.destroyBuffer(buffer.value);
        return false;
    }
    if (device.bindBufferMemory(buffer.value, memory, begin) != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "in place buffers: pool chunk {}: bind failed", index);
        device.destroyBuffer(buffer.value);
        return false;
    }
    chunk.buffer = buffer.value; // chunk.memory stays null: the pool's (and the arena's) memory lives for the whole run
    imported_bytes.fetch_add(chunk.bytes, std::memory_order_relaxed);
    imported_chunks.fetch_add(1, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "in place buffers: {} chunk {} (backing {:#x}, {} MiB) bound", memory == GpuPool::ArenaMemory() ? "arena" : "pool", index, begin, chunk.bytes >> 20);
    return true;
}

bool HostImport::ImportChunk(u32 index, Chunk& chunk, u8* backing_base, u64 section_bytes, vk::DeviceMemory exported) {
    const u64 begin = u64{index} * ChunkBytes;
    chunk.bytes = std::min(ChunkBytes + OverlapBytes, section_bytes - begin); // the overlap: a range that starts in this chunk and crosses its end is still in one window
    chunk.bytes &= ~(alignment - 1);
    if (chunk.bytes == 0) {
        return false;
    }
    if (exported) {
        return BindPoolChunk(index, chunk, begin, exported); // the section is our exported memory: a window into it at the chunk's offset
    }
    if (!host_pointer) {
        LOG_ERROR(Render_Vulkan, "in place buffers: chunk {} (backing {:#x}): not our memory and the driver cannot import host pointers", index, begin);
        return false;
    }
    u8* pointer = backing_base + begin;
    const auto device = instance.GetDevice();
    const auto host_properties = device.getMemoryHostPointerPropertiesEXT(vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, pointer);
    if (host_properties.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "in place buffers: chunk {} (backing {:#x}): host pointer properties failed ({})", index, begin, vk::to_string(host_properties.result));
        return false;
    }
    const vk::ExternalMemoryBufferCreateInfo external_info{
        .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
    };
    const vk::BufferCreateInfo buffer_info{
        .pNext = &external_info,
        .size = chunk.bytes,
        .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eIndirectBuffer,
        .sharingMode = static_cast<vk::SharingMode>(instance.BufferSharing()),
        .queueFamilyIndexCount = instance.BufferFamilyCount(),
        .pQueueFamilyIndices = instance.BufferFamilies(),
    };
    auto buffer = device.createBuffer(buffer_info);
    if (buffer.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "in place buffers: chunk {}: buffer creation failed ({})", index, vk::to_string(buffer.result));
        return false;
    }
    const auto requirements = device.getBufferMemoryRequirements(buffer.value);
    const u32 bits = host_properties.value.memoryTypeBits & requirements.memoryTypeBits;
    const auto& memory_properties = instance.GetMemoryProperties();
    u32 type = ~0u;
    for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (memory_properties.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eHostVisible)) {
            type = i;
            break;
        }
    }
    if (type == ~0u) {
        LOG_ERROR(Render_Vulkan, "in place buffers: chunk {}: no host visible memory type for the imported pointer", index);
        device.destroyBuffer(buffer.value);
        return false;
    }
    const vk::ImportMemoryHostPointerInfoEXT import_info{
        .handleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
        .pHostPointer = pointer,
    };
    const vk::MemoryAllocateInfo allocate_info{
        .pNext = &import_info,
        .allocationSize = (requirements.size + alignment - 1) & ~(alignment - 1),
        .memoryTypeIndex = type,
    };
    auto memory = device.allocateMemory(allocate_info);
    if (memory.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "in place buffers: chunk {} (backing {:#x}, {} MiB): import failed ({})", index, begin, chunk.bytes >> 20, vk::to_string(memory.result));
        device.destroyBuffer(buffer.value);
        return false;
    }
    if (device.bindBufferMemory(buffer.value, memory.value, 0) != vk::Result::eSuccess) {
        device.destroyBuffer(buffer.value);
        device.freeMemory(memory.value);
        return false;
    }
    chunk.buffer = buffer.value;
    chunk.memory = memory.value;
    imported_bytes.fetch_add(chunk.bytes, std::memory_order_relaxed);
    imported_chunks.fetch_add(1, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "in place buffers: imported chunk {} (backing {:#x}, {} MiB)", index, begin, chunk.bytes >> 20);
    return true;
}

HostImport::Window HostImport::Find(VAddr address, u64 size) {
    if (!available || size == 0) {
        return {};
    }
    // A18 step 3: our own buffer arena (memory we own, outside the guest block): its chunks are bound into the arena's own memory when the GPU pool made it
    // ours (never into the guest pool: that is other memory), else imported from its own pages
    if (u64 own_base = 0, own_bytes = 0; Core::A18::ArenaRange(own_base, own_bytes) && address >= own_base && address + size <= own_base + own_bytes) {
        const u64 offset = address - own_base;
        const u32 index = static_cast<u32>(offset / ChunkBytes);
        if (index >= own_chunks.size()) {
            return {};
        }
        std::scoped_lock lock{mutex};
        Chunk& chunk = own_chunks[index];
        if (!chunk.tried) {
            chunk.tried = true;
            if (!ImportChunk(index, chunk, reinterpret_cast<u8*>(own_base), own_bytes, GpuPool::ArenaMemory())) {
                failed_chunks.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const u64 in_chunk = offset - u64{index} * ChunkBytes;
        if (!chunk.buffer || in_chunk + size > chunk.bytes) {
            return {};
        }
        if (chunk.host == nullptr) {
            chunk.host = reinterpret_cast<const u8*>(address) - in_chunk;
        }
        return {chunk.buffer, in_chunk, chunk.bytes - in_chunk};
    }
    void* base = nullptr;
    u64 offset = 0, section_bytes = 0;
    if (runtime_memory_backing_window(address, size, &base, &offset, &section_bytes) == 0) {
        return {};
    }
    if (gpu_pool) {
        // the chunks of each GPU part start at the part's start; memory outside the parts (mapped for the CPU only) has no window
        GpuPool::Part part;
        const int p = GpuPool::PartAt(offset, size, part);
        if (p < 0) {
            not_gpu_memory.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        offset -= part.phys;
        const u32 local = static_cast<u32>(offset / ChunkBytes);
        if (local >= MaxChunks) {
            not_gpu_memory.fetch_add(1, std::memory_order_relaxed); // (a part is at most 16 GiB, MaxChunks of 256 MiB: not reached)
            return {};
        }
        const u32 index = static_cast<u32>(p) * MaxChunks + local;
        std::scoped_lock lock{mutex};
        Chunk& chunk = chunks[index];
        if (!chunk.tried) {
            chunk.tried = true;
            const u64 begin = u64{local} * ChunkBytes;
            chunk.bytes = std::min(ChunkBytes + OverlapBytes, part.bytes - begin) & ~(alignment - 1);
            if (chunk.bytes == 0 || !BindPoolChunk(index, chunk, begin, part.memory)) {
                failed_chunks.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const u64 in_chunk = offset - u64{local} * ChunkBytes;
        if (!chunk.buffer || in_chunk + size > chunk.bytes) {
            return {};
        }
        if (chunk.host == nullptr) {
            chunk.host = static_cast<const u8*>(base) + part.phys + offset - in_chunk;
        }
        return {chunk.buffer, in_chunk, chunk.bytes - in_chunk};
    }
    const u32 index = static_cast<u32>(offset / ChunkBytes);
    if (index >= MaxChunks) {
        return {};
    }
    std::scoped_lock lock{mutex};
    Chunk& chunk = chunks[index];
    if (!chunk.tried) {
        chunk.tried = true;
        if (!ImportChunk(index, chunk, static_cast<u8*>(base), section_bytes, vk::DeviceMemory{})) {
            failed_chunks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const u64 in_chunk = offset - u64{index} * ChunkBytes;
    if (!chunk.buffer || in_chunk + size > chunk.bytes) {
        return {}; // a range that leaves the chunk's window (longer than the overlap) stays on the ordinary path
    }
    if (chunk.host == nullptr) {
        chunk.host = static_cast<const u8*>(base) + offset - in_chunk;
    }
    return {chunk.buffer, in_chunk, chunk.bytes - in_chunk};
}

const u8* HostImport::HostBytes(VkBuffer buffer, u64 offset, u64 size) {
    if (buffer == VK_NULL_HANDLE) {
        return nullptr;
    }
    std::scoped_lock lock{mutex};
    for (const auto* list : {&chunks[0], &own_chunks[0]}) {
        const size_t n = list == &chunks[0] ? chunks.size() : own_chunks.size();
        for (size_t i = 0; i < n; ++i) {
            const Chunk& c = list[i];
            if (c.buffer && static_cast<VkBuffer>(c.buffer) == buffer) {
                return c.host != nullptr && offset + size <= c.bytes ? c.host + offset : nullptr;
            }
        }
    }
    return nullptr;
}

} // namespace VkbVulkan
