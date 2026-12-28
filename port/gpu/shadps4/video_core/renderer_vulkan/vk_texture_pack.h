// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore {
struct ImageViewInfo;
}

namespace Vulkan {

class Instance;
class Scheduler;
class StagingBufferPool;

/// tlg: host-side texture pack. Pack folders (texpack/<name>/index.txt, built by
/// ps4-texturepack-generator) map the XXH3 of a texture's tiled mip 0 in guest memory to a BC7 DDS with a
/// full mip chain. Sampled-only bindings of a matching image read the pack image instead; guest
/// memory and the game files stay untouched. Settings texture_pack picks the pack (0 = off); a
/// switch drops the loaded images, which load again on demand on a worker thread.
/// Button icons: Xbox (issue #61) uses the same swap for two built-in pictures: the pad of the
/// game's button hints and the Controls screen (gpu/assets/pad_xbox*.dds, in the binary), with
/// or without a pack.
class TexturePack {
public:
    TexturePack(const Instance&, Scheduler&, StagingBufferPool&);
    ~TexturePack();

    /// Key of `image` for the pack lookup (0: never replaced).
    static u64 Key(const VideoCore::Image& image);

    /// Once per frame: applies the setting and uploads finished loads.
    void Tick();
    /// The pack view for a sampled-only binding, or null (no entry, loading, incompatible view).
    vk::ImageView Sample(VideoCore::Image& image, const VideoCore::ImageViewInfo& info);
    /// Marks the pack image of `image` as in use (a memoized binding skipped Sample).
    void Touch(const VideoCore::Image& image);
    /// Changes when views returned by Sample change (pack switched, new image ready).
    u64 Generation() const {
        return generation;
    }

private:
    struct Entry {
        std::string path;
        int pack = 0;
        u32 width = 0, height = 0;
        enum class State { Unloaded, Loading, Ready, Failed } state = State::Unloaded;
        std::vector<u8> file;
        VideoCore::UniqueImage image;
        u32 levels = 0;
        vk::Format format = vk::Format::eBc7UnormBlock; ///< BC5 for normal maps
        bool rgba = false; ///< `file` is plain RGBA (keyboard pictures), no DDS
        u32 made_for = 0;  ///< keyboard pictures: TlgKeycaps::Version() drawn
        u64 bytes = 0;
        u32 last_used = 0; ///< `now` of the last binding; unused images are freed after a while
        u32 retry_at = 0;  ///< `now` from which an Unloaded entry may load again (no room before)
        std::vector<std::pair<std::pair<bool, vk::ComponentMapping>, vk::UniqueImageView>> views;
    };
    void Switch(int pack);
    void Upload(Entry& entry, bool limited = true);
    void Worker(std::stop_token stop);
    void Evict();
    /// Frees one pack image once the GPU is done with it.
    void Free(Entry& entry);
    /// Once a second with a pack on: how much more the pack may load (`room`), from the video
    /// memory the driver reports free; frees the least recently used pack images when the game
    /// needs the memory back.
    void UpdateRoom();
    void XboxPad();
    vk::ImageView View(Entry& entry, const VideoCore::Image& image,
                       const VideoCore::ImageViewInfo& info);

    const Instance& instance;
    Scheduler& scheduler;
    StagingBufferPool& staging;
    int active = 0;
    u64 generation = 1;
    u64 resident_bytes = 0;
    u64 hits = 0, misses = 0, refused = 0, last_report = 0;
    u64 room = 0;               ///< bytes the pack may still load (UpdateRoom)
    u64 no_room = 0, shed = 0;  ///< loads put off for lack of room, images freed for the game
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    u32 now = 0; ///< seconds since start, updated by Tick
    std::unordered_map<u64, std::shared_ptr<Entry>> entries;
    /// Built-in Xbox pictures by the key of the game picture they replace; kept over pack
    /// switches, never evicted.
    std::unordered_map<u64, std::unique_ptr<Entry>> xbox_pads;
    bool xbox_icons = false;
    /// Keyboard pictures (issue #136) by slot: drawn by tlg_keycaps.cpp on first use and after
    /// every remap; never evicted.
    std::vector<std::unique_ptr<Entry>> keycaps;
    bool keyboard_icons = false;
    u32 keycaps_version = 0;
    vk::ImageView Keycaps(int slot, const VideoCore::Image& image, const VideoCore::ImageViewInfo& info);
    /// The Controls screen with the default keys (gpu/assets/pad_kbm_controls.dds), loaded on
    /// first use; never evicted.
    std::unique_ptr<Entry> kbm_controls;
    /// Once the boy has the mirror (TlgSettings::MirrorControls): the Controls screens with a line
    /// to the Xbox d-pad, and an empty picture for the game's own line to a DualShock's.
    std::unique_ptr<Entry> xbox_controls_mirror, kbm_controls_mirror, no_line;
    bool mirror_controls = false;
    /// The built-in Controls screen begin..end, loaded into `entry` on first use.
    vk::ImageView Controls(std::unique_ptr<Entry>& entry, const unsigned char* begin,
                           const unsigned char* end, const char* name,
                           const VideoCore::Image& image, const VideoCore::ImageViewInfo& info);
    vk::ImageView NoLine(const VideoCore::Image& image, const VideoCore::ImageViewInfo& info);
    /// Pack images only: freed ones empty whole blocks, which VMA returns to the driver (in the
    /// default pools they left holes in blocks the game still uses). Large images get their own
    /// memory, released at once.
    VmaPool pool = VK_NULL_HANDLE;

    std::mutex mutex;
    std::condition_variable_any wake;
    std::deque<std::shared_ptr<Entry>> queue, done;
    std::jthread worker;
};

} // namespace Vulkan
