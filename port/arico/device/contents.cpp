// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/contents.h"

#include "arico/device/device.h"

namespace Core::Device::Hook {

void MapBuffer(u64 buffer, u32 type, u32 usage, u64 memory, u64 bytes, bool own_memory) {
    Route(Call::MapBuffer,
          [&] {
              return Current().MapBuffer({.buffer = {buffer},
                                          .type = static_cast<MapType>(type),
                                          .usage = static_cast<Usage>(usage),
                                          .memory = {memory, bytes},
                                          .own_memory = own_memory});
          });
}

void UnmapBuffer(u64 memory, u64 bytes) {
    Route(Call::UnmapBuffer, [&] { return Current().UnmapBuffer({memory, bytes}); });
}

void WriteBuffer(u64 buffer, u64 memory, u64 bytes) {
    Route(Call::WriteBuffer, [&] { return Current().WriteBuffer({.buffer = {buffer}, .memory = {memory, bytes}, .writer = Writer::Game}); });
}

void UpdateTexture(u64 texture, u32 subresource) {
    Route(Call::UpdateTexture, [&] { return Current().UpdateTexture({texture}, subresource); });
}

bool WriteTexture(u64 texture, u32 subresource, const u8* data, u32 row_bytes, u32 slice_bytes, u32 width, u32 height) {
    return Route(Call::WriteTexture,
          [&] {
              return Current().WriteTexture({texture}, subresource,
                                            {.data = data, .row_bytes = row_bytes, .slice_bytes = slice_bytes, .width = width, .height = height});
          });
}

void ReadTexture(u64 texture, u32 subresource, u8* out, u32 row_bytes, u32 slice_bytes) {
    Route(Call::ReadTexture, [&] { return Current().ReadTexture({texture}, subresource, out, row_bytes, slice_bytes); });
}

void PrepareReadback(u64 texture, u32 subresource) {
    Route(Call::PrepareReadback, [&] { return Current().PrepareReadback({texture}, subresource); });
}

void ShareBuffer(u64 buffer) {
    Route(Call::ShareBuffer, [&] { return Current().ShareBuffer({buffer}); });
}

void LoadMemory(u64 address, u64 bytes, bool texture_file, const u8* data) {
    Route(Call::LoadMemory, [&] { return Current().LoadMemory({address, bytes}, texture_file, data); });
}

void MoveTexture(u32 queue, u64 to, u64 from, u32 first_mip) {
    Route(Call::MoveTexture, [&] { return Current().MoveTexture({queue}, {to}, {from}, first_mip); });
}

bool MoveRange(u64 destination, u64 source, u64 bytes) {
    return Route(Call::MoveRange, [&] { return Current().MoveRange(destination, source, bytes); });
}

} // namespace Core::Device::Hook
