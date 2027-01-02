// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/particle_constants.h"

#include <cstddef>

#include "arico/binding/constant_buffer.h"
#include "arico/binding/game_image.h"
#include "arico/device/bound_objects.h"
#include "arico/tracker/particle_records.h"

namespace Core::Device::ParticleConstants {

namespace {
using Binding::ConstantBuffer;
using NativeDraw::Rd;

/// The last ones this thread wrote
struct Last {
    u64 buffer{}, id{}, address{};
    u32 version{};
    Given values{.known = true};
};
thread_local Last t_last;
thread_local const Given* t_given = nullptr;
constexpr u32 BlockBytes = 0x1f0; ///< the size of the particles' constants

u64 MemoryOf(u64 buffer) {
    return Rd<u64>(buffer, offsetof(ConstantBuffer, address_low)) & 0xff'ffff'ffffull;
}
u32 VersionOf(u64 buffer) { // (each new memory of a buffer gets a new one)
    return Rd<u32>(buffer, offsetof(ConstantBuffer, version));
}
} // namespace

void Note(u64 buffer, u64 source) {
    if (Rd<u32>(buffer, offsetof(ConstantBuffer, byte_count)) != BlockBytes) {
        return;
    }
    t_last = {.buffer = buffer, .id = Bound::NumberOf(buffer), .address = MemoryOf(buffer), .version = VersionOf(buffer),
              .values = {.known = true, .count = Rd<u32>(source, Tracker::RecordCountWord * sizeof(u32)), .first = Rd<u32>(source, Tracker::RecordFirstWord * sizeof(u32))}};
}

Given Noted(u64 buffer_id, u64 address) {
    if (t_given != nullptr) {
        return *t_given;
    }
    if (buffer_id == 0 || t_last.id != buffer_id || t_last.address != address || VersionOf(t_last.buffer) != t_last.version) { // (the id is bound now: its object is there)
        return {};
    }
    return t_last.values;
}

void Give(const Given* constants) {
    t_given = constants;
}

} // namespace Core::Device::ParticleConstants
