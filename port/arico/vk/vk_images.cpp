// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_images.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <vulkan/vulkan_format_traits.hpp>

#include "base/log.h"
#include "arico/diag/frame_costs.h"
#include "arico/diag/switch_reader.h"
#include "arico/device/native_a18_phantom.h"
#include "platform/native_content.h"
#include "arico/diag/native_debug_server.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_asset_override.h"
#include "arico/vk/native_vkb_upload.h"
#include "arico/tracker/view_rules.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_retire.h"
#include "arico/vk/vk_setup.h"
#include "arico/vk/vk_texture_formats.h"
#include "arico/vk/vk_trace.h"
#include "arico/vk/vk_writes.h"

namespace Core::Device::Images {

namespace {

namespace Pictures = Vkb::AssetOverride; ///< our own pictures in place of the game's
using Vkb::Stream::Work;

struct Image {
    Facts facts;
    VmaAllocation allocation{};
    u64 card_bytes{};
    u32 dxgi{};               ///< the game's format number
    bool cubes{};             ///< the image can be seen as cubes
    bool size_looked_up{};    ///< the size of its memory was asked for once (the game's record had none)
    Pictures::Keys pictures{};
    u32 contents{};           ///< goes up with every new contents of the top level
};

struct View {
    vk::ImageView view{};
    u64 texture{};
    vk::ImageViewType type{};
    vk::Format format{};
    vk::ImageSubresourceRange range{};
    vk::ComponentMapping channels{};
    Tracker::ViewPart part;
    std::array<vk::ImageView, 7> as_type{};                             ///< the same part in another shape, by Vulkan's number of the shape
    std::vector<std::pair<vk::Format, vk::ImageView>> as_format;        ///< as a target in another format of the same size
};

std::mutex mutex; ///< of everything below; no job of the command stream is made while it is held
std::unordered_map<u64, Image> images;
std::unordered_map<u64, View> views;
std::unordered_map<u64, u64> target_at; ///< display address -> texture id
std::vector<u64> volumes_to_fill;       ///< volumes the card can write that wait for the contents of the game's memory
std::map<std::string, u64> refusals;    ///< why something was refused -> how often
std::atomic<u64> c_images_failed{0}, c_views_failed{0}; ///< pictures and views (also as a target or in another shape) that could not be made

std::atomic<u64> view_epoch{1}, picture_epoch{1};
std::atomic<u64> on_screen{0};
std::atomic<u64> c_images{0}, c_image_bytes{0}, c_views{0}, c_other_shapes{0}, c_other_formats{0}, c_zeroed{0}, c_not_zeroed{0}, c_uploads{0}, c_shown_on_display{0},
    c_not_on_display{0}, c_volumes_filled{0};

void Refuse(std::atomic<u64>& failed, std::string why) { // (lock held)
    failed.fetch_add(1, std::memory_order_relaxed);
    if (++refusals[why] <= 4) {
        LOG_WARNING(Render_Vulkan, "draw path: {}", why);
    }
}
void ViewsChanged() {
    view_epoch.fetch_add(1, std::memory_order_release);
}
void PicturesChanged() {
    picture_epoch.fetch_add(1, std::memory_order_release);
    ViewsChanged();
}

vk::Device Card() {
    return Vkb::Device::Instance().GetDevice();
}

// ---------------------------------------------------------------- new images

/// An image just made, still without its layout
struct New {
    vk::Image image{};
    vk::ImageAspectFlags aspect{};
    bool with_uploads{}; ///< its contents can come through the upload batch
    bool zero{};         ///< it can be cleared (a block compressed format cannot)
};
using NewImages = std::vector<New>;

/// Gives new images their layout and zeros, the way fresh memory reads on the console: an image that starts undefined kept the bytes of whatever had the memory before it,
/// and work that reads its own earlier result never got rid of them (issue 227).
///
/// This is a job of the stream, as everything that comes after it is. Only before the stream runs does it go with the uploads, which are sent first.
void Start(NewImages&& made) {
    if (made.empty()) {
        return;
    }
    NewImages list;
    const bool stream = Vkb::Stream::Ready();
    for (const New& n : made) {
        (n.zero ? c_zeroed : c_not_zeroed).fetch_add(1, std::memory_order_relaxed);
        if (n.with_uploads && !stream) {
            Vkb::Upload::InitLayout(n.image, n.zero);
        } else {
            list.push_back(n);
        }
    }
    if (list.empty()) {
        return;
    }
    const Vkb::QueueScope no_queue{Vkb::NoQueue}; // work of any of the game's queues may use the image next (issue 74)
    std::vector<Vkb::Stream::Use> uses;
    uses.reserve(list.size());
    for (const New& n : list) {
        uses.push_back(Vkb::Stream::ImageUse(n.image, true));
    }
    Vkb::Stream::DeferSaid(Work::Other, std::move(uses), [list = std::move(list)](vk::CommandBuffer cmd) {
        const auto whole = [](const New& n) { return vk::ImageSubresourceRange{n.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}; };
        std::vector<vk::ImageMemoryBarrier2> layouts;
        layouts.reserve(list.size());
        for (const New& n : list) {
            layouts.push_back({.srcStageMask = vk::PipelineStageFlagBits2::eNone,
                               .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                               .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                               .oldLayout = vk::ImageLayout::eUndefined,
                               .newLayout = vk::ImageLayout::eGeneral,
                               .image = n.image,
                               .subresourceRange = whole(n)});
        }
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(layouts.size()), .pImageMemoryBarriers = layouts.data()});
        for (const New& n : list) {
            if (!n.zero) {
                continue;
            }
            if (n.aspect & vk::ImageAspectFlagBits::eColor) {
                cmd.clearColorImage(n.image, vk::ImageLayout::eGeneral, vk::ClearColorValue{std::array<float, 4>{}}, whole(n));
            } else {
                cmd.clearDepthStencilImage(n.image, vk::ImageLayout::eGeneral, vk::ClearDepthStencilValue{0.0f, 0}, whole(n));
            }
        }
        const vk::MemoryBarrier2 cleared{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                         .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                         .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &cleared});
    });
}

vk::ImageAspectFlags AllAspects(const Storage::Texture& t) {
    if (!t.shape.depth_target) {
        return vk::ImageAspectFlagBits::eColor;
    }
    return t.stencil ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth};
}

bool IsVolume(const Image& img) {
    return img.facts.texture.shape.kind == Tracker::TextureShape::Kind::Volume;
}

/// The image of a texture, made now if there is none (lock held). Null: refused.
Image* Make(const TextureDescription& d, NewImages& made) {
    if (const auto known = images.find(d.id.value); known != images.end()) {
        if (known->second.facts.ending) { // ids are never used twice; if one were, the new texture would miss its contents (issue 261)
            RareEvents::Note("vkb_deleted_id_reused", fmt::format("texture id {} made again before its deleted image was gone", d.id.value));
        }
        return &known->second;
    }
    const bool depth = (d.bind & BindDepthStencil) != 0;
    const vk::Format format = depth ? Formats::Depth(d.format) : Formats::Color(d.format);
    if (format == vk::Format::eUndefined) {
        Refuse(c_images_failed, fmt::format("no format of ours for a texture of DXGI format {} (bind {:#x})", d.format, d.bind));
        return nullptr;
    }
    const bool volume = d.kind == TextureKind::Texture3D;
    Image img;
    img.dxgi = d.format;
    Tracker::TextureShape& shape = img.facts.texture.shape;
    // a line of texels is a picture of height 1: the shaders read every 1D texture that way
    shape.kind = volume ? Tracker::TextureShape::Kind::Volume : Tracker::TextureShape::Kind::Flat;
    shape.width = std::max(d.width, 1u), shape.height = std::max(d.height, 1u), shape.depth = std::max(d.depth, 1u);
    const u32 full = Tracker::FullMips(shape.width, shape.height, volume ? shape.depth : 1);
    shape.mips = d.mips == 0 ? full : std::min(d.mips, full);
    shape.layers = volume ? 1 : std::max(d.layers, 1u);
    shape.depth_target = depth;
    img.facts.texture.format = format;
    img.facts.texture.stencil = depth && Formats::HasStencil(format);
    img.facts.id = d.id;
    img.facts.memory = d.memory;
    img.facts.card_writes = (d.bind & (BindRenderTarget | BindUnorderedAccess)) != 0;
    img.cubes = !volume && shape.layers % 6 == 0 && shape.width == shape.height;
    img.facts.cube = (d.misc & 0x4) != 0 && img.cubes;

    const u32 samples = d.samples == 2 || d.samples == 4 || d.samples == 8 ? d.samples : 1;
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
    vk::ImageCreateFlags flags{};
    if (depth) {
        usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
    } else {
        flags = vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage;
        usage |= (d.bind & BindRenderTarget) != 0 ? vk::ImageUsageFlagBits::eColorAttachment : vk::ImageUsageFlags{};
        usage |= (d.bind & BindUnorderedAccess) != 0 ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlags{};
        flags |= volume ? vk::ImageCreateFlagBits::e2DArrayCompatible : vk::ImageCreateFlags{};
    }
    if (img.cubes && samples == 1) {
        flags |= vk::ImageCreateFlagBits::eCubeCompatible;
    }
    const auto ci = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{.flags = flags,
                                                                       .imageType = volume ? vk::ImageType::e3D : vk::ImageType::e2D,
                                                                       .format = format,
                                                                       .extent = {shape.width, shape.height, shape.depth},
                                                                       .mipLevels = shape.mips,
                                                                       .arrayLayers = shape.layers,
                                                                       .samples = static_cast<vk::SampleCountFlagBits>(samples),
                                                                       .tiling = vk::ImageTiling::eOptimal,
                                                                       .usage = usage,
                                                                       .sharingMode = Vkb::Device::Instance().ImageSharing(),
                                                                       .queueFamilyIndexCount = Vkb::Device::Instance().ImageFamilyCount(),
                                                                       .pQueueFamilyIndices = Vkb::Device::Instance().ImageFamilies(),
                                                                       .initialLayout = vk::ImageLayout::eUndefined});
    const VmaAllocationCreateInfo on_card{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage raw{};
    VmaAllocationInfo info{};
    const FrameCosts::Timer timer{FrameCosts::Kind::CardMemory};
    if (const VkResult result = vmaCreateImage(Vkb::Device::Instance().GetAllocator(), &ci, &on_card, &raw, &img.allocation, &info); result != VK_SUCCESS) {
        Refuse(c_images_failed, fmt::format("the card made no image of {}x{}x{} mips {} layers {} {}: {}", shape.width, shape.height, shape.depth, shape.mips, shape.layers, vk::to_string(format),
                           vk::to_string(vk::Result{result})));
        return nullptr;
    }
    const vk::Image image{raw};
    img.facts.texture.image = image;
    img.card_bytes = info.size;
    c_images.fetch_add(1, std::memory_order_relaxed);
    c_image_bytes.fetch_add(info.size, std::memory_order_relaxed);
    static const bool named = Diag::On("TLG_VK_VALIDATION", false, Diag::Off::NotOne); // the validation layer's messages then say which texture they mean
    if (named) {
        Vk::SetObjectName(Card(), image, "texture {} {}x{}x{} mips {} layers {} {} usage {} bind {:#x}", d.id.value, shape.width, shape.height, shape.depth, shape.mips, shape.layers,
                          vk::to_string(format), static_cast<u32>(d.usage), d.bind);
    }
    made.push_back({image, AllAspects(img.facts.texture), !depth && (d.bind & BindRenderTarget) == 0, !vk::componentsAreCompressed(format)});
    // The game fills its light grids with the processor although the card can write them too, and no call says when: such a volume gets the contents of its memory once
    if (volume && !depth && img.facts.card_writes && d.memory.address != 0) {
        volumes_to_fill.push_back(d.id.value);
    }
    return &images.emplace(d.id.value, std::move(img)).first->second;
}

// ---------------------------------------------------------------- our own pictures

Pictures::Kind PictureKind(const Image& img) {
    const Storage::Texture& t = img.facts.texture;
    return {.format = t.format, .is_2d = !IsVolume(img), .layers = t.shape.layers, .width = t.shape.width, .height = t.shape.height};
}
void SetPictures(Image& img, Pictures::Keys keys) { // (lock held)
    if (Pictures::Set(img.pictures, keys, PictureKind(img))) {
        PicturesChanged();
    }
}

/// The contents the game's memory holds go into a texture just made; false: there are none
bool Fill(u64 id) {
    Storage::Texture t;
    if (!Storage::TextureOf(TextureId{id}, t)) {
        return false;
    }
    if (!Vkb::Upload::TextureContents(id, t.image, t.format, t.shape.mips, t.shape.layers, vk::ImageLayout::eGeneral)) {
        return false;
    }
    c_uploads.fetch_add(1, std::memory_order_relaxed);
    NewContents(TextureId{id}, {});
    return true;
}

// ---------------------------------------------------------------- views

vk::ImageViewType TypeOf(Tracker::ViewShape shape) {
    using S = Tracker::ViewShape;
    using T = vk::ImageViewType;
    switch (shape) {
    case S::Line:
    case S::Flat: return T::e2D;
    case S::LineArray:
    case S::FlatArray: return T::e2DArray;
    case S::Volume: return T::e3D;
    case S::Cube: return T::eCube;
    case S::CubeArray: return T::eCubeArray;
    }
    return T::e2D;
}
bool ShapeOf(vk::ImageViewType type, Tracker::ViewShape& out) {
    using S = Tracker::ViewShape;
    using T = vk::ImageViewType;
    switch (type) {
    case T::e2D: out = S::Flat; return true;
    case T::e2DArray: out = S::FlatArray; return true;
    case T::e3D: out = S::Volume; return true;
    case T::eCube: out = S::Cube; return true;
    case T::eCubeArray: out = S::CubeArray; return true;
    default: return false; // 1D: nothing here is one
    }
}

vk::ComponentMapping ChannelsOf(vk::Format format, const std::array<u8, 4>& swizzle) {
    const bool swapped = format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb || format == vk::Format::eR5G6B5UnormPack16 ||
                         format == vk::Format::eA1R5G5B5UnormPack16;
    const u32 count = vk::componentCount(format);
    const auto chosen = Tracker::ViewChannels(swizzle, count, swapped);
    if (chosen == Tracker::ViewChannels({6, 6, 6, 6}, count, swapped)) {
        return {}; // what the format gives anyway
    }
    using S = vk::ComponentSwizzle;
    constexpr std::array<S, 6> Names{S::eR, S::eG, S::eB, S::eA, S::eZero, S::eOne};
    return {Names[static_cast<u32>(chosen[0])], Names[static_cast<u32>(chosen[1])], Names[static_cast<u32>(chosen[2])], Names[static_cast<u32>(chosen[3])]};
}

/// Which parts of a depth texture a view reads
vk::ImageAspectFlags AspectOf(const ViewDescription& view, const Storage::Texture& t) {
    if (!t.shape.depth_target || view.kind == ViewKind::DepthStencil) {
        return AllAspects(t);
    }
    return !view.whole && Formats::IsStencilView(view.format) && t.stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
}

void RetireViews(const View& v) {
    Retire::Later(v.view);
    for (const vk::ImageView other : v.as_type) {
        Retire::Later(other);
    }
    for (const auto& [format, other] : v.as_format) {
        Retire::Later(other);
    }
}

/// The view and its image (lock held)
bool Find(ViewId id, View*& view, Image*& image) {
    const auto v = views.find(id.value);
    if (v == views.end()) {
        return false;
    }
    const auto i = images.find(v->second.texture);
    if (i == images.end()) {
        return false;
    }
    view = &v->second, image = &i->second;
    return true;
}

bool LookUp(ViewId id, vk::ImageViewType shape, vk::ImageView& out, vk::Image& image) {
    const std::scoped_lock lock{mutex};
    View* view = nullptr;
    Image* img = nullptr;
    if (!Find(id, view, img)) {
        return false;
    }
    image = img->facts.texture.image;
    if (img->pictures.Any()) {
        if (const vk::ImageView ours =
                Pictures::View(img->pictures, view->texture, shape, view->format, view->channels, view->range, img->facts.texture.shape.mips, &image)) {
            out = ours;
            return true;
        }
        image = img->facts.texture.image;
    }
    if (view->type == shape) {
        out = view->view;
        return true;
    }
    Tracker::ViewShape want{};
    const u32 slot = static_cast<u32>(shape);
    if (!ShapeOf(shape, want) || !Tracker::MayShowAs(view->part, want, img->cubes) || slot >= view->as_type.size()) {
        Refuse(c_views_failed, fmt::format("a {} view of {} layers cannot be read as {}", vk::to_string(view->type), view->range.layerCount, vk::to_string(shape)));
        return false;
    }
    if (!view->as_type[slot]) {
        vk::ImageSubresourceRange range = view->range;
        range.layerCount = want == Tracker::ViewShape::Cube ? 6 : want == Tracker::ViewShape::Flat ? 1 : range.layerCount; // the first cube, the first layer
        const auto [result, made] = Card().createImageView(
            {.image = img->facts.texture.image, .viewType = shape, .format = view->format, .components = view->channels, .subresourceRange = range});
        if (result != vk::Result::eSuccess) {
            Refuse(c_views_failed, fmt::format("the card made no {} view of a {} view: {}", vk::to_string(shape), vk::to_string(view->type), vk::to_string(result)));
            return false;
        }
        view->as_type[slot] = made;
        c_other_shapes.fetch_add(1, std::memory_order_relaxed);
    }
    out = view->as_type[slot];
    return true;
}

// ---------------------------------------------------------------- once a frame

bool Readable(u64 address) {
    u64 ignored = 0;
    return NativeContent::HashGuarded64(address, 1, ignored);
}

/// The volumes that wait for the contents of the game's memory get them as soon as that memory is there
void FillVolumes() {
    std::vector<Facts> waiting;
    {
        const std::scoped_lock lock{mutex};
        if (volumes_to_fill.empty()) {
            return;
        }
        for (const u64 id : std::exchange(volumes_to_fill, {})) {
            if (const auto i = images.find(id); i != images.end()) {
                waiting.push_back(i->second.facts);
            }
        }
    }
    std::vector<u64> later;
    for (const Facts& f : waiting) {
        const u64 bytes = f.memory.bytes != 0 ? f.memory.bytes : Vkb::Upload::GuestSize(f.id.value);
        if (bytes == 0 || !Readable(f.memory.address) || !Readable(f.memory.address + bytes - 1)) {
            later.push_back(f.id.value);
            continue;
        }
        (void)Writes::TextureChanged(f.id, AllSubresources, {});
        c_volumes_filled.fetch_add(1, std::memory_order_relaxed);
    }
    if (!later.empty()) {
        const std::scoped_lock lock{mutex};
        volumes_to_fill.insert(volumes_to_fill.end(), later.begin(), later.end());
    }
}

} // namespace

bool Create(const TextureDescription& texture) {
    if (!CardMemory::Open()) {
        return false;
    }
    NewImages made;
    bool there = false, fill = false;
    {
        const std::scoped_lock lock{mutex};
        there = Make(texture, made) != nullptr;
        if (there && (texture.bind & BindRenderTarget) != 0 && texture.memory.address != 0) {
            target_at[texture.memory.address] = texture.id.value;
        }
        // targets get their contents from the card, and textures without memory from their file
        fill = !made.empty() && (texture.bind & (BindRenderTarget | BindDepthStencil)) == 0 && texture.usage != Usage::Dynamic && texture.usage != Usage::Staging &&
               !A18::IsPhantom(texture.memory.address);
    }
    if (fill && Fill(texture.id.value)) {
        made.clear(); // the upload has set the layout and every texel
    }
    Start(std::move(made));
    return there;
}

bool CreateView(const ViewDescription& view, const TextureDescription& texture) {
    if (!CardMemory::Open()) {
        return false;
    }
    if (view.buffer) {
        return true; // it is a part of the buffer, found when it is used
    }
    NewImages made;
    const auto make = [&]() -> bool {
        const std::scoped_lock lock{mutex};
        if (views.contains(view.id.value)) {
            return true;
        }
        const Image* img = Make(texture, made);
        if (img == nullptr) {
            return false;
        }
        if ((texture.bind & BindRenderTarget) != 0 && texture.memory.address != 0) {
            target_at.try_emplace(texture.memory.address, texture.id.value);
        }
        const Storage::Texture& t = img->facts.texture;
        View v;
        if (!Tracker::ViewedPart(view, {t.shape, img->facts.cube}, v.part)) {
            return true; // a buffer's view after all
        }
        v.part.shape = v.part.shape == Tracker::ViewShape::Line ? Tracker::ViewShape::Flat : v.part.shape == Tracker::ViewShape::LineArray ? Tracker::ViewShape::FlatArray : v.part.shape;
        v.texture = texture.id.value;
        v.type = TypeOf(v.part.shape);
        v.format = t.format;
        if (!t.shape.depth_target && !view.whole && view.format != 0) {
            if (const vk::Format other = Formats::Color(view.format); other != vk::Format::eUndefined) {
                v.format = other;
            }
        }
        if (view.kind == ViewKind::ShaderResource && !t.shape.depth_target) { // (targets and written views always have the channels of the format)
            v.channels = ChannelsOf(v.format, view.swizzle);
        }
        v.range = {AspectOf(view, t), v.part.first_mip, v.part.mips, v.part.first_layer, v.part.layers};
        const auto [result, handle] = Card().createImageView({.image = t.image, .viewType = v.type, .format = v.format, .components = v.channels, .subresourceRange = v.range});
        if (result != vk::Result::eSuccess) {
            Refuse(c_views_failed, fmt::format("the card made no {} view in {} of a {} texture: {}", vk::to_string(v.type), vk::to_string(v.format), vk::to_string(t.format), vk::to_string(result)));
            return false;
        }
        v.view = handle;
        views.emplace(view.id.value, std::move(v));
        c_views.fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    const bool done = make();
    Start(std::move(made));
    return done;
}

void Ending(u64 id) {
    // The game frees the texture's memory right after this call, and a file read for the next texture there can come before our image goes: from here on the texture no longer
    // takes contents from its memory (issue 261). Draws recorded before the delete still find it.
    const std::scoped_lock lock{mutex};
    if (const auto i = images.find(id); i != images.end()) {
        i->second.facts.ending = true;
    }
}

bool Erase(u64 id) {
    const std::scoped_lock lock{mutex};
    if (const auto v = views.find(id); v != views.end()) {
        RetireViews(v->second);
        views.erase(v);
        ViewsChanged();
        return true;
    }
    const auto i = images.find(id);
    if (i == images.end()) {
        return false;
    }
    const Image& img = i->second;
    std::erase_if(views, [id](const auto& entry) { // views the game has not deleted yet go with their texture
        if (entry.second.texture != id) {
            return false;
        }
        RetireViews(entry.second);
        return true;
    });
    if (const auto t = target_at.find(img.facts.memory.address); t != target_at.end() && t->second == id) {
        target_at.erase(t);
    }
    Retire::Later(img.facts.texture.image, img.allocation);
    Pictures::Release(img.pictures);
    c_image_bytes.fetch_sub(img.card_bytes, std::memory_order_relaxed);
    images.erase(i);
    ViewsChanged();
    return true;
}

void Tick() {
    FillVolumes();
    Pictures::Tick(Vkb::Device::Instance(), PicturesChanged);
}

bool Of(TextureId id, Facts& out) {
    const std::scoped_lock lock{mutex};
    const auto i = images.find(id.value);
    if (i == images.end()) {
        return false;
    }
    out = i->second.facts;
    return true;
}

bool Of(ViewId id, Facts& out, vk::ImageSubresourceRange& range) {
    const std::scoped_lock lock{mutex};
    View* view = nullptr;
    Image* img = nullptr;
    if (!Find(id, view, img)) {
        return false;
    }
    out = img->facts, range = view->range;
    return true;
}

bool OfHandle(vk::Image image, Facts& out) {
    const std::scoped_lock lock{mutex};
    for (const auto& [id, img] : images) {
        if (img.facts.texture.image == image) {
            out = img.facts;
            return true;
        }
    }
    return false;
}

std::vector<Facts> FilledFrom(const MemoryRange& memory) {
    // A light grid is made before its file is read, so FillVolumes can have copied its memory too early (false light colours). It is the one texture the card can write that
    // still gets a file's contents: when the read goes to the start of its memory.
    const auto light_grid = [&](const Image& img) { return IsVolume(img) && img.facts.memory.address == memory.address; };
    const auto filled = [&](const Image& img) {
        return (!img.facts.card_writes || light_grid(img)) && !img.facts.texture.shape.depth_target && img.facts.memory.address != 0 && !img.facts.ending;
    };
    // some textures come without a size: it follows from their description, asked for once and not under the lock
    std::vector<u64> unsized;
    {
        const std::scoped_lock lock{mutex};
        for (auto& [id, img] : images) {
            if (filled(img) && img.facts.memory.bytes == 0 && !img.size_looked_up) {
                unsized.push_back(id);
            }
        }
    }
    for (const u64 id : unsized) {
        const u64 bytes = Vkb::Upload::GuestSize(id);
        const std::scoped_lock lock{mutex};
        if (const auto i = images.find(id); i != images.end()) {
            i->second.facts.memory.bytes = bytes, i->second.size_looked_up = true;
        }
    }
    std::vector<Facts> out;
    const std::scoped_lock lock{mutex};
    for (const auto& [id, img] : images) {
        const MemoryRange& own = img.facts.memory;
        if (filled(img) && own.bytes != 0 && own.address < memory.address + memory.bytes && memory.address < own.address + own.bytes) {
            out.push_back(img.facts);
        }
    }
    return out;
}

std::vector<TextureId> Volumes() {
    std::vector<TextureId> out;
    const std::scoped_lock lock{mutex};
    for (const auto& [id, img] : images) {
        if (IsVolume(img) && !img.facts.texture.shape.depth_target) {
            out.push_back(TextureId{id});
        }
    }
    return out;
}

bool Shown(ViewId id, vk::ImageViewType shape, vk::ImageView& out, vk::Image* image) {
    struct Remembered {
        u64 id{}, epoch{};
        vk::ImageViewType shape{};
        vk::ImageView view{};
        vk::Image image{};
    };
    constexpr size_t Entries = 4096;
    thread_local std::vector<Remembered> memory(Entries);
    const u64 mixed = (id.value ^ (static_cast<u64>(shape) * 0x9e3779b97f4a7c15ull)) * 0xff51afd7ed558ccdull;
    Remembered& r = memory[(mixed >> 52) & (Entries - 1)];
    const u64 epoch = view_epoch.load(std::memory_order_acquire); // (before the look-up: a change during it makes the answer old at once)
    if (r.epoch != epoch || r.id != id.value || r.shape != shape) {
        Remembered now{.id = id.value, .epoch = epoch, .shape = shape};
        if (!LookUp(id, shape, now.view, now.image)) {
            return false;
        }
        r = now;
    }
    out = r.view;
    if (image != nullptr) {
        *image = r.image;
    }
    return true;
}

bool AsTarget(ViewId id, vk::Format format, Target& out) {
    const std::scoped_lock lock{mutex};
    View* view = nullptr;
    Image* img = nullptr;
    if (!Find(id, view, img)) {
        return false;
    }
    const Storage::Texture& t = img->facts.texture;
    vk::ImageView handle = view->view;
    if (format != vk::Format::eUndefined && format != view->format) {
        const auto known = std::ranges::find(view->as_format, format, &std::pair<vk::Format, vk::ImageView>::first);
        if (known != view->as_format.end()) {
            handle = known->second;
        } else {
            const u32 texel = Formats::TexelBytes(format);
            if (t.shape.depth_target || texel == 0 || texel != Formats::TexelBytes(view->format)) {
                Refuse(c_views_failed, fmt::format("a {} view cannot be a target in {}", vk::to_string(view->format), vk::to_string(format)));
                return false;
            }
            const auto [result, made] = Card().createImageView({.image = t.image, .viewType = view->type, .format = format, .subresourceRange = view->range});
            if (result != vk::Result::eSuccess) {
                Refuse(c_views_failed, fmt::format("the card made no target in {} of a {} view: {}", vk::to_string(format), vk::to_string(view->format), vk::to_string(result)));
                return false;
            }
            view->as_format.emplace_back(format, made);
            c_other_formats.fetch_add(1, std::memory_order_relaxed);
            handle = made;
        }
    }
    const Tracker::Extent size = t.shape.At(view->range.baseMipLevel);
    out = {handle, {size.width, size.height}, view->range.layerCount, t.stencil, t.image};
    return true;
}

bool OnDisplay(u64 address, Facts& out) {
    const std::scoped_lock lock{mutex};
    const auto at = target_at.find(address);
    const auto i = at != target_at.end() ? images.find(at->second) : images.end();
    if (i == images.end() || i->second.facts.texture.shape.depth_target) {
        c_not_on_display.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    out = i->second.facts;
    on_screen.store(out.id.value, std::memory_order_relaxed);
    Tracing::NoteShown(out.id);
    c_shown_on_display.fetch_add(1, std::memory_order_relaxed);
    return true;
}

vk::Format FormatOf(ViewId id) {
    const std::scoped_lock lock{mutex};
    const auto v = views.find(id.value);
    return v != views.end() ? v->second.format : vk::Format::eUndefined;
}

u64 ViewEpoch() noexcept {
    return view_epoch.load(std::memory_order_acquire);
}
u64 PictureEpoch() noexcept {
    return picture_epoch.load(std::memory_order_acquire);
}

void NewContents(TextureId id, std::span<const u8> file) {
    Pictures::Wanted wanted{};
    bool in_memory = false;
    u32 contents = 0;
    {
        const std::scoped_lock lock{mutex};
        const auto i = images.find(id.value);
        if (i == images.end()) {
            return;
        }
        Image& img = i->second;
        contents = ++img.contents;
        wanted = Pictures::Wants(PictureKind(img));
        if (!wanted.Any() && !img.pictures.Any()) {
            return;
        }
        in_memory = img.facts.memory.address != 0 && !A18::IsPhantom(img.facts.memory.address);
    }
    const Pictures::Keys keys = Pictures::KeysOf(wanted, wanted.Any() ? Vkb::Upload::TopLevel(id.value, file, in_memory) : std::span<const u8>{});
    bool new_button = false;
    {
        const std::scoped_lock lock{mutex};
        const auto i = images.find(id.value);
        if (i == images.end() || i->second.contents != contents) {
            return; // another thread brought newer contents meanwhile: those count
        }
        new_button = keys.button != 0 && keys.button != i->second.pictures.button;
        SetPictures(i->second, keys);
    }
    if (new_button) {
        Pictures::NoteButton(keys.button);
    }
}

void TopLevelCopied(TextureId to, TextureId from, Carried carried) {
    const std::scoped_lock lock{mutex};
    const auto d = images.find(to.value);
    if (d == images.end()) {
        return;
    }
    ++d->second.contents;
    Pictures::Keys keys{};
    if (const auto s = images.find(from.value); s != images.end() && carried != Carried::None) {
        keys.button = s->second.pictures.button;
        keys.pack = carried == Carried::All ? s->second.pictures.pack : 0;
    }
    SetPictures(d->second, keys);
}

std::string Describe(ViewId id) {
    const std::scoped_lock lock{mutex};
    const auto v = views.find(id.value);
    if (v == views.end()) {
        return "unknown view";
    }
    const auto i = images.find(v->second.texture);
    if (i == images.end()) {
        return "view without image";
    }
    const View& w = v->second;
    const Storage::Texture& t = i->second.facts.texture;
    return fmt::format("tex {} {}x{}x{} mips {} layers {} image {} | view {} {} mips {}+{} layers {}+{}{} | {} MB", w.texture, t.shape.width, t.shape.height, t.shape.depth, t.shape.mips,
                       t.shape.layers, vk::to_string(t.format), vk::to_string(w.type), vk::to_string(w.format), w.range.baseMipLevel, w.range.levelCount, w.range.baseArrayLayer,
                       w.range.layerCount, t.shape.depth_target ? " depth" : "", i->second.card_bytes >> 20);
}

nlohmann::json Report() {
    const std::scoped_lock lock{mutex};
    return {{"images", images.size()},
            {"images_failed", c_images_failed.load()},
            {"views_failed", c_views_failed.load()},
            {"images_made", c_images.load()},
            {"image_mb", c_image_bytes.load() >> 20},
            {"views", views.size()},
            {"views_made", c_views.load()},
            {"views_in_another_shape", c_other_shapes.load()},
            {"targets_in_another_format", c_other_formats.load()},
            {"filled_when_made", c_uploads.load()},
            {"started_as_zeros", c_zeroed.load()},
            {"started_undefined_compressed", c_not_zeroed.load()},
            {"volumes_waiting_for_memory", volumes_to_fill.size()},
            {"volumes_filled", c_volumes_filled.load()},
            {"display_texture", on_screen.load()},
            {"display_found", c_shown_on_display.load()},
            {"display_not_found", c_not_on_display.load()},
            {"refused", refusals}};
}

} // namespace Core::Device::Images
