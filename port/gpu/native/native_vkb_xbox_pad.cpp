// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_xbox_pad.h"

#include <algorithm>
#include <array>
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
#include "native/native_vkb_objects.h"
#include "native/native_vkb_upload.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "tlg_keycaps.h"
#include "tlg_settings.h"

// The built-in pictures: embedded once, by the normal renderer's vk_texture_pack.cpp (TLG_EMBED, the same library), read here.
extern "C" const unsigned char tlg_pad_xbox_dds[];
extern "C" const unsigned char tlg_pad_xbox_dds_end[];
extern "C" const unsigned char tlg_pad_xbox_controls_dds[];
extern "C" const unsigned char tlg_pad_xbox_controls_dds_end[];
extern "C" const unsigned char tlg_pad_kbm_controls_dds[];
extern "C" const unsigned char tlg_pad_kbm_controls_dds_end[];
extern "C" const unsigned char tlg_pad_xbox_controls_mirror_dds[];
extern "C" const unsigned char tlg_pad_xbox_controls_mirror_dds_end[];
extern "C" const unsigned char tlg_pad_kbm_controls_mirror_dds[];
extern "C" const unsigned char tlg_pad_kbm_controls_mirror_dds_end[];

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

/// The game's line from "Equip/Unequip Mirror" to a DualShock's d-pad on the Controls screen (as vk_texture_pack.cpp MirrorLineKey):
/// game/textures/ui/gamemenu/sys_option_item_guide_bt_left_line, 230x94 RGBA8, 232x96 in memory.
constexpr u64 MirrorLineKey = 0x7bac71c57e20175full;
constexpr u32 MirrorLineWidth = 230, MirrorLineHeight = 94;
constexpr u64 MirrorLineTopBytes = 232 * 96 * 4;

bool IsRgba8(vk::Format format) {
    return format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eR8G8B8A8Srgb || format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb;
}

/// Keyboard icons (issue #136): the key of keyboard picture slot n is this | n (as vk_texture_pack.cpp KeycapsKey). A slot is an empty 256x128 BC7 picture
/// (game/textures/ui/alert/tlg_guide_NN, launcher/guide_slots.py) whose first block carries "TLGK" and the slot number.
constexpr u64 KeycapsKey = 0x544c474b00000000ull;
constexpr u64 SlotTopBytes = 256 / 4 * 128 / 4 * 16;

bool IsSlot(u64 key) {
    return (key & ~0xffull) == KeycapsKey;
}

/// Our image of one built-in picture (shared by the keys that name the same file) or of one keyboard drawing
struct Ours {
    const unsigned char* begin{};
    bool rgba{}; ///< a keyboard drawing (RGBA8, one level); else BC7
    vk::Image image{};
    VmaAllocation allocation{};
    u32 width{}, height{}, mips{};
    bool failed{};
    std::vector<std::tuple<vk::ImageViewType, vk::Format, vk::ComponentMapping, vk::ImageView>> views;
};

std::mutex mutex;
const VkbVulkan::Instance* instance = nullptr;
enum class Icons { PlayStation, Xbox, Keyboard };
std::vector<Ours> ours;              ///< the Xbox pictures: made at the first need, never freed (3 MB)
Ours kbm_controls;                   ///< the Controls screen with keys: made at the first need, never freed
Ours xbox_controls_mirror;           ///< both Controls screens for after the boy got the mirror: made at the first need, never freed
Ours kbm_controls_mirror;
Ours no_line;                        ///< an empty picture, in place of the game's mirror line
bool mirror = false;                 ///< the boy has the mirror (TlgSettings::MirrorControls), as last read
Icons setting = Icons::PlayStation;  ///< the icons as last read
/// The keyboard drawings by slot: made by Tick once a lookup asked for the slot, made again when the player binds other keys
struct Slot {
    Ours drawing;
    bool wanted{};
    bool failed{}; ///< the image could not be made: not tried again before the next key map
};
std::array<Slot, TlgKeycaps::Slots> slots;
u32 keycaps_version = 0; ///< TlgKeycaps::Version() the drawings were made for
std::atomic<bool> active{false};
std::unordered_set<u64> logged; ///< texture ids whose swap was named in the log
std::atomic<u64> c_keyed{0}, c_hashed{0}, c_unreadable{0}, c_swaps{0}, c_load_failed{0}, c_switches{0}, c_drawn{0};
/// refused lookups by reason: no picture for the key (it failed to load), a view of a part of the texture, a format other than BC7, the view could not be made
std::atomic<u64> c_refused_no_picture{0}, c_refused_part{0}, c_refused_format{0}, c_refused_view_failed{0};

/// The Controls screen with the line to the Xbox d-pad; null when it is not wanted now or could not be made (then the game's own line stays too)
Ours* MirrorScreen() {
    Ours& screen = setting == Icons::Keyboard ? kbm_controls_mirror : xbox_controls_mirror;
    return setting != Icons::PlayStation && mirror && screen.image && no_line.image ? &screen : nullptr;
}

Ours* Find(u64 key) {
    if (key == MirrorLineKey) {
        return MirrorScreen() != nullptr ? &no_line : nullptr;
    }
    if (!IsSlot(key) && key != Pictures[0].key) {
        if (Ours* screen = MirrorScreen()) {
            return screen;
        }
    }
    if (setting == Icons::Keyboard) {
        if (IsSlot(key)) {
            Slot& slot = slots[key & 0xff];
            slot.wanted = true; // drawn by the next Tick, which clears the bind memo
            return slot.drawing.image ? &slot.drawing : nullptr;
        }
        return key != Pictures[0].key && kbm_controls.image ? &kbm_controls : nullptr; // the shared hint picture has no keyboard version
    }
    if (setting != Icons::Xbox) {
        return nullptr;
    }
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
    if (IsSlot(key)) {
        return "keyboard hint";
    }
    if (key == MirrorLineKey) {
        return "mirror line of the Controls screen";
    }
    for (const Picture& p : Pictures) {
        if (p.key == key) {
            return p.name;
        }
    }
    return "?";
}

const char* NameOf(Icons icons) {
    return icons == Icons::Keyboard ? "keyboard" : icons == Icons::Xbox ? "Xbox" : "PlayStation";
}

/// Our image of o.width x o.height and o.mips levels with `data` in it, uploaded through the batch (left GENERAL)
bool MakeImage(Ours& o, std::span<const u8> data, std::span<const vk::BufferImageCopy> copies) {
    const vk::ImageCreateInfo ci{
        .flags = vk::ImageCreateFlagBits::eMutableFormat, // read as sRGB or UNORM, as the game's view asks
        .imageType = vk::ImageType::e2D,
        .format = o.rgba ? vk::Format::eR8G8B8A8Unorm : vk::Format::eBc7UnormBlock,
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
    if (!Upload::PictureContents(vk::Image{raw}, data, copies)) {
        vmaDestroyImage(instance->GetAllocator(), raw, o.allocation);
        o.allocation = {};
        return false;
    }
    o.image = vk::Image{raw};
    return true;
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
    if (!MakeImage(o, std::span<const u8>{begin + Header, static_cast<size_t>(offset)}, copies)) {
        return false;
    }
    LOG_INFO(Render_Vulkan, "vkb: button picture ({}) made: {}x{}, {} levels", name, o.width, o.height, o.mips);
    return true;
}

/// The pictures for after the boy got the mirror, for the icons now shown (lock held; made once)
void MakeMirror() {
    if (no_line.width == 0) {
        no_line = Ours{.rgba = true, .width = 4, .height = 4, .mips = 1};
        const std::array<u8, 4 * 4 * 4> empty{};
        const vk::BufferImageCopy copy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .imageExtent = {4, 4, 1}};
        no_line.failed = !MakeImage(no_line, empty, {&copy, 1});
    }
    const bool keyboard = setting == Icons::Keyboard;
    Ours& screen = keyboard ? kbm_controls_mirror : xbox_controls_mirror;
    if (screen.begin == nullptr) {
        screen.failed = keyboard ? !Make(screen, tlg_pad_kbm_controls_mirror_dds, tlg_pad_kbm_controls_mirror_dds_end, "keyboard Controls screen, mirror")
                                 : !Make(screen, tlg_pad_xbox_controls_mirror_dds, tlg_pad_xbox_controls_mirror_dds_end, "Controls screen, mirror");
        if (screen.failed || no_line.failed) {
            c_load_failed.fetch_add(1, std::memory_order_relaxed);
            LOG_ERROR(Render_Vulkan, "vkb: the Controls screen with the mirror could not be made: the one without it stays");
        }
    }
}

/// Draws the wanted keyboard slots that have no drawing yet (lock held); true when one was made. A slot without a button set yet is asked for again next frame.
bool DrawSlots() {
    bool made = false;
    std::vector<u8> rgba;
    for (size_t i = 0; i < slots.size(); ++i) {
        Slot& slot = slots[i];
        if (!slot.wanted || slot.drawing.image || slot.failed || !TlgKeycaps::Picture(static_cast<int>(i), rgba)) {
            continue;
        }
        slot.drawing = Ours{.rgba = true, .width = TlgKeycaps::Width, .height = TlgKeycaps::Height, .mips = 1};
        const vk::BufferImageCopy copy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .imageExtent = {TlgKeycaps::Width, TlgKeycaps::Height, 1}};
        if (!MakeImage(slot.drawing, rgba, {&copy, 1})) {
            slot.failed = true;
            c_load_failed.fetch_add(1, std::memory_order_relaxed);
            LOG_ERROR(Render_Vulkan, "vkb: keyboard picture {} could not be made: its hint shows no keys", i);
            continue;
        }
        made = true;
        c_drawn.fetch_add(1, std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan, "vkb: keyboard picture {} drawn", i);
    }
    return made;
}

} // namespace

bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_XBOX_PAD"); return e == nullptr || e[0] != '0'; }();
    return on;
}

bool Candidate(vk::Format format, bool is_2d, u32 layers, u32 width, u32 height) {
    return On() && is_2d && layers == 1 &&
           (format == vk::Format::eBc7UnormBlock || format == vk::Format::eBc7SrgbBlock || (IsRgba8(format) && width == MirrorLineWidth && height == MirrorLineHeight));
}

u64 Key(std::span<const u8> top) {
    if (top.empty()) {
        c_unreadable.fetch_add(1, std::memory_order_relaxed); // the texture's layout could not be derived, or the file read was shorter than its top
        return 0;
    }
    // the size of the hashed range is part of the key: a top of another length is none of the game pictures (the texture's described size is not used:
    // the Controls picture is a 1920x1080 texture over 1088 rows of memory)
    if (top.size() != MirrorLineTopBytes && std::none_of(std::begin(Pictures), std::end(Pictures), [&](const Picture& p) { return p.top_bytes == top.size(); })) {
        return 0;
    }
    if (top.size() == SlotTopBytes && std::memcmp(top.data() + 10, "TLGK", 4) == 0 && top[14] < TlgKeycaps::Slots) {
        return KeycapsKey | top[14];
    }
    c_hashed.fetch_add(1, std::memory_order_relaxed);
    const u64 key = XXH3_64bits(top.data(), top.size());
    if (key == MirrorLineKey) {
        return key;
    }
    for (const Picture& p : Pictures) {
        if (p.key == key) {
            return key;
        }
    }
    return 0;
}

void NoteKeyed(u64 key) {
    c_keyed.fetch_add(1, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "vkb: a texture holds a button picture ({}); our pictures {}", NameOf(key), active.load() ? "on" : "off");
}

bool Tick(const VkbVulkan::Instance& instance_) {
    if (!On()) {
        return false;
    }
    const int mode = TlgSettings::Get().IconMode();
    const Icons want = mode == 2 ? Icons::Keyboard : mode == 1 ? Icons::Xbox : Icons::PlayStation;
    bool changed = false;
    std::vector<Ours> old; // drawings of an earlier key map
    {
        std::scoped_lock lock{mutex};
        instance = &instance_;
        if (want != setting) {
            setting = want;
            changed = true;
            if (want == Icons::Xbox && ours.empty()) {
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
            if (want == Icons::Keyboard && kbm_controls.begin == nullptr && !Make(kbm_controls, tlg_pad_kbm_controls_dds, tlg_pad_kbm_controls_dds_end, "keyboard Controls screen")) {
                c_load_failed.fetch_add(1, std::memory_order_relaxed);
                LOG_ERROR(Render_Vulkan, "vkb: the keyboard Controls screen could not be made: the game's picture stays");
            }
            active.store(want != Icons::PlayStation, std::memory_order_release);
            c_switches.fetch_add(1, std::memory_order_relaxed);
            LOG_INFO(Render_Vulkan, "vkb: button icons {}: the game's button pictures are {}", NameOf(want), want != Icons::PlayStation ? "swapped for ours" : "shown as they are");
        }
        if (const bool has = TlgSettings::Get().MirrorControls(); has != mirror) {
            mirror = has;
            changed = true;
        }
        if (mirror && want != Icons::PlayStation) {
            MakeMirror();
        }
        if (want == Icons::Keyboard) {
            if (const u32 version = TlgKeycaps::Version(); version != keycaps_version) { // read before drawing: a later change draws again
                keycaps_version = version;
                for (Slot& slot : slots) {
                    if (slot.drawing.image) {
                        old.push_back(std::move(slot.drawing));
                        slot.drawing = {};
                    }
                    slot.failed = false;
                }
                changed = true;
            }
            changed = DrawSlots() || changed;
        }
    }
    for (const Ours& o : old) { // once the GPU has done the submit that may use them (outside the lock: these take the objects' lock)
        for (const auto& view : o.views) {
            RetireView(std::get<3>(view));
        }
        RetireImage(o.image, o.allocation);
    }
    return changed;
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
    if (key == MirrorLineKey ? !IsRgba8(format) : format != vk::Format::eBc7UnormBlock && format != vk::Format::eBc7SrgbBlock) {
        c_refused_format.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    if (o == &no_line) {
        format = vk::Format::eR8G8B8A8Unorm; // empty: the same in every format
    } else if (o->rgba) {
        format = format == vk::Format::eBc7SrgbBlock ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
    }
    c_swaps.fetch_add(1, std::memory_order_relaxed);
    if (image != nullptr) {
        *image = o->image;
    }
    if (logged.insert(texture_id).second) {
        LOG_INFO(Render_Vulkan, "vkb: our button picture ({}, {}x{}) shown in place of texture id {}", NameOf(key), o->width, o->height, texture_id);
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
            {"swapped", Active()},
            {"keyboard_pictures_drawn", c_drawn.load()},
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
