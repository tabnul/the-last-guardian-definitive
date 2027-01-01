// SPDX-License-Identifier: GPL-2.0-or-later
// The objects of the game's world as plain data: where each one stands, its mesh and what its parts are made of. The frame code fills the list once a frame
// (arico/frame/scene_table.cpp), whatever the camera or a light sees of it; what needs the whole world, like ray tracing, reads it here.
// No decision of a pass is in it: a reader picks what it needs.
// The idea of one shared object table, kept from frame to frame, is @thearturord's.
#pragma once

#include <array>
#include <memory>
#include <vector>

#include "arico/device/device_interface.h"
#include "base/types.h"

namespace Core::Device {

/// A part of a game buffer
struct SceneBuffer {
    BufferId buffer;
    MemoryRange memory; ///< the whole buffer
    u64 offset{};       ///< of the part, in bytes
    u64 bytes{};
    bool operator==(const SceneBuffer&) const = default;
};

/// What light does at a part of a mesh
enum class Surface : u8 {
    Solid,
    Holes,      ///< a texture cuts holes in it: leaves, cages
    SeeThrough, ///< blended over what is behind it
    Hidden,     ///< never drawn
};

struct ScenePart {
    u32 first_index{};
    u32 index_count{};
    Surface surface{Surface::Solid};
    bool operator==(const ScenePart&) const = default;
};

/// Triangles of 16-bit indices; a vertex starts with its position, three floats
struct SceneMesh {
    SceneBuffer vertices, indices;
    u32 vertex_stride{};
    u32 base_vertex{}; ///< added to every index
    /// A mesh that repeats a few vertices has both, others none: the indices then count in `list`, whose entries name a vertex (low 16 bits) and the place of a matrix
    /// in `copies` in bytes (high 16). A matrix is 16 floats: place = x * row 0 + y * row 1 + z * row 2 + row 3.
    SceneBuffer list, copies;
    [[nodiscard]] bool Packed() const { return list.bytes != 0; }
    std::vector<ScenePart> parts;
    bool operator==(const SceneMesh&) const = default;
};

struct SceneObject {
    u64 key{};                             ///< the same object has the same key in the next frame; only a number
    std::shared_ptr<const SceneMesh> mesh; ///< the same pointer as long as nothing of it changed
    std::array<float, 12> world{};         ///< three rows: world = row * (x, y, z, 1). A posed mesh is in the world already
    std::array<float, 3> low{}, high{};    ///< its box in the world
    u64 copies_state{};                    ///< of a packed mesh: another number when the matrices in `copies` changed. Some are written after the first draw, or every frame
    bool posed{};                          ///< its vertices are made anew every frame
    bool casts_shadow{};                   ///< the game lets it cast shadows
    bool stand_in{};                       ///< a rough shape the game only draws into shadow maps
};

struct SceneObjects {
    u64 frame{}; ///< counts up with every list
    std::vector<SceneObject> objects;
};

/// Who reads the list. As it stands: nobody, and then nothing is gathered
struct SceneReader {
    virtual ~SceneReader() = default;
    /// The render thread, before the list is made
    virtual bool WantsObjects() { return false; }
    /// The render thread, with the finished list. It does not change any more and may be kept
    virtual void TakeObjects(std::shared_ptr<const SceneObjects> /*objects*/) {}
};

/// Set once before the game's threads run; null puts the "nobody" object back. The object must live as long as the game runs
void SetSceneReader(SceneReader* reader);

namespace Detail {
extern SceneReader* scene_reader;
}
[[nodiscard]] inline SceneReader& ObjectReader() { return *Detail::scene_reader; }

} // namespace Core::Device
