// SPDX-License-Identifier: GPL-2.0-or-later
// Which objects take part in the ray scene of a frame, and which trees are made for it. Only decisions: no Vulkan, no memory. The work itself is in ray_recorder.cpp.
//
// A mesh that stands still gets a tree once and keeps it. Everything that is posed anew each frame (Trico, the boy, cloth) goes into one tree together, made from
// scratch every frame: one build of many triangles costs the card far less than many small ones, and it never gets worse with time.
// Between the two are packed meshes whose copies are moved (SceneObject::copies_state): they keep their tree, and its contents are made again when they changed.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <vector>

#include "arico/device/scene_objects.h"
#include "base/types.h"

namespace Core::Vk::RayCache {

struct Limits {
    u32 objects = 8192;           ///< in the scene
    u32 new_meshes = 128;         ///< trees made in a frame...
    u32 new_triangles = 500'000;  ///< ...and their triangles. One mesh is always allowed, whatever its size
    u32 posed_triangles = 400'000;
    u32 changed_triangles = 200'000; ///< of the trees made again in a frame, one always allowed; the others keep their old shape for now
};

struct Reach {
    std::array<float, 3> eye{};
    float range{};                 ///< metres around the eye
    std::array<float, 3> to_sun{}; ///< length 1
    float sun_range{};             ///< metres from the eye toward the sun in which things can cast a shadow into the range; 0: no sun
};

struct Plan {
    std::vector<u32> standing; ///< objects whose mesh has its tree, or gets it now
    std::vector<u32> build;    ///< of those, one object for each tree to be made now
    std::vector<u32> again;    ///< the same for trees that stay but need new contents
    std::vector<u32> posed;    ///< objects that go into the shared tree
    u32 waiting{};             ///< objects whose mesh has to wait for a later frame
    u32 left_out{};            ///< posed objects past the limit
};

/// The triangles rays can hit. What a texture cuts holes in is not among them: as a solid sheet it would cast the shadow of a wall
[[nodiscard]] inline u32 SolidTriangles(const Device::SceneMesh& mesh) {
    u32 count = 0;
    for (const Device::ScenePart& part : mesh.parts) {
        count += part.surface == Device::Surface::Solid ? part.index_count / 3 : 0;
    }
    return count;
}

/// The same mesh gives the same number, also when two objects each have a description of it
[[nodiscard]] inline u64 MeshKey(const Device::SceneMesh& mesh) {
    u64 key = 0xcbf29ce484222325ull;
    const auto mix = [&](u64 value) {
        key = (key ^ value) * 0x9e3779b97f4a7c15ull;
        key ^= key >> 32;
    };
    for (const Device::SceneBuffer* buffer : {&mesh.vertices, &mesh.indices, &mesh.list, &mesh.copies}) {
        mix(buffer->buffer.value);
        mix(buffer->memory.address);
        mix(buffer->offset);
        mix(buffer->bytes);
    }
    mix(mesh.vertex_stride);
    mix(mesh.base_vertex);
    for (const Device::ScenePart& part : mesh.parts) {
        mix((u64{part.first_index} << 32) | part.index_count);
        mix(static_cast<u64>(part.surface));
    }
    return key;
}

/// Metres between the eye and the object's box; 0 inside it
[[nodiscard]] inline float Distance(const Device::SceneObject& object, const std::array<float, 3>& eye) {
    float square = 0;
    for (u32 i = 0; i < 3; ++i) {
        const float away = std::max({object.low[i] - eye[i], eye[i] - object.high[i], 0.0f});
        square += away * away;
    }
    return std::sqrt(square);
}

/// Can the object be hit by a ray of this frame: near the eye, or between what is near and the sun
[[nodiscard]] inline bool InReach(const Device::SceneObject& object, const Reach& reach) {
    if (Distance(object, reach.eye) <= reach.range) {
        return true;
    }
    if (reach.sun_range <= 0) {
        return false;
    }
    std::array<float, 3> middle{};
    float along = 0, size = 0, square = 0;
    for (u32 i = 0; i < 3; ++i) {
        const float half = (object.high[i] - object.low[i]) * 0.5f;
        middle[i] = object.low[i] + half - reach.eye[i];
        along += middle[i] * reach.to_sun[i];
        size += half * half;
    }
    along = std::clamp(along, 0.0f, reach.sun_range);
    for (u32 i = 0; i < 3; ++i) {
        const float away = middle[i] - reach.to_sun[i] * along;
        square += away * away;
    }
    const float near = reach.range + std::sqrt(size);
    return square <= near * near;
}

enum class TreeState : u8 {
    Missing,
    Old, ///< there is one, made from other contents
    Good,
};

/// `state_of(object)`: the TreeState of its mesh
template <typename StateOf>
[[nodiscard]] Plan MakePlan(std::span<const Device::SceneObject> objects, const Reach& reach, const Limits& limits, StateOf&& state_of) {
    struct Near {
        float distance;
        u32 index;
    };
    std::vector<Near> order;
    order.reserve(objects.size());
    for (u32 i = 0; i < objects.size(); ++i) {
        const Device::SceneObject& object = objects[i];
        if (object.casts_shadow && !object.stand_in && object.mesh != nullptr && InReach(object, reach) && SolidTriangles(*object.mesh) != 0) {
            order.push_back({Distance(object, reach.eye), i});
        }
    }
    std::ranges::sort(order, [](const Near& a, const Near& b) { return a.distance != b.distance ? a.distance < b.distance : a.index < b.index; });
    Plan plan;
    std::vector<u64> now, again; ///< the meshes of Plan::build and Plan::again, sorted
    /// false: it is in the list
    const auto note = [](std::vector<u64>& list, u64 key) {
        const auto at = std::ranges::lower_bound(list, key);
        const bool fresh = at == list.end() || *at != key;
        if (fresh) {
            list.insert(at, key);
        }
        return fresh;
    };
    u32 new_triangles = 0, posed_triangles = 0, changed_triangles = 0;
    for (const Near& near : order) {
        const Device::SceneObject& object = objects[near.index];
        if (plan.standing.size() + plan.posed.size() >= limits.objects) {
            break;
        }
        const u32 triangles = SolidTriangles(*object.mesh);
        if (object.posed) {
            if (posed_triangles + triangles > limits.posed_triangles) {
                ++plan.left_out;
                continue;
            }
            posed_triangles += triangles;
            plan.posed.push_back(near.index);
            continue;
        }
        const TreeState state = state_of(object);
        if (state == TreeState::Old && (plan.again.empty() || changed_triangles + triangles <= limits.changed_triangles) && note(again, MeshKey(*object.mesh))) {
            changed_triangles += triangles;
            plan.again.push_back(near.index);
        }
        if (state == TreeState::Missing) {
            const u64 key = MeshKey(*object.mesh);
            if (!std::ranges::binary_search(now, key)) {
                if (!plan.build.empty() && (plan.build.size() >= limits.new_meshes || new_triangles + triangles > limits.new_triangles)) {
                    ++plan.waiting;
                    continue;
                }
                new_triangles += triangles;
                note(now, key);
                plan.build.push_back(near.index);
            }
        }
        plan.standing.push_back(near.index);
    }
    return plan;
}

} // namespace Core::Vk::RayCache
