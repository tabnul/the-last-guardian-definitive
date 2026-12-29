// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "arico/device/device_interface.h"

/// What the game has on its device now: one description per id, from its Create call to its Destroy. The only place below the device interface that knows what an id stands for.
namespace Core::Tracker {

/// A vertex layout with elements of its own (a description's span is valid during the call only)
struct VertexLayout {
    Device::StateId id;
    std::vector<Device::VertexElement> elements;
};
struct Shader {
    Device::ShaderId id;
    Device::ShaderStage stage{};
    std::vector<u32> code;
    u64 code_hash{};
};

class ResourceTable {
public:
    void Put(const Device::BufferDescription& d) { Store(d.id.value, d); }
    void Put(const Device::TextureDescription& d) { Store(d.id.value, d); }
    void Put(const Device::ViewDescription& d) { Store(d.id.value, d); }
    void Put(const Device::SamplerDescription& d) { Store(d.id.value, d); }
    void Put(const Device::BlendDescription& d) { Store(d.id.value, d); }
    void Put(const Device::RasterizerDescription& d) { Store(d.id.value, d); }
    void Put(const Device::DepthStencilDescription& d) { Store(d.id.value, d); }
    void Put(const Device::VertexLayoutDescription& d);
    void Put(const Device::ShaderDescription& d);

    /// Copies the description of `id`; false: the game has no such object now. `Description` is one of the types above; layouts and shaders are handed out as
    /// `std::shared_ptr<const ...>`, so that a draw does not copy their contents.
    template <class Description>
    [[nodiscard]] bool Get(u64 id, Description& out) const {
        std::shared_lock lock{mutex};
        const auto& map = std::get<Map<Description>>(maps);
        const auto it = map.find(id);
        if (it == map.end()) {
            return false;
        }
        out = it->second;
        return true;
    }

    /// What an id was when it left
    enum class Erased : u8 {
        Nothing,  ///< not known here
        Resource, ///< a buffer, texture or view: it has storage below
        State,    ///< a state object, layout or shader: the description was all of it
    };
    Erased Erase(u64 id);

private:
    template <class Description>
    using Map = std::unordered_map<u64, Description>;

    template <class Description>
    void Store(u64 id, Description description) {
        std::unique_lock lock{mutex};
        std::get<Map<Description>>(maps).insert_or_assign(id, std::move(description));
    }

    mutable std::shared_mutex mutex;
    std::tuple<Map<Device::BufferDescription>, Map<Device::TextureDescription>, Map<Device::ViewDescription>, Map<Device::SamplerDescription>, Map<Device::BlendDescription>,
               Map<Device::RasterizerDescription>, Map<Device::DepthStencilDescription>, Map<std::shared_ptr<const VertexLayout>>, Map<std::shared_ptr<const Shader>>>
        maps;
};

/// The table of the game's one device
[[nodiscard]] ResourceTable& Resources();

} // namespace Core::Tracker
