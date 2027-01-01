// SPDX-License-Identifier: GPL-2.0-or-later
// The shared list of the world's objects. Place and state are read every frame. A mesh is read once and kept as long as its buffers and parts stay the same,
// because following the game's records costs far more than comparing them. The idea of the kept table is @thearturord's.
#include "arico/frame/scene_table.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "arico/binding/draw_item.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/material.h"
#include "arico/binding/mesh.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/scene.h"
#include "arico/binding/scene_node.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/device/scene_objects.h"

namespace Core::Frame {
namespace {

using namespace Core::Binding;
using namespace Core::NativeGuest;
using Device::SceneBuffer;
using Device::SceneMesh;
using Device::SceneObject;
using Device::SceneObjects;
using Device::ScenePart;
using Device::Surface;

constexpr u32 Categories = sizeof(SceneLists::view_lists) / sizeof(GameArray);
constexpr u32 MaxParts = 256;
constexpr u64 RereadEvery = 64; ///< frames: a material can change while the buffers stay, so every mesh is read again now and then
constexpr u64 ForgetAfter = 600; ///< frames an object may be away before its mesh is dropped

constexpr u32 HiddenObject = 0x101;       ///< DrawItem::draw_flags
constexpr u32 NoShadowObject = 0x200;     ///< the same
constexpr u32 ShadowOnlyObject = 0x400;   ///< the same: a rough shape for the shadow maps
constexpr u32 HiddenMaterial = 0x200;     ///< Material::material_flags
constexpr u32 HolesMaterial = 0x1;        ///< the same: a texture decides where it is
constexpr u32 OpaqueKind = 0;             ///< Material::material_kind
constexpr u32 PosedMeshKind = 2;          ///< the same: skin, cloth and hair, see-through when it blends
constexpr u8 TriangleList = 0;            ///< MeshPart::primitive_kind
constexpr u32 CopyBytes = 16 * sizeof(float); ///< a matrix of GpuBuffers::streams[Copies]
constexpr u32 PosedKind = 1;              ///< DrawItem::draw_kind

/// What tells one state of a mesh from another without reading its parts
struct MeshMark {
    u64 vertex_buffer{}, vertex_id{}, index_buffer{}, index_id{}, parts{};
    u64 list_buffer{}, list_id{}, copies_buffer{}, copies_id{}; ///< of a mesh that repeats itself, else 0
    u32 part_count{}, first_vertex{};
    bool operator==(const MeshMark&) const = default;
};

struct Kept {
    MeshMark mark;
    std::shared_ptr<const SceneMesh> mesh; ///< null: it cannot be read as triangles
};
struct KeptObject {
    std::array<Kept, 2> meshes; ///< a posed object has two buffers in turn, all others use the first
    u64 seen{};
};

std::unordered_map<u64, KeptObject> kept; ///< by the object's address; render thread only
u64 frame_number = 0;

/// A buffer from its first byte to its last, as a draw binds it
bool ReadBuffer(u64 buffer, SceneBuffer& out) {
    if (buffer == 0) {
        return false;
    }
    out.buffer = {R<u64>(buffer + offsetof(GraphicsTexture, id))};
    out.memory = {R<u64>(buffer + offsetof(GraphicsTexture, memory)), R<u32>(buffer + offsetof(GraphicsTexture, width))};
    out.offset = 0;
    out.bytes = out.memory.bytes;
    return out.memory.address != 0 && out.bytes != 0;
}

/// The buffer of a mesh's numbered stream when its entries have the size asked for; 0 = the mesh does not have it (the game then puts an empty one there)
u64 StreamBuffer(u64 buffers, u32 number, u32 stride) {
    if (R<u32>(buffers + offsetof(GpuBuffers, extra_object_count)) <= number) {
        return 0;
    }
    const u64 list = R<u64>(buffers + offsetof(GpuBuffers, streams));
    const u64 stream = list != 0 ? R<u64>(ItemAt<u64>(list, number)) : 0;
    if (stream == 0 || R<u32>(stream + offsetof(GpuBufferObject, stride)) != stride || R<u32>(stream + offsetof(GpuBufferObject, used_count)) == 0) {
        return 0;
    }
    const u64 holder = R<u64>(stream + offsetof(GpuBufferObject, buffer));
    return holder != 0 ? R<u64>(holder + offsetof(GpuBuffer, buffer)) : 0;
}

/// As the game finds it when it makes its batches
u64 PartMaterial(u64 part) {
    if (const u64 own = R<u64>(part + offsetof(MeshPart, override_material)); own != 0) {
        return own;
    }
    if (const u64 material = R<u64>(part + offsetof(MeshPart, material)); material != 0) {
        return material;
    }
    const u64 source = R<u64>(part + offsetof(MeshPart, material_source));
    return source != 0 ? R<u64>(source + offsetof(PartGeometry, fallback_material)) : 0;
}

Surface PartSurface(u64 part) {
    const u64 material = PartMaterial(part);
    if (material == 0) {
        return Surface::Hidden;
    }
    const u32 flags = R<u32>(material + offsetof(Material, material_flags));
    if ((flags & HiddenMaterial) != 0) {
        return Surface::Hidden;
    }
    if ((flags & HolesMaterial) != 0) {
        return Surface::Holes;
    }
    const u32 kind = R<u32>(material + offsetof(Material, material_kind));
    return kind == OpaqueKind || (kind == PosedMeshKind && R<s32>(material + offsetof(Material, blend_kind)) == 0) ? Surface::Solid : Surface::SeeThrough;
}

std::shared_ptr<const SceneMesh> ReadMesh(const MeshMark& mark, u32 vertex_stride, u32 index_stride) {
    auto mesh = std::make_shared<SceneMesh>();
    if (index_stride != sizeof(u16) || vertex_stride < 3 * sizeof(float) || !ReadBuffer(mark.vertex_buffer, mesh->vertices) ||
        !ReadBuffer(mark.index_buffer, mesh->indices)) {
        return nullptr;
    }
    if (mark.list_buffer != 0 && (!ReadBuffer(mark.list_buffer, mesh->list) || !ReadBuffer(mark.copies_buffer, mesh->copies))) {
        return nullptr;
    }
    mesh->vertex_stride = vertex_stride;
    mesh->base_vertex = mark.first_vertex;
    const u64 index_count = mesh->indices.bytes / sizeof(u16);
    const u32 count = std::min(mark.part_count, MaxParts);
    mesh->parts.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        const u64 part = R<u64>(ItemAt<u64>(mark.parts, i));
        if (part == 0 || R<u8>(part + offsetof(MeshPart, primitive_kind)) != TriangleList) {
            continue;
        }
        const u64 first = R<u32>(part + offsetof(MeshPart, first_index));
        const u64 indices = 3ull * R<u32>(part + offsetof(MeshPart, triangle_count));
        if (indices == 0 || first + indices > index_count) {
            continue; // never past the end of the index data
        }
        mesh->parts.push_back({static_cast<u32>(first), static_cast<u32>(indices), PartSurface(part)});
    }
    return mesh->parts.empty() ? nullptr : std::shared_ptr<const SceneMesh>{std::move(mesh)};
}


/// The mesh of `object` this frame, from what was kept when nothing changed
std::shared_ptr<const SceneMesh> FindMesh(u64 object, bool posed, Kept& entry) {
    u64 model = 0;
    if (posed) {
        // the vertices this frame's skinning finished with are in the entry that is not marked as the current one
        const u32 current = R<u32>(object + offsetof(DrawItem, skinned_buffer_index)) & 1;
        model = R<u64>(ItemAt<u64>(object + offsetof(DrawItem, skinned_buffers), current ^ 1));
    } else if (model = R<u64>(object + offsetof(DrawItem, preferred_model)); model == 0) {
        model = R<u64>(object + offsetof(DrawItem, model));
    }
    const u64 holder = model != 0 ? R<u64>(model + offsetof(MeshBuffer, holder)) : 0;
    const u64 buffers = holder != 0 ? R<u64>(holder + offsetof(MeshBufferHolder, buffers)) : 0;
    if (buffers == 0) {
        return nullptr; // not made before it is first drawn
    }
    const u64 vertices = R<u64>(buffers + offsetof(GpuBuffers, vertex_object)), indices = R<u64>(buffers + offsetof(GpuBuffers, index_object));
    const u64 vertex_buffer = vertices != 0 ? R<u64>(vertices + offsetof(GpuBufferObject, buffer)) : 0;
    const u64 index_buffer = indices != 0 ? R<u64>(indices + offsetof(GpuBufferObject, buffer)) : 0;
    if (vertex_buffer == 0 || index_buffer == 0) {
        return nullptr;
    }
    // the ids count up with every buffer made, so a buffer at the address of an old one is not taken for it
    MeshMark mark{.vertex_buffer = R<u64>(vertex_buffer + offsetof(GpuBuffer, buffer)), .index_buffer = R<u64>(index_buffer + offsetof(GpuBuffer, buffer)),
                  .parts = R<u64>(object + offsetof(DrawItem, parts.data)), .part_count = R<u32>(object + offsetof(DrawItem, parts.count)),
                  .first_vertex = R<u32>(object + offsetof(DrawItem, first_vertex))};
    if (mark.vertex_buffer == 0 || mark.index_buffer == 0 || mark.parts == 0) {
        return nullptr;
    }
    mark.vertex_id = R<u64>(mark.vertex_buffer + offsetof(GraphicsTexture, id));
    mark.index_id = R<u64>(mark.index_buffer + offsetof(GraphicsTexture, id));
    if (!posed) {
        mark.list_buffer = StreamBuffer(buffers, StreamNumber::CopiedVertices, sizeof(u32));
        mark.copies_buffer = StreamBuffer(buffers, StreamNumber::Copies, CopyBytes);
        if (mark.list_buffer != 0 && mark.copies_buffer != 0) {
            mark.list_id = R<u64>(mark.list_buffer + offsetof(GraphicsTexture, id));
            mark.copies_id = R<u64>(mark.copies_buffer + offsetof(GraphicsTexture, id));
        } else {
            mark.list_buffer = mark.copies_buffer = 0;
        }
    }
    const bool turn = (frame_number + (object >> 6)) % RereadEvery == 0;
    if (mark == entry.mark && !turn) {
        return entry.mesh;
    }
    auto mesh = ReadMesh(mark, R<u32>(vertex_buffer + offsetof(GpuBuffer, stride)), R<u32>(indices + offsetof(GpuBufferObject, stride)));
    entry.mark = mark;
    if (mesh == nullptr || entry.mesh == nullptr || *mesh != *entry.mesh) {
        entry.mesh = std::move(mesh);
    }
    return entry.mesh;
}

/// A number for the matrices of a packed mesh. The game writes some of them after the first draw and others every frame, and does not tell its device each time,
/// so they are read: some hundred kilobytes in the largest scenes, about 0.05 ms.
u64 CopiesState(const SceneMesh& mesh) {
    if (!mesh.Packed() || A18::IsPhantom(mesh.copies.memory.address)) {
        return 0;
    }
    u64 state = 0xcbf29ce484222325ull;
    const u64 from = mesh.copies.memory.address + mesh.copies.offset;
    for (u64 at = 0; at + sizeof(u64) <= mesh.copies.bytes; at += sizeof(u64)) {
        state = (state ^ R<u64>(from + at)) * 0x100000001b3ull;
        state ^= state >> 32;
    }
    return state;
}

void ReadPlace(u64 node, SceneObject& out) {
    // the game's matrix is for row vectors: its columns are our rows
    const u64 matrix = node + offsetof(SceneNode, local_to_world);
    for (u32 row = 0; row < 3; ++row) {
        for (u32 column = 0; column < 4; ++column) {
            out.world[row * 4 + column] = R<float>(ItemAt<float>(matrix, column * 4 + row));
        }
        out.low[row] = R<float>(ItemAt<float>(node + offsetof(SceneNode, world_box_low), row));
        out.high[row] = R<float>(ItemAt<float>(node + offsetof(SceneNode, world_box_high), row));
    }
}

void GatherList(u64 list, SceneObjects& out) {
    const u64 data = R<u64>(list + offsetof(GameArray, data));
    const u32 count = data != 0 ? R<u32>(list + offsetof(GameArray, count)) : 0;
    for (u32 i = 0; i < count; ++i) {
        const u64 object = R<u64>(ItemAt<u64>(data, i));
        if (object == 0 || R<u32>(object + offsetof(DrawItem, live)) == 0) {
            continue;
        }
        const u32 flags = R<u32>(object + offsetof(DrawItem, draw_flags));
        const u64 node = R<u64>(object + offsetof(DrawItem, node));
        if ((flags & HiddenObject) != 0 || node == 0 || R<u32>(node + offsetof(SceneNode, shown)) == 0) {
            continue;
        }
        const bool posed = R<u32>(object + offsetof(DrawItem, draw_kind)) == PosedKind;
        KeptObject& mine = kept[object];
        mine.seen = frame_number;
        const u32 slot = posed ? R<u32>(object + offsetof(DrawItem, skinned_buffer_index)) & 1 : 0;
        auto mesh = FindMesh(object, posed, mine.meshes[slot]);
        if (mesh == nullptr) {
            continue;
        }
        SceneObject& entry = out.objects.emplace_back();
        entry.key = object;
        entry.mesh = std::move(mesh);
        entry.copies_state = CopiesState(*entry.mesh);
        entry.posed = posed;
        entry.casts_shadow = (flags & NoShadowObject) == 0;
        entry.stand_in = (flags & ShadowOnlyObject) != 0;
        ReadPlace(node, entry);
    }
}

/// An object marked "no shadow" often has an invisible twin of the same size that casts it in its place. Rays want the one that is
/// seen, so that one is marked as casting; the twin stays marked as a stand-in.
void PairStandIns(SceneObjects& list) {
    using Box = std::array<float, 6>;
    const auto box_of = [](const SceneObject& object) {
        return Box{object.low[0], object.low[1], object.low[2], object.high[0], object.high[1], object.high[2]};
    };
    std::vector<Box> stand_ins;
    for (const SceneObject& object : list.objects) {
        if (object.stand_in) {
            stand_ins.push_back(box_of(object));
        }
    }
    std::ranges::sort(stand_ins);
    for (SceneObject& object : list.objects) {
        if (!object.stand_in && !object.casts_shadow) {
            object.casts_shadow = std::ranges::binary_search(stand_ins, box_of(object));
        }
    }
}

} // namespace

void GatherSceneObjects(u64 scene) {
    if (!Device::ObjectReader().WantsObjects()) {
        kept.clear(); // the buffers it names may be gone when it is wanted again
        return;
    }
    ++frame_number;
    auto list = std::make_shared<SceneObjects>();
    list->frame = frame_number;
    list->objects.reserve(kept.size() + 64);
    for (u32 category = 0; category < Categories; ++category) {
        GatherList(scene + offsetof(Scene, lists.view_lists) + sizeof(GameArray) * category, *list);
    }
    PairStandIns(*list);
    if (frame_number % ForgetAfter == 0) {
        std::erase_if(kept, [](const auto& entry) { return entry.second.seen + ForgetAfter < frame_number; });
    }
    Device::ObjectReader().TakeObjects(std::move(list));
}

} // namespace Core::Frame
