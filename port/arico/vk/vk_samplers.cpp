// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_samplers.h"

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/device/describe.h"
#include "arico/diag/native_debug_server.h"
#include "arico/device/native_desc.h"
#include "arico/tracker/sampler_rules.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_sampler.h"

namespace Core::Device::Samplers {

namespace {

std::mutex mutex;
std::unordered_map<u64, vk::Sampler> samplers;
std::unordered_map<std::string, std::unique_ptr<Vk::Sampler>> constant_samplers; ///< of the shaders themselves, by the description's bytes
std::atomic<u64> made{0}, failed{0}, unknown_values{0};

vk::SamplerAddressMode AddressMode(u32 mode, const Vk::Context& card) {
    switch (mode) {
    case 0: return vk::SamplerAddressMode::eRepeat;
    case 1: return vk::SamplerAddressMode::eMirroredRepeat;
    case 2: return vk::SamplerAddressMode::eClampToEdge;
    case 3: return vk::SamplerAddressMode::eClampToBorder;
    case 4: // mirrored once is a feature a card may not have: then the nearest mode that is allowed
        return card.IsMirrorClampToEdgeSupported() ? vk::SamplerAddressMode::eMirrorClampToEdge : vk::SamplerAddressMode::eMirroredRepeat;
    default: unknown_values.fetch_add(1, std::memory_order_relaxed); return vk::SamplerAddressMode::eRepeat;
    }
}

vk::Sampler Make(const SamplerDescription& sampler, const Use& use) {
    const Vk::Context& card = Vkb::Device::Instance();
    const Tracker::SamplerFilter filter = Tracker::FilterOf(sampler.filter);
    const u32 forced = NativeDesc::ForcedAnisotropy(use.anisotropy, filter.MinLinear(), true, sampler.max_lod, use.compare);
    const bool game_anisotropic = filter.magnify == Tracker::Filter::Anisotropic;
    const bool anisotropic = (game_anisotropic || forced != 0) && card.IsAnisotropicFilteringSupported();
    const u32 level = std::max(game_anisotropic ? Tracker::AnisotropyLevel(sampler.max_anisotropy) : 1u, forced);
    const bool compares = sampler.comparison >= 1 && sampler.comparison <= 8;
    if (!compares) {
        unknown_values.fetch_add(1, std::memory_order_relaxed);
    }
    const vk::SamplerCreateInfo ci{
        .magFilter = filter.magnify != Tracker::Filter::Point ? vk::Filter::eLinear : vk::Filter::eNearest,
        .minFilter = filter.MinLinear() ? vk::Filter::eLinear : vk::Filter::eNearest,
        .mipmapMode = filter.mip_linear ? vk::SamplerMipmapMode::eLinear : vk::SamplerMipmapMode::eNearest,
        .addressModeU = AddressMode(sampler.address[0], card),
        .addressModeV = AddressMode(sampler.address[1], card),
        .addressModeW = AddressMode(sampler.address[2], card),
        // the console never gets the bias of the game's description, so only ours counts
        .mipLodBias = std::clamp(static_cast<float>(use.bias_quarters) * 0.25f, -card.MaxSamplerLodBias(), card.MaxSamplerLodBias()),
        .anisotropyEnable = anisotropic,
        .maxAnisotropy = anisotropic ? std::min(static_cast<float>(level), card.MaxSamplerAnisotropy()) : 1.0f,
        .compareEnable = use.compare,
        .compareOp = compares ? static_cast<vk::CompareOp>(sampler.comparison - 1) : vk::CompareOp::eAlways, // the same functions in the same order, from 1
        .minLod = sampler.min_lod,
        .maxLod = std::max(sampler.min_lod, sampler.max_lod),
        .borderColor = vk::BorderColor::eFloatTransparentBlack, // the only border the console code uses
    };
    const auto [result, handle] = card.GetDevice().createSampler(ci);
    if (result != vk::Result::eSuccess) {
        failed.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    // none is ever destroyed: a growing number means the game makes them while it plays
    if (const u64 n = made.fetch_add(1, std::memory_order_relaxed) + 1; n >= 1024 && (n & (n - 1)) == 0) {
        RareEvents::OpenItem("D4-06", fmt::format("{} samplers made and none retired (normal: about 40, all at load)", n));
    }
    return handle;
}

template <class Describe>
vk::Sampler Get(u64 id, const Use& use, Describe&& describe) {
    struct Remembered {
        u64 key{~0ull};
        vk::Sampler sampler{};
    };
    constexpr size_t Slots = 1024;
    thread_local const auto memo = std::make_unique<std::array<Remembered, Slots>>();
    const u64 key = Tracker::SamplerKey(id, use.compare, use.bias_quarters, use.anisotropy);
    Remembered& slot = (*memo)[(key * 0x9E3779B97F4A7C15ull) >> 54];
    if (slot.key == key) {
        return slot.sampler;
    }
    const std::scoped_lock lock{mutex};
    auto it = samplers.find(key);
    if (it == samplers.end()) {
        const vk::Sampler sampler = Make(describe(), use);
        if (!sampler) {
            return {};
        }
        it = samplers.emplace(key, sampler).first;
    }
    slot = {key, it->second};
    return it->second;
}

} // namespace

vk::Sampler For(const SamplerDescription& sampler, const Use& use) {
    if (!Vkb::Device::Ready() || !sampler.id) {
        return {};
    }
    return Get(sampler.id.value, use, [&]() -> const SamplerDescription& { return sampler; });
}

vk::Sampler ForConstant(const NativeDesc::SamplerDesc& sampler, const Use& use) {
    if (!Vkb::Device::Ready()) {
        return {};
    }
    const u32 forced = Vk::ForcedAnisotropy(sampler, use.anisotropy, use.compare); // the setting changes few of these: only those get a sampler of their own for it
    struct Remembered {
        const void* sampler{};
        u64 key{~0ull};
        vk::Sampler handle{};
    };
    constexpr size_t Slots = 256;
    thread_local std::array<Remembered, Slots> memo;
    const u64 key = static_cast<u64>(static_cast<u16>(use.bias_quarters)) << 32 | static_cast<u64>(forced) << 1 | (use.compare ? 1 : 0);
    Remembered& slot = memo[((reinterpret_cast<u64>(&sampler) ^ key << 40) * 0x9E3779B97F4A7C15ull) >> 56];
    if (slot.sampler == &sampler && slot.key == key) {
        return slot.handle;
    }
    std::string bytes(sizeof(sampler) + sizeof(key), '\0'); // the same sampler stands in many shaders
    std::memcpy(bytes.data(), &sampler, sizeof(sampler));
    std::memcpy(bytes.data() + sizeof(sampler), &key, sizeof(key));
    const std::scoped_lock lock{mutex};
    std::unique_ptr<Vk::Sampler>& entry = constant_samplers[bytes];
    if (entry == nullptr) {
        entry = std::make_unique<Vk::Sampler>(Vkb::Device::Instance(), sampler, use.compare,
                                              static_cast<float>(use.bias_quarters) * 0.25f, use.anisotropy);
    }
    slot = {&sampler, key, entry->Handle()};
    return slot.handle;
}

nlohmann::json Report() {
    return {{"made", made.load()}, {"failed", failed.load()}, {"unknown_values", unknown_values.load()}};
}

} // namespace Core::Device::Samplers
