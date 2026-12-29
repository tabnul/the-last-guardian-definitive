// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/tracker/resource_table.h"

namespace Core::Tracker {

void ResourceTable::Put(const Device::VertexLayoutDescription& d) {
    Store<std::shared_ptr<const VertexLayout>>(d.id.value, std::make_shared<const VertexLayout>(d.id, std::vector(d.elements.begin(), d.elements.end())));
}

void ResourceTable::Put(const Device::ShaderDescription& d) {
    Store<std::shared_ptr<const Shader>>(d.id.value, std::make_shared<const Shader>(d.id, d.stage, std::vector(d.code.begin(), d.code.end()), d.code_hash));
}

ResourceTable::Erased ResourceTable::Erase(u64 id) {
    std::unique_lock lock{mutex};
    const auto erase = [&](auto& map) { return map.erase(id) != 0; };
    if (erase(std::get<Map<Device::ViewDescription>>(maps)) || erase(std::get<Map<Device::TextureDescription>>(maps)) || erase(std::get<Map<Device::BufferDescription>>(maps))) {
        return Erased::Resource;
    }
    // an id is one object only: at most one of the maps has it
    return std::apply([&](auto&... map) { return (erase(map) || ...); }, maps) ? Erased::State : Erased::Nothing;
}

ResourceTable& Resources() {
    static ResourceTable table;
    return table;
}

} // namespace Core::Tracker
