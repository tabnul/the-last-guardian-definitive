// SPDX-License-Identifier: GPL-2.0-or-later
// Which objects of a frame rays can hit, and how the work of making their trees is spread over the frames.
#include <cassert>
#include <memory>
#include <vector>

#include "arico/vk/ray_cache.h"

using namespace Core;
using namespace Core::Vk::RayCache;

namespace {

std::shared_ptr<const Device::SceneMesh> Mesh(u64 address, u32 triangles, Device::Surface surface = Device::Surface::Solid) {
    auto mesh = std::make_shared<Device::SceneMesh>();
    mesh->vertices.memory.address = address;
    mesh->vertices.bytes = 3200;
    mesh->vertex_stride = 32;
    mesh->parts.push_back({0, triangles * 3, surface});
    return mesh;
}

/// A box of one metre around x, y, z
Device::SceneObject At(float x, float y, float z, std::shared_ptr<const Device::SceneMesh> mesh) {
    Device::SceneObject object{};
    object.mesh = std::move(mesh);
    object.low = {x - 0.5f, y - 0.5f, z - 0.5f};
    object.high = {x + 0.5f, y + 0.5f, z + 0.5f};
    object.casts_shadow = true;
    return object;
}

const auto None = [](const Device::SceneObject&) { return TreeState::Missing; };
const auto All = [](const Device::SceneObject&) { return TreeState::Good; };
const auto Changed = [](const Device::SceneObject&) { return TreeState::Old; };

void WhatTakesPart() {
    std::vector<Device::SceneObject> objects(6, At(5, 0, 0, Mesh(0x1000, 10)));
    objects[1].casts_shadow = false;
    objects[2].stand_in = true;
    objects[3].mesh = nullptr;
    objects[4].mesh = Mesh(0x2000, 10, Device::Surface::Holes);
    objects[5] = At(500, 0, 0, Mesh(0x3000, 10));
    const Plan plan = MakePlan(objects, {.range = 100}, {}, All);
    assert(plan.standing == std::vector<u32>{0} && plan.build.empty() && plan.posed.empty() && plan.waiting == 0);
}

void SunSide() {
    const Reach reach{.range = 50, .to_sun = {0, 1, 0}, .sun_range = 200};
    assert(InReach(At(10, 150, 0, nullptr), reach));    // high above: its shadow falls here
    assert(!InReach(At(10, -150, 0, nullptr), reach));  // as far below: it cannot
    assert(!InReach(At(10, 400, 0, nullptr), reach));
    assert(!InReach(At(150, 150, 0, nullptr), reach));
    assert(!InReach(At(10, 150, 0, nullptr), {.range = 50})); // no sun
    assert(Distance(At(0, 0, 0, nullptr), {0.2f, 0, 0}) == 0);
}

void OneTreePerMesh() {
    const std::vector<Device::SceneObject> objects{At(9, 0, 0, Mesh(0x1000, 10)), At(5, 0, 0, Mesh(0x1000, 10)), At(7, 0, 0, Mesh(0x2000, 10))};
    const Plan plan = MakePlan(objects, {.range = 100}, {}, None);
    assert((plan.standing == std::vector<u32>{1, 2, 0})); // the nearest first
    assert((plan.build == std::vector<u32>{1, 2}));
    assert(MeshKey(*Mesh(0x1000, 10)) == MeshKey(*Mesh(0x1000, 10)) && MeshKey(*Mesh(0x1000, 10)) != MeshKey(*Mesh(0x1000, 11)));
}

/// Packed meshes share their vertices: the list and the matrices tell them apart
void PackedMeshes() {
    const auto packed = [](u64 list, u64 copies) {
        auto mesh = std::make_shared<Device::SceneMesh>(*Mesh(0x1000, 10));
        mesh->list.memory.address = list;
        mesh->list.bytes = 120;
        mesh->copies.memory.address = copies;
        mesh->copies.bytes = 640;
        return mesh;
    };
    assert(packed(0x5000, 0x6000)->Packed() && !Mesh(0x1000, 10)->Packed());
    assert(MeshKey(*packed(0x5000, 0x6000)) == MeshKey(*packed(0x5000, 0x6000)));
    assert(MeshKey(*packed(0x5000, 0x6000)) != MeshKey(*packed(0x5000, 0x7000)));
    assert(MeshKey(*packed(0x5000, 0x6000)) != MeshKey(*packed(0x5400, 0x6000)));
    assert(MeshKey(*packed(0x5000, 0x6000)) != MeshKey(*Mesh(0x1000, 10)));
}

void WorkIsSpread() {
    std::vector<Device::SceneObject> objects;
    for (u32 i = 0; i < 5; ++i) {
        objects.push_back(At(static_cast<float>(i), 0, 0, Mesh(0x1000 * (i + 1), 100)));
    }
    Plan plan = MakePlan(objects, {.range = 100}, {.new_meshes = 2}, None);
    assert(plan.build.size() == 2 && plan.standing.size() == 2 && plan.waiting == 3);
    plan = MakePlan(objects, {.range = 100}, {.new_triangles = 250}, None);
    assert(plan.build.size() == 2 && plan.waiting == 3);
    plan = MakePlan(objects, {.range = 100}, {.new_triangles = 10}, None); // a mesh above the limit still gets its turn
    assert(plan.build.size() == 1 && plan.waiting == 4);
    plan = MakePlan(objects, {.range = 100}, {.objects = 3}, All);
    assert(plan.standing.size() == 3);
}

/// A mesh with other contents keeps its tree: made again once, however many objects show it, and past the limit it waits with its old shape
void MadeAgain() {
    const std::vector<Device::SceneObject> objects{At(9, 0, 0, Mesh(0x1000, 100)), At(5, 0, 0, Mesh(0x1000, 100)), At(7, 0, 0, Mesh(0x2000, 100))};
    Plan plan = MakePlan(objects, {.range = 100}, {}, Changed);
    assert((plan.again == std::vector<u32>{1, 2}) && plan.build.empty() && (plan.standing == std::vector<u32>{1, 2, 0}));
    plan = MakePlan(objects, {.range = 100}, {.changed_triangles = 150}, Changed);
    assert((plan.again == std::vector<u32>{1}) && plan.standing.size() == 3 && plan.waiting == 0);
    plan = MakePlan(objects, {.range = 100}, {.changed_triangles = 10}, Changed); // a mesh above the limit still gets its turn
    assert((plan.again == std::vector<u32>{1}));
    assert(MakePlan(objects, {.range = 100}, {}, All).again.empty());
}

void Posed() {
    std::vector<Device::SceneObject> objects{At(1, 0, 0, Mesh(0x1000, 100)), At(2, 0, 0, Mesh(0x2000, 100)), At(3, 0, 0, Mesh(0x3000, 100))};
    for (auto& object : objects) {
        object.posed = true;
    }
    const Plan plan = MakePlan(objects, {.range = 100}, {.posed_triangles = 250}, None);
    assert((plan.posed == std::vector<u32>{0, 1}) && plan.left_out == 1 && plan.build.empty() && plan.standing.empty());
}

} // namespace

int main() {
    WhatTakesPart();
    SunSide();
    OneTreePerMesh();
    PackedMeshes();
    WorkIsSpread();
    MadeAgain();
    Posed();
}
