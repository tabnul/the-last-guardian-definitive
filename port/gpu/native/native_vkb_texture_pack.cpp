// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_texture_pack.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <nlohmann/json.hpp>
#include <vk_mem_alloc.h>
#include <xxhash.h>

#include "common/logging/log.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_upload.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "tlg_settings.h"

namespace Core::Vkb::TexturePack {

namespace {

// The normal renderer's figures (vk_texture_pack.cpp), so a pack behaves the same in both renderers
constexpr u64 Budget = 16ull << 30;            ///< most video memory pack images ever take
constexpr u64 LoadShare = 65, ShedShare = 70;  ///< percent of the driver's current budget: load below, free above
constexpr u32 RetrySeconds = 5;                ///< a load put off for lack of room tries again after this
constexpr u64 UploadPerFrame = 256ull << 20;
constexpr u32 MaxLevels = 14;
constexpr u32 ReportSeconds = 60;
// DDS from ps4-texturepack-generator pack_encode.py (texconv): DX10 header, BC7 (colour), BC5 (normal maps) or BC4 (single channel), levels packed from the top
constexpr size_t DdsHeader = 4 + 124 + 20;
constexpr u32 DxgiBc4Unorm = 80, DxgiBc5Unorm = 83, DxgiBc5Snorm = 84;

bool IsSrgb(vk::Format f) {
    return f == vk::Format::eBc1RgbSrgbBlock || f == vk::Format::eBc1RgbaSrgbBlock || f == vk::Format::eBc2SrgbBlock || f == vk::Format::eBc3SrgbBlock ||
           f == vk::Format::eBc7SrgbBlock;
}
bool IsColorBc(vk::Format f) {
    return IsSrgb(f) || f == vk::Format::eBc1RgbUnormBlock || f == vk::Format::eBc1RgbaUnormBlock || f == vk::Format::eBc2UnormBlock ||
           f == vk::Format::eBc3UnormBlock || f == vk::Format::eBc7UnormBlock;
}
/// Formats a pack image keeps as the game has them (no sRGB view): BC5 normal maps, BC4 single channel
bool IsDataBc(vk::Format f) {
    return f == vk::Format::eBc5SnormBlock || f == vk::Format::eBc5UnormBlock || f == vk::Format::eBc4UnormBlock;
}

struct Entry {
    u64 key = 0;
    std::string path;
    int pack = 0;
    u32 width = 0, height = 0;
    /// Unloaded -> Loading (queued, read by the worker, waiting in `done`) -> Uploading (Tick, outside the lock) -> Ready; Failed for good (a broken file)
    enum class State { Unloaded, Loading, Uploading, Ready, Failed } state = State::Unloaded;
    bool wanted = false; ///< a lookup asked for it: Tick loads it again after a put-off (a still scene does not look it up again: binds are memoized)
    std::vector<u8> file;
    vk::Image image{};
    VmaAllocation allocation{};
    u32 levels = 0;
    vk::Format format = vk::Format::eBc7UnormBlock;
    u64 bytes = 0;
    u32 last_used = 0; ///< `now` of the last lookup
    u32 retry_at = 0;  ///< `now` from which an Unloaded entry may load again (no room before)
    std::vector<std::tuple<vk::ImageViewType, vk::Format, vk::ComponentMapping, vk::ImageView>> views;
};

/// A pack image (and its views) to free once the GPU is done with it; handed to the objects module outside our lock
struct Retired {
    vk::Image image{};
    VmaAllocation allocation{};
    std::vector<vk::ImageView> views;
};

/// What the worker thread shares: made once and never destroyed, so the worker (detached) never meets a destroyed object at exit
struct Shared {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::deque<std::shared_ptr<Entry>> queue, done;
    std::unordered_map<u64, std::shared_ptr<Entry>> entries;
    std::unordered_map<u64, u32> held; ///< keys of the live game textures, by how many hold each
    std::vector<Retired> retired;      ///< freed under the lock, handed on by Tick
};
Shared& g = *new Shared;
std::mutex& mutex = g.mutex;
auto& entries = g.entries;
auto& held = g.held;
auto& queue = g.queue;
auto& done = g.done;
auto& retired = g.retired;
bool worker_started = false;

const VkbVulkan::Instance* instance = nullptr;
VmaPool pool = VK_NULL_HANDLE; ///< pack images only: freed ones empty whole blocks, which VMA gives back to the driver
bool pool_tried = false;
std::atomic<int> active{0}; ///< the pack on (1-based, as texture_pack), 0 = off
int setting = 0;            ///< texture_pack as last followed
u64 resident_bytes = 0, room = 0;
const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
u32 now = 0, last_report = 0;
std::atomic<u64> c_hashed{0}, c_unreadable{0}, c_swaps{0}, c_no_entry{0}, c_not_ready{0}, c_failed_lookups{0}, c_loaded{0}, c_load_failed{0}, c_no_room{0},
    c_shed{0}, c_freed_unheld{0}, c_switches{0}, c_bytes_uploaded{0}, c_retried{0}, c_make_failed{0};
/// refused lookups by reason: a view of a part of the texture, a format the pack image cannot stand in for, the view could not be made
std::atomic<u64> c_refused_part{0}, c_refused_format{0}, c_refused_view_failed{0};
/// cost (principle 11): time hashing tops (any thread), time uploading pack images in the objects tick (total and the largest one frame)
std::atomic<u64> c_hash_ns{0}, c_upload_ns{0}, c_upload_ns_max{0};

u64 Ns() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// Reads queued pack files off the recording thread (the normal renderer's TexturePack::Worker); detached, runs until the process ends
void Work() {
    for (;;) {
        std::shared_ptr<Entry> entry;
        {
            std::unique_lock lock{mutex};
            g.wake.wait(lock, [] { return !queue.empty(); });
            entry = std::move(queue.front());
            queue.pop_front();
        }
        std::vector<u8> file;
        if (std::ifstream in{entry->path, std::ios::binary | std::ios::ate}) {
            file.resize(static_cast<size_t>(in.tellg()));
            in.seekg(0);
            in.read(reinterpret_cast<char*>(file.data()), static_cast<std::streamsize>(file.size()));
            if (!in) {
                file.clear();
            }
        }
        std::scoped_lock lock{mutex};
        entry->file = std::move(file);
        done.push_back(std::move(entry));
    }
}

/// Frees the pack image of `entry` once the GPU is done with the frames that may sample it (lock held); it loads again on use
void Free(Entry& entry) {
    Retired r{entry.image, entry.allocation, {}};
    for (const auto& view : entry.views) {
        r.views.push_back(std::get<3>(view));
    }
    retired.push_back(std::move(r));
    entry.image = vk::Image{};
    entry.allocation = {};
    entry.views.clear();
    entry.state = Entry::State::Unloaded;
    resident_bytes -= entry.bytes;
}

bool UpdateRoom();

void Switch(int pack) {
    for (auto& [key, entry] : entries) {
        if (entry->state == Entry::State::Ready) {
            Free(*entry);
        }
    }
    entries.clear(); // an entry still being read or uploaded is no longer in `entries`: Tick drops it (Current)
    queue.clear();
    done.clear();
    resident_bytes = 0;
    room = 0;
    last_report = now;
    active.store(pack, std::memory_order_release);
    c_switches.fetch_add(1, std::memory_order_relaxed);
    const std::string dir = pack > 0 ? TlgSettings::TexturePackDir(pack) : std::string{};
    if (dir.empty()) {
        active.store(0, std::memory_order_release);
        LOG_INFO(Render_Vulkan, "vkb: texture pack off");
        return;
    }
    std::ifstream index{dir + "/index.txt"};
    std::string line;
    while (std::getline(index, line)) {
        unsigned long long key = 0;
        int path_start = 0;
        auto entry = std::make_shared<Entry>();
        // the path is the rest of the line: some game file names contain spaces
        if (std::sscanf(line.c_str(), "%llx %u %u %n", &key, &entry->width, &entry->height, &path_start) == 3 && path_start > 0 &&
            static_cast<size_t>(path_start) < line.size() && entry->width > 0 && entry->height > 0) {
            entry->path = dir + "/" + line.substr(static_cast<size_t>(path_start));
            if (entry->path.back() == '\r') {
                entry->path.pop_back();
            }
            entry->pack = pack;
            entry->key = key;
            entries.emplace(key, std::move(entry));
        }
    }
    if (entries.empty()) {
        LOG_WARNING(Render_Vulkan, "vkb: texture pack {}: no entries (index.txt missing or empty); the game's textures stay", dir);
        return;
    }
    if (!worker_started) {
        worker_started = true;
        std::thread{Work}.detach();
    }
    UpdateRoom();
    LOG_INFO(Render_Vulkan, "vkb: texture pack {}: {} entries, room {} MB", dir, entries.size(), room >> 20);
}

/// Whether `entry` is still the entry of its key in the pack that is on (a pack switch replaces every entry; lock held)
bool Current(const std::shared_ptr<Entry>& entry) {
    if (entry->pack != active.load(std::memory_order_relaxed)) {
        return false;
    }
    const auto it = entries.find(entry->key);
    return it != entries.end() && it->second == entry;
}

/// Once a second with a pack on: how much more the pack may load, from the video memory the driver reports; frees the least recently looked-up pack images
/// when the game needs the memory back (the normal renderer's TexturePack::UpdateRoom). True when an image was freed.
bool UpdateRoom() {
    if (!instance->CanReportMemoryUsage()) {
        const u64 limit = std::min(Budget, instance->GetTotalMemoryBudget() / 3); // no live figures from the driver: a third of the start-up budget
        room = limit > resident_bytes ? limit - resident_bytes : 0;
        return false;
    }
    static const u64 forced = [] { // TLG_TEXPACK_BUDGET_MB=N (tests): act as if the driver's budget were N MB
        const char* e = std::getenv("TLG_TEXPACK_BUDGET_MB");
        return e != nullptr && *e != 0 ? std::strtoull(e, nullptr, 10) << 20 : 0;
    }();
    const u64 budget = forced != 0 ? forced : instance->GetDeviceMemoryBudgetNow();
    const u64 usage = instance->GetDeviceMemoryUsage(); // pack images included (freed ones until the GPU is done with them, as in the normal renderer)
    const u64 load_limit = budget / 100 * LoadShare, shed_limit = budget / 100 * ShedShare;
    room = std::min(load_limit > usage ? load_limit - usage : 0, Budget > resident_bytes ? Budget - resident_bytes : 0);
    if (usage <= shed_limit) {
        return false;
    }
    std::vector<Entry*> ready;
    for (auto& [key, entry] : entries) {
        if (entry->state == Entry::State::Ready) {
            ready.push_back(entry.get());
        }
    }
    std::sort(ready.begin(), ready.end(), [](const Entry* a, const Entry* b) { return a->last_used < b->last_used; });
    u64 freed = 0;
    for (Entry* entry : ready) {
        if (freed >= usage - load_limit) {
            break;
        }
        freed += entry->bytes;
        entry->retry_at = now + RetrySeconds;
        Free(*entry);
        c_shed.fetch_add(1, std::memory_order_relaxed);
    }
    return freed != 0;
}

/// About the bytes of an entry's pack image (BC7 or BC5: a byte a pixel, BC4 half; its levels a third more), before its file is read
u64 Estimate(const Entry& entry) {
    return u64{entry.width} * entry.height / 3 * 4 / (entry.format == vk::Format::eBc4UnormBlock ? 2 : 1);
}

/// Starts the load of an entry (lock held)
void Queue(const std::shared_ptr<Entry>& entry) {
    entry->state = Entry::State::Loading;
    queue.push_back(entry);
    g.wake.notify_one();
}

/// A read pack file, checked and given room, waiting for its upload outside the lock
struct Pending {
    std::shared_ptr<Entry> entry;
    std::vector<u8> file;
    u32 levels{};
    u64 total{};
    std::array<vk::BufferImageCopy, MaxLevels> copies{};
};

/// Checks a read file and reserves its room (lock held); false: dropped (counted), put off or failed
bool Prepare(const std::shared_ptr<Entry>& entry, Pending& out) {
    std::vector<u8> file = std::move(entry->file);
    entry->file = {};
    u32 levels = 1, dxgi = 0;
    if (file.size() > DdsHeader && std::memcmp(file.data(), "DDS ", 4) == 0) {
        std::memcpy(&levels, file.data() + 28, 4);
        std::memcpy(&dxgi, file.data() + 128, 4);
    }
    entry->format = dxgi == DxgiBc5Snorm ? vk::Format::eBc5SnormBlock
                    : dxgi == DxgiBc5Unorm ? vk::Format::eBc5UnormBlock
                    : dxgi == DxgiBc4Unorm ? vk::Format::eBc4UnormBlock
                                           : vk::Format::eBc7UnormBlock;
    const u32 block_bytes = entry->format == vk::Format::eBc4UnormBlock ? 8 : 16;
    levels = std::clamp(levels, 1u, MaxLevels);
    u64 total = 0;
    for (u32 m = 0; m < levels; ++m) {
        const u32 w = std::max(entry->width >> m, 1u), h = std::max(entry->height >> m, 1u);
        out.copies[m] = {.bufferOffset = total, .imageSubresource = {vk::ImageAspectFlagBits::eColor, m, 0, 1}, .imageExtent = {w, h, 1}};
        total += u64{(w + 3) / 4} * ((h + 3) / 4) * block_bytes;
    }
    if (file.size() < DdsHeader + total) {
        entry->state = Entry::State::Failed;
        c_load_failed.fetch_add(1, std::memory_order_relaxed);
        LOG_WARNING(Render_Vulkan, "vkb: texture pack file {} could not be read or is shorter than its index line says: the game's texture stays", entry->path);
        return false;
    }
    if (total > room) { // no room now: the game's texture stays; Tick tries again later (counted)
        entry->state = Entry::State::Unloaded;
        entry->retry_at = now + RetrySeconds;
        c_no_room.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    room -= total;
    entry->state = Entry::State::Uploading;
    out = Pending{entry, std::move(file), levels, total, out.copies};
    return true;
}

/// One checked file into a pack image, uploaded through the batch (left GENERAL); outside the lock (the lookups go on meanwhile)
bool UploadImage(Pending& p) {
    Entry& entry = *p.entry;
    const vk::ImageCreateInfo ci{
        .flags = vk::ImageCreateFlagBits::eMutableFormat, // read as BC7 sRGB or UNORM, as the game's view asks
        .imageType = vk::ImageType::e2D,
        .format = entry.format,
        .extent = {entry.width, entry.height, 1},
        .mipLevels = p.levels,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = instance->ImageSharing(),
        .queueFamilyIndexCount = instance->ImageFamilyCount(),
        .pQueueFamilyIndices = instance->ImageFamilies(),
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const VkImageCreateInfo ci_raw = static_cast<VkImageCreateInfo>(ci);
    VmaAllocationCreateInfo alloc_ci{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    alloc_ci.pool = pool;
    VkImage raw{};
    VmaAllocation allocation{};
    if (vmaCreateImage(instance->GetAllocator(), &ci_raw, &alloc_ci, &raw, &allocation, nullptr) != VK_SUCCESS) {
        return false;
    }
    if (!Upload::PictureContents(vk::Image{raw}, std::span<const u8>{p.file.data() + DdsHeader, static_cast<size_t>(p.total)}, std::span{p.copies.data(), p.levels})) {
        vmaDestroyImage(instance->GetAllocator(), raw, allocation);
        return false;
    }
    entry.image = vk::Image{raw};
    entry.allocation = allocation;
    return true;
}

void MakePool() { // (lock held, once)
    pool_tried = true;
    const VkImageCreateInfo sample{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                   .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                   .imageType = VK_IMAGE_TYPE_2D,
                                   .format = VK_FORMAT_BC7_UNORM_BLOCK,
                                   .extent = {256, 256, 1},
                                   .mipLevels = 1,
                                   .arrayLayers = 1,
                                   .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VmaPoolCreateInfo pool_ci{};
    if (vmaFindMemoryTypeIndexForImageInfo(instance->GetAllocator(), &sample, &alloc, &pool_ci.memoryTypeIndex) != VK_SUCCESS ||
        vmaCreatePool(instance->GetAllocator(), &pool_ci, &pool) != VK_SUCCESS) {
        pool = VK_NULL_HANDLE; // the default pools still work, only without giving memory back
    }
}

} // namespace

bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TEXTURE_PACK"); return e == nullptr || e[0] != '0'; }();
    return on;
}

bool Candidate(vk::Format format, bool is_2d, u32 layers) {
    // with no pack folder installed nothing is hashed (the list of packs is read once, as the menu's)
    static const bool installed = !TlgSettings::TexturePackNames().empty();
    return On() && installed && is_2d && layers == 1 && (IsColorBc(format) || IsDataBc(format));
}

u64 Key(std::span<const u8> top) {
    if (top.empty()) {
        c_unreadable.fetch_add(1, std::memory_order_relaxed); // the texture's layout could not be derived, or the file read was shorter than its top
        return 0;
    }
    const u64 t0 = Ns();
    const u64 key = XXH3_64bits(top.data(), top.size());
    c_hash_ns.fetch_add(Ns() - t0, std::memory_order_relaxed);
    c_hashed.fetch_add(1, std::memory_order_relaxed);
    return key;
}

void Hold(u64 before, u64 after) {
    if (before == after) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (before != 0) {
        if (const auto it = held.find(before); it != held.end() && --it->second == 0) {
            held.erase(it);
        }
    }
    if (after != 0) {
        ++held[after];
    }
}

bool Tick(const VkbVulkan::Instance& instance_) {
    if (!On()) {
        return false;
    }
    bool changed = false;
    std::vector<Pending> pending;
    {
        std::scoped_lock lock{mutex};
        instance = &instance_;
        const int want = TlgSettings::Get().texture_pack.load();
        if (want != setting) {
            setting = want;
            Switch(want);
            changed = true;
        }
        const u32 seconds = static_cast<u32>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count());
        if (seconds != now) {
            now = seconds;
            bool freed = false;
            if (active.load(std::memory_order_relaxed) != 0) {
                freed = UpdateRoom();
            }
            for (auto& [key, entry] : entries) {
                const bool is_held = held.contains(key);
                if (entry->state == Entry::State::Ready && !is_held) { // a pack image whose key no live game texture holds any more goes with them
                    Free(*entry);
                    entry->wanted = false;
                    c_freed_unheld.fetch_add(1, std::memory_order_relaxed);
                    freed = true;
                } else if (entry->state == Entry::State::Unloaded && entry->wanted && is_held && room >= Estimate(*entry) && now >= entry->retry_at) {
                    Queue(entry); // put off for room (or freed for the game) and still held: loads again without waiting for a new lookup
                    c_retried.fetch_add(1, std::memory_order_relaxed);
                } else if (!is_held) {
                    entry->wanted = false;
                }
            }
            changed = changed || freed;
        }
        u64 budget_left = UploadPerFrame;
        while (!done.empty() && budget_left > 0) {
            std::shared_ptr<Entry> entry = std::move(done.front());
            done.pop_front();
            if (!Current(entry) || entry->state != Entry::State::Loading) {
                continue; // a load of a pack switched away (also away and back while it was read)
            }
            if (!held.contains(entry->key)) {
                entry->state = Entry::State::Unloaded; // its textures went while it was read
                entry->wanted = false;
                entry->file = {};
                continue;
            }
            if (pool == VK_NULL_HANDLE && !pool_tried) {
                MakePool();
            }
            budget_left -= std::min(budget_left, static_cast<u64>(entry->file.size()));
            Pending p;
            if (Prepare(entry, p)) {
                pending.push_back(std::move(p));
            }
        }
    }
    // the uploads outside the lock: lookups on the drawing threads go on meanwhile
    std::vector<std::pair<Pending*, bool>> made;
    const u64 t0 = pending.empty() ? 0 : Ns();
    for (Pending& p : pending) {
        made.emplace_back(&p, UploadImage(p));
    }
    if (!pending.empty()) {
        const u64 ns = Ns() - t0;
        c_upload_ns.fetch_add(ns, std::memory_order_relaxed);
        u64 max = c_upload_ns_max.load(std::memory_order_relaxed);
        while (ns > max && !c_upload_ns_max.compare_exchange_weak(max, ns, std::memory_order_relaxed)) {
        }
    }
    std::vector<Retired> to_free;
    {
        std::scoped_lock lock{mutex};
        for (auto& [p, ok] : made) {
            Entry& entry = *p->entry;
            if (!ok) { // the image or its staging buffer could not be made now (out of memory): tries again later, counted apart from "no room"
                entry.state = Entry::State::Unloaded;
                entry.retry_at = now + RetrySeconds;
                room += p->total; // the reserved room was not used
                c_make_failed.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (!Current(p->entry) || entry.state != Entry::State::Uploading) {
                retired.push_back({entry.image, entry.allocation, {}}); // switched away during the upload
                entry.image = vk::Image{};
                entry.allocation = {};
                continue;
            }
            entry.levels = p->levels;
            entry.bytes = p->total;
            entry.last_used = now;
            entry.state = Entry::State::Ready;
            resident_bytes += p->total;
            c_loaded.fetch_add(1, std::memory_order_relaxed);
            c_bytes_uploaded.fetch_add(p->total, std::memory_order_relaxed);
            changed = true;
            static const bool log = std::getenv("TLG_TEXPACK_LOG") != nullptr;
            if (log) {
                LOG_INFO(Render_Vulkan, "vkb: texture pack loaded {}", entry.path);
            }
        }
        if (active.load(std::memory_order_relaxed) != 0 && now >= last_report + ReportSeconds) {
            last_report = now;
            LOG_INFO(Render_Vulkan, "vkb: texture pack: {} lookups swapped, {} without entry, {} not loaded yet, {} refused, {} loaded, {} MB resident, {} MB room, "
                                    "{} put off for room, {} image or staging not made, {} freed for the game, {} freed with their textures, {} files failed",
                     c_swaps.load(), c_no_entry.load(), c_not_ready.load(), c_refused_part.load() + c_refused_format.load() + c_refused_view_failed.load(),
                     c_loaded.load(), resident_bytes >> 20, room >> 20, c_no_room.load(), c_make_failed.load(), c_shed.load(), c_freed_unheld.load(),
                     c_load_failed.load());
        }
        to_free = std::move(retired);
        retired.clear();
    }
    for (Retired& r : to_free) { // once the GPU has done the submit that may use them, as deleted engine objects
        for (const vk::ImageView view : r.views) {
            RetireView(view);
        }
        RetireImage(r.image, r.allocation);
    }
    return changed;
}

bool Active() {
    return active.load(std::memory_order_acquire) != 0;
}

vk::ImageView View(u64 key, u64 texture_id, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components, const vk::ImageSubresourceRange& range,
                   u32 image_mips, vk::Image* image) {
    std::scoped_lock lock{mutex};
    if (active.load(std::memory_order_relaxed) == 0 || instance == nullptr) {
        return {};
    }
    const auto it = entries.find(key);
    if (it == entries.end()) {
        c_no_entry.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    Entry& entry = *it->second;
    entry.last_used = now;
    entry.wanted = true;
    // without room the file is not even read: the game's texture stays until room frees up (Tick tries again)
    if (entry.state == Entry::State::Unloaded && room > 0 && now >= entry.retry_at) {
        Queue(it->second);
    }
    if (entry.state == Entry::State::Failed) {
        c_failed_lookups.fetch_add(1, std::memory_order_relaxed); // a broken pack file: the game's texture for good (named once in the log)
        return {};
    }
    if (entry.state != Entry::State::Ready) {
        c_not_ready.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    // whole-texture 2D views only, as the normal renderer (TexturePack::View): a part of the levels or a later layer has no counterpart in the pack image
    const u32 levels = range.levelCount == VK_REMAINING_MIP_LEVELS ? image_mips : range.levelCount;
    const bool layer_ok = range.baseArrayLayer == 0 && (range.layerCount == 1 || range.layerCount == VK_REMAINING_ARRAY_LAYERS);
    if ((type != vk::ImageViewType::e2D && type != vk::ImageViewType::e2DArray) || range.baseMipLevel != 0 || levels < image_mips || !layer_ok) {
        c_refused_part.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    // a colour pack image stands in for a colour texture (in its sRGB or linear reading); a normal map or single-channel one only for the same format
    if (IsDataBc(entry.format) ? format != entry.format : !IsColorBc(format)) {
        c_refused_format.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    vk::ComponentMapping mapping = components;
    if (format == vk::Format::eBc1RgbUnormBlock || format == vk::Format::eBc1RgbSrgbBlock) {
        mapping.a = vk::ComponentSwizzle::eOne; // the game's texture has no alpha; the pack image's is opaque anyway
    }
    static const bool tint = std::getenv("TLG_TEXPACK_TINT") != nullptr; // test: pack colour images show with red and blue swapped (as the normal renderer's)
    if (tint && !IsDataBc(entry.format)) {
        // the new engine's views can say "identity" per channel: name the channels first, or the swap changes nothing
        const auto named = [](vk::ComponentSwizzle c, vk::ComponentSwizzle self) { return c == vk::ComponentSwizzle::eIdentity ? self : c; };
        mapping.r = named(mapping.r, vk::ComponentSwizzle::eR);
        mapping.b = named(mapping.b, vk::ComponentSwizzle::eB);
        std::swap(mapping.r, mapping.b);
    }
    const vk::Format view_format = IsDataBc(entry.format) ? entry.format : IsSrgb(format) ? vk::Format::eBc7SrgbBlock : vk::Format::eBc7UnormBlock;
    c_swaps.fetch_add(1, std::memory_order_relaxed);
    if (image != nullptr) {
        *image = entry.image;
    }
    static const bool log = std::getenv("TLG_TEXPACK_LOG") != nullptr; // debug: each texture the pack stands in for, once
    if (log) {
        static std::unordered_set<u64> logged;
        if (logged.insert(texture_id ^ (u64{static_cast<u32>(type)} << 56)).second) {
            LOG_INFO(Render_Vulkan, "vkb: texture pack image {} shown for texture id {} ({}, view {})", entry.path, texture_id, vk::to_string(format), vk::to_string(type));
        }
    }
    for (const auto& [t, f, c, view] : entry.views) {
        if (t == type && f == view_format && c == mapping) {
            return view;
        }
    }
    const auto [result, view] = instance->GetDevice().createImageView({.image = entry.image,
                                                                       .viewType = type,
                                                                       .format = view_format,
                                                                       .components = mapping,
                                                                       .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, entry.levels, 0, 1}});
    if (result != vk::Result::eSuccess) {
        c_swaps.fetch_sub(1, std::memory_order_relaxed);
        c_refused_view_failed.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    entry.views.emplace_back(type, view_format, mapping, view);
    return view;
}

nlohmann::json Report() {
    std::scoped_lock lock{mutex};
    u64 ready = 0;
    for (const auto& [key, entry] : entries) {
        ready += entry->state == Entry::State::Ready;
    }
    return {{"on", On()},
            {"pack", active.load()},
            {"entries", entries.size()},
            {"images_resident", ready},
            {"mb_resident", resident_bytes >> 20},
            {"mb_room", room >> 20},
            {"keys_held", held.size()},
            {"tops_hashed", c_hashed.load()},
            {"tops_unreadable", c_unreadable.load()},
            {"swapped_lookups", c_swaps.load()},
            {"lookups_without_entry", c_no_entry.load()},
            {"lookups_not_loaded_yet", c_not_ready.load()},
            {"lookups_of_failed_files", c_failed_lookups.load()},
            {"loads_retried", c_retried.load()},
            {"hash_ms", c_hash_ns.load() / 1000000.0},
            {"upload_ms", c_upload_ns.load() / 1000000.0},
            {"upload_ms_max_frame", c_upload_ns_max.load() / 1000000.0},
            {"refused_lookups", {{"part_of_texture", c_refused_part.load()}, {"format", c_refused_format.load()}, {"view_failed", c_refused_view_failed.load()}}},
            {"loaded", c_loaded.load()},
            {"mb_uploaded", c_bytes_uploaded.load() >> 20},
            {"load_failed", c_load_failed.load()},
            {"put_off_for_room", c_no_room.load()},
            {"image_or_staging_not_made", c_make_failed.load()},
            {"freed_for_the_game", c_shed.load()},
            {"freed_with_their_textures", c_freed_unheld.load()},
            {"switches", c_switches.load()}};
}

} // namespace Core::Vkb::TexturePack
