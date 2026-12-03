// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_xbox_pad.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <tuple>
#include <unordered_set>
#include <vector>
#include <nlohmann/json.hpp>
#include <vk_mem_alloc.h>
#include <xxhash.h>

#include "common/logging/log.h"
#include "native/native_vkb_upload.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "tlg_settings.h"

// The built-in Xbox pictures: embedded once, by the normal renderer's vk_texture_pack.cpp (TLG_EMBED, the same library), read here.
extern "C" const unsigned char tlg_pad_xbox_dds[];
extern "C" const unsigned char tlg_pad_xbox_dds_end[];
extern "C" const unsigned char tlg_pad_xbox_controls_dds[];
extern "C" const unsigned char tlg_pad_xbox_controls_dds_end[];

namespace Core::Vkb::XboxPad {

namespace {

/// The game's pad pictures and ours: the same table as vk_texture_pack.cpp XboxPictures (keys: XXH3 of the game's top level)
struct Picture {
    u64 key;
    u64 top_bytes; ///< the length of the game's top level in its memory layout (only tops of such a length are hashed)
    const unsigned char* begin;
    const unsigned char* end;
    const char* name;
};
const Picture Pictures[] = {
    // Button hints: game/textures/ui/alert/guide_controller_base_bc7 (256x128); ours is 512x256.
    {0x4641711da2e67237ull, 256 / 4 * 128 / 4 * 16, tlg_pad_xbox_dds, tlg_pad_xbox_dds_end, "button hints"},
    // Options > Controls: game/textures/ui/gamemenu/sys_option_item_guide_padimage (a 1920x1080 texture; its memory holds 1088 rows), as in the file and as the
    // running game holds it.
    {0xa31d94e31031029eull, 1920 / 4 * 1088 / 4 * 16, tlg_pad_xbox_controls_dds, tlg_pad_xbox_controls_dds_end, "Controls screen"},
    {0x9e20a9967275538full, 1920 / 4 * 1088 / 4 * 16, tlg_pad_xbox_controls_dds, tlg_pad_xbox_controls_dds_end, "Controls screen"},
};
constexpr size_t PictureCount = sizeof(Pictures) / sizeof(Pictures[0]);

/// Our image of one built-in picture (shared by the keys that name the same file)
struct Ours {
    const unsigned char* begin{};
    vk::Image image{};
    VmaAllocation allocation{};
    u32 width{}, height{}, mips{};
    bool failed{};
    std::vector<std::tuple<vk::ImageViewType, vk::Format, vk::ComponentMapping, vk::ImageView>> views;
};

std::mutex mutex;
const VkbVulkan::Instance* instance = nullptr;
std::vector<Ours> ours; ///< made at the first need, never freed (3 MB)
bool setting = false;   ///< XboxIcons() as last read
std::atomic<bool> active{false};
std::unordered_set<u64> logged; ///< texture ids whose swap was named in the log
std::atomic<u64> c_keyed{0}, c_hashed{0}, c_unreadable{0}, c_swaps{0}, c_load_failed{0}, c_switches{0};
/// refused lookups by reason: no picture for the key (it failed to load), a view of a part of the texture, a format other than BC7, the view could not be made
std::atomic<u64> c_refused_no_picture{0}, c_refused_part{0}, c_refused_format{0}, c_refused_view_failed{0};

Ours* Find(u64 key) {
    for (const Picture& p : Pictures) {
        if (p.key == key) {
            for (Ours& o : ours) {
                if (o.begin == p.begin) {
                    return o.failed ? nullptr : &o;
                }
            }
        }
    }
    return nullptr;
}

const char* NameOf(u64 key) {
    for (const Picture& p : Pictures) {
        if (p.key == key) {
            return p.name;
        }
    }
    return "?";
}

/// One built-in DDS (DX10 header, BC7, a full chain of levels) into our image, uploaded through the batch (left GENERAL)
bool Make(Ours& o, const unsigned char* begin, const unsigned char* end, const char* name) {
    o.begin = begin;
    const size_t size = static_cast<size_t>(end - begin);
    constexpr size_t Header = 4 + 124 + 20;
    u32 h[8]{}, dxgi = 0;
    if (size < Header || std::memcmp(begin, "DDS ", 4) != 0 || std::memcmp(begin + 84, "DX10", 4) != 0) {
        return false;
    }
    std::memcpy(h, begin + 4, sizeof(h));
    std::memcpy(&dxgi, begin + 128, sizeof(dxgi));
    o.height = h[2], o.width = h[3], o.mips = std::max(h[6], 1u);
    if (dxgi != 98 || o.width == 0 || o.height == 0 || o.mips > 16) { // DXGI_FORMAT_BC7_UNORM
        return false;
    }
    std::vector<vk::BufferImageCopy> copies;
    u64 offset = 0;
    for (u32 m = 0; m < o.mips; ++m) {
        const u32 w = std::max(o.width >> m, 1u), hh = std::max(o.height >> m, 1u);
        copies.push_back({.bufferOffset = offset,
                          .imageSubresource = {vk::ImageAspectFlagBits::eColor, m, 0, 1},
                          .imageExtent = {w, hh, 1}});
        offset += u64{(w + 3) / 4} * ((hh + 3) / 4) * 16;
    }
    if (Header + offset > size) {
        return false;
    }
    const vk::ImageCreateInfo ci{
        .flags = vk::ImageCreateFlagBits::eMutableFormat, // read as BC7 sRGB or UNORM, as the game's view asks
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eBc7UnormBlock,
        .extent = {o.width, o.height, 1},
        .mipLevels = o.mips,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const VkImageCreateInfo ci_raw = static_cast<VkImageCreateInfo>(ci);
    const VmaAllocationCreateInfo alloc_ci{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage raw{};
    if (vmaCreateImage(instance->GetAllocator(), &ci_raw, &alloc_ci, &raw, &o.allocation, nullptr) != VK_SUCCESS) {
        return false;
    }
    o.image = vk::Image{raw};
    if (!Upload::PictureContents(o.image, std::span<const u8>{begin + Header, static_cast<size_t>(offset)}, copies)) {
        vmaDestroyImage(instance->GetAllocator(), raw, o.allocation);
        o.image = vk::Image{};
        return false;
    }
    LOG_INFO(Render_Vulkan, "vkb: Xbox pad picture ({}) made: {}x{}, {} levels", name, o.width, o.height, o.mips);
    return true;
}

} // namespace

bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_XBOX_PAD"); return e == nullptr || e[0] != '0'; }();
    return on;
}

bool Candidate(vk::Format format, bool is_2d, u32 layers) {
    return On() && is_2d && layers == 1 && (format == vk::Format::eBc7UnormBlock || format == vk::Format::eBc7SrgbBlock);
}

u64 Key(std::span<const u8> top) {
    if (top.empty()) {
        c_unreadable.fetch_add(1, std::memory_order_relaxed); // the texture's layout could not be derived, or the file read was shorter than its top
        return 0;
    }
    // the size of the hashed range is part of the key: a top of another length is none of the game pictures (the texture's described size is not used:
    // the Controls picture is a 1920x1080 texture over 1088 rows of memory)
    if (std::none_of(std::begin(Pictures), std::end(Pictures), [&](const Picture& p) { return p.top_bytes == top.size(); })) {
        return 0;
    }
    c_hashed.fetch_add(1, std::memory_order_relaxed);
    const u64 key = XXH3_64bits(top.data(), top.size());
    for (const Picture& p : Pictures) {
        if (p.key == key) {
            return key;
        }
    }
    return 0;
}

void NoteKeyed(u64 key) {
    c_keyed.fetch_add(1, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "vkb: a texture holds the game's pad picture ({}); Xbox icons {}", NameOf(key), active.load() ? "on" : "off");
}

bool Tick(const VkbVulkan::Instance& instance_) {
    if (!On()) {
        return false;
    }
    const bool want = TlgSettings::Get().XboxIcons();
    std::scoped_lock lock{mutex};
    if (want == setting) {
        return false;
    }
    setting = want;
    instance = &instance_;
    if (want && ours.empty()) {
        ours.resize(PictureCount);
        for (size_t i = 0; i < PictureCount; ++i) {
            const Picture& p = Pictures[i];
            bool shared = false;
            for (size_t j = 0; j < i; ++j) {
                shared = shared || Pictures[j].begin == p.begin;
            }
            if (shared) {
                ours[i].begin = nullptr; // the same file as an earlier key: Find() takes the first
                continue;
            }
            if (!Make(ours[i], p.begin, p.end, p.name)) {
                ours[i].failed = true;
                c_load_failed.fetch_add(1, std::memory_order_relaxed);
                LOG_ERROR(Render_Vulkan, "vkb: Xbox pad picture ({}) could not be made: the game's picture stays", p.name);
            }
        }
    }
    active.store(want, std::memory_order_release);
    c_switches.fetch_add(1, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "vkb: button icons {}: the game's pad pictures are {}", want ? "Xbox" : "PlayStation", want ? "swapped for ours" : "shown as they are");
    return true;
}

bool Active() {
    return active.load(std::memory_order_acquire);
}

vk::ImageView View(u64 key, u64 texture_id, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components, const vk::ImageSubresourceRange& range,
                   u32 image_mips, vk::Image* image) {
    std::scoped_lock lock{mutex};
    Ours* o = Find(key);
    if (o == nullptr || instance == nullptr) {
        c_refused_no_picture.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    // whole-texture 2D views only, as the normal renderer (TexturePack::View): a part of the levels or a later layer has no counterpart in our picture
    const u32 levels = range.levelCount == VK_REMAINING_MIP_LEVELS ? image_mips : range.levelCount;
    const bool layer_ok = range.baseArrayLayer == 0 && (range.layerCount == 1 || range.layerCount == VK_REMAINING_ARRAY_LAYERS);
    if ((type != vk::ImageViewType::e2D && type != vk::ImageViewType::e2DArray) || range.baseMipLevel != 0 || levels < image_mips || !layer_ok) {
        c_refused_part.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    if (format != vk::Format::eBc7UnormBlock && format != vk::Format::eBc7SrgbBlock) {
        c_refused_format.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    c_swaps.fetch_add(1, std::memory_order_relaxed);
    if (image != nullptr) {
        *image = o->image;
    }
    if (logged.insert(texture_id).second) {
        LOG_INFO(Render_Vulkan, "vkb: Xbox pad picture ({}, {}x{}) shown in place of texture id {}", NameOf(key), o->width, o->height, texture_id);
    }
    for (const auto& [t, f, c, view] : o->views) {
        if (t == type && f == format && c == components) {
            return view;
        }
    }
    const auto [result, view] = instance->GetDevice().createImageView(
        {.image = o->image, .viewType = type, .format = format, .components = components, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, o->mips, 0, 1}});
    if (result != vk::Result::eSuccess) {
        c_swaps.fetch_sub(1, std::memory_order_relaxed);
        c_refused_view_failed.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    o->views.emplace_back(type, format, components, view);
    return view;
}

nlohmann::json Report() {
    return {{"on", On()},
            {"xbox_icons", Active()},
            {"textures_keyed", c_keyed.load()},
            {"tops_hashed", c_hashed.load()},
            {"tops_unreadable", c_unreadable.load()},
            {"swapped_lookups", c_swaps.load()},
            {"refused_lookups", {{"no_picture", c_refused_no_picture.load()}, {"part_of_texture", c_refused_part.load()}, {"not_bc7", c_refused_format.load()},
                                 {"view_failed", c_refused_view_failed.load()}}},
            {"load_failed", c_load_failed.load()},
            {"switches", c_switches.load()}};
}

} // namespace Core::Vkb::XboxPad
