// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/texture_map.h"

#include <utility>

#include "arico/device/contents.h"

namespace Core::Device {
namespace {

struct Open {
    TextureMap map{};
    DriverWork::Held copies{};
};
constinit thread_local Open t_open{};

} // namespace

void OpenTextureMap(const TextureMap& map, const DriverWork::Held& copies) {
    FinishTextureMap();
    t_open = {map, copies};
    t_texture_map_open = true;
}

bool TextureMapOpenFor(u64 resource) {
    return t_texture_map_open && t_open.map.resource == resource;
}

void WriteOpenTextureMap() {
    const Open open = std::exchange(t_open, {});
    t_texture_map_open = false;
    const TextureMap& map = open.map;
    const bool done = Hook::WriteTexture(map.texture, map.subresource, map.block, map.row_bytes, map.slice_bytes, map.width, map.height);
    DriverWork::Settle(open.copies, done);
}

} // namespace Core::Device
