// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/ray_trees.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/ray_cache.h"
#include "arico/vk/ray_device.h"
#include "arico/vk/shaders/ray_unpack_comp.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_retire.h"
#include "arico/vk/vk_storage.h"

namespace Core::Vk {

using namespace RayTools;
namespace Stream = Core::Vkb::Stream;
namespace Retire = Core::Device::Retire;

namespace {

namespace Buffers = Core::Device::Buffers;
namespace Storage = Core::Device::Storage;
using Device::SceneMesh;
using Device::SceneObject;
using Device::Surface;

constexpr u64 MiB = 1024 * 1024;
constexpr u32 UnusedFrames = 120; ///< after that a tree goes
constexpr u32 RetryFrames = 30; ///< a tree whose mesh was not there to read is made again after that
constexpr RayCache::Limits Limits{};

/// One mesh of a build. Where its numbers are on the card is known only in the job: contents in the game's memory get their copy there.
struct Shape {
    Storage::Memory vertices, indices;
    u64 vertex_bytes{}, index_bytes{};
    u32 stride{}, base_vertex{};
    Storage::Memory list, copies; ///< of a packed mesh (SceneMesh::Packed)
    u64 list_bytes{}, copies_bytes{};
    CardBuffer places; ///< the same: its vertices written out, positions only
    std::vector<std::pair<u32, u32>> parts; ///< first index, triangles
};

struct TreeBuild {
    vk::AccelerationStructureKHR into{};
    bool every_frame{};
    u64 scratch{};
    std::shared_ptr<std::atomic_bool> empty; ///< Tree::empty
    std::vector<Shape> shapes;
    std::vector<vk::AccelerationStructureGeometryKHR> geometry;
    std::vector<vk::AccelerationStructureBuildRangeInfoKHR> ranges;
};

[[nodiscard]] bool Find(const Device::SceneBuffer& from, Storage::Memory& out) {
    return Buffers::Find(Buffers::Object{from.buffer.value, from.buffer.value, from.memory}, from.offset, from.bytes, out);
}

[[nodiscard]] bool Describe(const SceneMesh& mesh, Shape& out) {
    if (mesh.vertex_stride < 12 || mesh.vertices.bytes < mesh.vertex_stride || !Find(mesh.vertices, out.vertices) || !Find(mesh.indices, out.indices)) {
        return false;
    }
    out.vertex_bytes = mesh.vertices.bytes, out.index_bytes = mesh.indices.bytes;
    out.stride = mesh.vertex_stride, out.base_vertex = mesh.base_vertex;
    for (const Device::ScenePart& part : mesh.parts) {
        if (part.surface == Surface::Solid && part.index_count >= 3 && (u64{part.first_index} + part.index_count) * 2 <= mesh.indices.bytes) {
            out.parts.emplace_back(part.first_index, part.index_count / 3);
        }
    }
    if (out.parts.empty() || !mesh.Packed()) {
        return !out.parts.empty();
    }
    out.list_bytes = mesh.list.bytes, out.copies_bytes = mesh.copies.bytes;
    return mesh.vertex_stride % 4 == 0 && Find(mesh.list, out.list) && Find(mesh.copies, out.copies);
}

/// Bytes of one position that ray_unpack.comp writes
constexpr u32 PlaceBytes = 3 * sizeof(float);

/// The build's list of triangles; without addresses until the job fills them in
void FillGeometry(TreeBuild& build) {
    build.geometry.clear(), build.ranges.clear();
    const vk::Device device = Card().GetDevice();
    for (const Shape& shape : build.shapes) {
        vk::AccelerationStructureGeometryTrianglesDataKHR triangles{.vertexFormat = vk::Format::eR32G32B32Sfloat, .vertexStride = shape.stride,
                                                                    .maxVertex = static_cast<u32>(shape.vertex_bytes / shape.stride - 1), .indexType = vk::IndexType::eUint16};
        if (shape.list_bytes != 0) {
            triangles.vertexStride = PlaceBytes, triangles.maxVertex = static_cast<u32>(shape.list_bytes / sizeof(u32) - 1);
        }
        if (shape.places.buffer && shape.indices.buffer) {
            triangles.vertexData.deviceAddress = shape.places.address;
            triangles.indexData.deviceAddress = device.getBufferAddress({.buffer = shape.indices.buffer}) + shape.indices.offset;
        } else if (shape.vertices.buffer && shape.indices.buffer) {
            triangles.vertexData.deviceAddress = device.getBufferAddress({.buffer = shape.vertices.buffer}) + shape.vertices.offset;
            triangles.indexData.deviceAddress = device.getBufferAddress({.buffer = shape.indices.buffer}) + shape.indices.offset;
        }
        for (const auto& [first, count] : shape.parts) {
            build.geometry.push_back({.geometryType = vk::GeometryTypeKHR::eTriangles, .geometry = {.triangles = triangles}, .flags = vk::GeometryFlagBitsKHR::eOpaque});
            build.ranges.push_back({.primitiveCount = count, .primitiveOffset = first * 2, .firstVertex = shape.base_vertex});
        }
    }
}

[[nodiscard]] vk::AccelerationStructureBuildGeometryInfoKHR InfoOf(const TreeBuild& build) {
    return {.type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = build.every_frame ? vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild : vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild, .dstAccelerationStructure = build.into,
            .geometryCount = static_cast<u32>(build.geometry.size()), .pGeometries = build.geometry.data()};
}

[[nodiscard]] vk::AccelerationStructureBuildSizesInfoKHR SizesOf(const TreeBuild& build) {
    std::vector<u32> counts;
    for (const auto& range : build.ranges) {
        counts.push_back(range.primitiveCount);
    }
    return Card().GetDevice().getAccelerationStructureBuildSizesKHR(vk::AccelerationStructureBuildTypeKHR::eDevice, InfoOf(build), counts);
}

constexpr auto BuildStage = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR;
constexpr auto TreeRead = vk::AccessFlagBits2::eAccelerationStructureReadKHR;
constexpr auto TreeWrite = vk::AccessFlagBits2::eAccelerationStructureWriteKHR;

/// The numbers of ray_unpack.comp, in its order
struct UnpackConstants {
    vk::DeviceAddress vertices, list, copies, result;
    u32 count, vertex_words, vertex_count, copy_words;
};
static_assert(sizeof(UnpackConstants) == 48);

[[nodiscard]] const Pass& UnpackPass() {
    static const Pass made = MakePass(std::span<const u32>{RAY_UNPACK_COMP}, {}, sizeof(UnpackConstants), "unpack");
    return made;
}

/// All builds of one frame, handed to the recording thread in one piece
struct SceneWork {
    std::vector<TreeBuild> builds;
    CardBuffer scratch;
    vk::AccelerationStructureKHR top{};
    Stream::Slice places; ///< the objects in the scene
    u32 place_count{};

    /// The packed meshes' vertices written out, for the builds that follow
    void Unpack(vk::CommandBuffer cmd) {
        const vk::Device device = Card().GetDevice();
        const auto address = [&](const Storage::Memory& at) { return device.getBufferAddress({.buffer = at.buffer}) + at.offset; };
        bool any = false;
        for (const TreeBuild& build : builds) {
            for (const Shape& shape : build.shapes) {
                if (shape.list_bytes == 0) {
                    continue;
                }
                const UnpackConstants numbers{.vertices = address(shape.vertices), .list = address(shape.list), .copies = address(shape.copies),
                                              .result = shape.places.address, .count = static_cast<u32>(shape.list_bytes / sizeof(u32)), .vertex_words = shape.stride / 4,
                                              .vertex_count = static_cast<u32>(shape.vertex_bytes / shape.stride), .copy_words = static_cast<u32>(shape.copies_bytes / 4)};
                if (!any) {
                    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, UnpackPass().pipeline);
                }
                any = true;
                cmd.pushConstants(UnpackPass().layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(numbers), &numbers);
                cmd.dispatch(std::min((numbers.count + 63) / 64, 1024u), (numbers.count + 65535) / 65536, 1);
            }
        }
        if (any) {
            Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite, BuildStage, vk::AccessFlagBits2::eShaderRead);
        }
    }

    void Record(vk::CommandBuffer cmd) {
        Stream::BreakPass(cmd);
        std::vector<Stream::Use> uses;
        for (TreeBuild& build : builds) {
            for (Shape& shape : build.shapes) {
                const bool packed = shape.list_bytes != 0;
                const bool ready = Buffers::ForReading(shape.vertices, shape.vertex_bytes) && Buffers::ForReading(shape.indices, shape.index_bytes) &&
                                   (!packed || (Buffers::ForReading(shape.list, shape.list_bytes) && Buffers::ForReading(shape.copies, shape.copies_bytes)));
                if (!ready) { // nothing to read: its triangles stay out of this build
                    shape.parts.clear();
                    if (build.empty != nullptr) {
                        *build.empty = true;
                    }
                    continue;
                }
                uses.push_back(Stream::BufferUse(shape.vertices.buffer, shape.vertices.offset, shape.vertex_bytes, false));
                uses.push_back(Stream::BufferUse(shape.indices.buffer, shape.indices.offset, shape.index_bytes, false));
                if (packed) {
                    uses.push_back(Stream::BufferUse(shape.list.buffer, shape.list.offset, shape.list_bytes, false));
                    uses.push_back(Stream::BufferUse(shape.copies.buffer, shape.copies.offset, shape.copies_bytes, false));
                }
            }
            std::erase_if(build.shapes, [](const Shape& shape) { return shape.parts.empty(); });
            FillGeometry(build);
        }
        if (!uses.empty()) {
            Stream::Hazard(cmd, std::span<const Stream::Use>{uses}, Stream::Agent::Compute);
        }
        Unpack(cmd);
        // the trees and the working memory of the frame before are written again
        Barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader | BuildStage, TreeRead | TreeWrite, BuildStage, TreeRead | TreeWrite);
        std::vector<vk::AccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<const vk::AccelerationStructureBuildRangeInfoKHR*> ranges;
        u64 used = 0;
        const auto flush = [&] {
            if (!infos.empty()) {
                cmd.buildAccelerationStructuresKHR(infos, ranges);
                Barrier(cmd, BuildStage, TreeWrite, BuildStage, TreeRead | TreeWrite);
            }
            infos.clear(), ranges.clear(), used = 0;
        };
        for (TreeBuild& build : builds) {
            if (used + build.scratch > scratch.bytes) {
                flush();
            }
            auto& info = infos.emplace_back(InfoOf(build));
            info.scratchData.deviceAddress = scratch.address + used;
            ranges.push_back(build.ranges.data());
            used += build.scratch;
        }
        flush();
        const vk::AccelerationStructureGeometryKHR geometry{
            .geometryType = vk::GeometryTypeKHR::eInstances,
            .geometry = {.instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                             .data = {.deviceAddress = Card().GetDevice().getBufferAddress({.buffer = places.buffer}) + places.offset}}}};
        const vk::AccelerationStructureBuildGeometryInfoKHR info{.type = vk::AccelerationStructureTypeKHR::eTopLevel,
                                                                 .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
                                                                 .mode = vk::BuildAccelerationStructureModeKHR::eBuild, .dstAccelerationStructure = top,
                                                                 .geometryCount = 1, .pGeometries = &geometry, .scratchData = {.deviceAddress = scratch.address}};
        const vk::AccelerationStructureBuildRangeInfoKHR range{.primitiveCount = place_count};
        const vk::AccelerationStructureBuildRangeInfoKHR* const range_at = &range;
        cmd.buildAccelerationStructuresKHR(info, range_at);
        // the rays read the trees; and whoever writes a mesh again waits until the builds have read it
        Barrier(cmd, BuildStage, TreeRead | TreeWrite, vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
    }
};

} // namespace

bool RayTrees::Make(Tree& out, u64 bytes, vk::AccelerationStructureTypeKHR type) {
    CardBuffer memory;
    if (!RayTools::Make(memory, bytes, vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR)) {
        return false;
    }
    const auto [result, handle] = Card().GetDevice().createAccelerationStructureKHR({.buffer = memory.buffer, .size = bytes, .type = type});
    if (result != vk::Result::eSuccess) {
        Retire::Later(memory.buffer, memory.memory);
        return false;
    }
    out = {handle, memory, Card().GetDevice().getAccelerationStructureAddressKHR({.accelerationStructure = handle})};
    return true;
}

void RayTrees::Drop(Tree& tree) {
    if (tree.handle) {
        Retire::Later(Retire::Leaving{.buffer = tree.memory.buffer, .tree = tree.handle, .memory = tree.memory.memory});
    }
    if (tree.places.buffer) {
        Retire::Later(tree.places.buffer, tree.places.memory);
    }
    tree = {};
}

void RayTrees::Take(std::shared_ptr<const Device::SceneObjects> list) {
    const std::scoped_lock lock{handover};
    newest = std::move(list);
}

void RayTrees::DropAll() {
    for (auto& [key, tree] : trees) {
        Drop(tree);
    }
    trees.clear();
    Drop(posed), Drop(top);
    if (scratch.buffer) {
        Retire::Later(scratch.buffer, scratch.memory);
    }
    scratch = {}, built = 0, tree_bytes = 0;
    const std::scoped_lock lock{handover};
    newest = nullptr;
}

template <typename Which>
void RayTrees::Forget(Which&& which) {
    std::erase_if(trees, [&](auto& entry) {
        if (!which(entry.second)) {
            return false;
        }
        tree_bytes -= entry.second.memory.bytes;
        Drop(entry.second);
        return true;
    });
}

bool RayTrees::Build(const std::array<float, 3>& eye, const RaySettings::Values& now, const std::array<float, 3>& to_sun) {
    std::shared_ptr<const Device::SceneObjects> objects; // held until the end: a newer list may arrive meanwhile
    {
        const std::scoped_lock lock{handover};
        objects = newest;
    }
    if (objects == nullptr) {
        return false;
    }
    if (built == objects->frame) {
        return static_cast<bool>(top.handle);
    }
    built = objects->frame, ++frame;
    const std::span<const SceneObject> all{objects->objects};
    std::vector<u64> keys(all.size());
    for (u32 i = 0; i < all.size(); ++i) {
        keys[i] = all[i].mesh != nullptr && !all[i].posed ? RayCache::MeshKey(*all[i].mesh) : 0;
    }
    Forget([&](const Tree& tree) { return *tree.empty && tree.made + RetryFrames < frame; });
    const RayCache::Reach reach{.eye = eye, .range = now.range, .to_sun = to_sun, .sun_range = now.sun != 0 ? now.sun_length : 0};
    const RayCache::Plan plan = RayCache::MakePlan(all, reach, Limits, [&](const SceneObject& object) {
        const auto tree = trees.find(keys[&object - all.data()]);
        return tree == trees.end() ? RayCache::TreeState::Missing : tree->second.copies_state != object.copies_state ? RayCache::TreeState::Old : RayCache::TreeState::Good;
    });

    auto work = std::make_unique<SceneWork>();
    u64 most_scratch = 0;
    const auto add = [&](TreeBuild&& build, const vk::AccelerationStructureBuildSizesInfoKHR& sizes) {
        build.scratch = (sizes.buildScratchSize + RayDevice::ScratchAlignment() - 1) & ~u64{RayDevice::ScratchAlignment() - 1};
        most_scratch = std::max(most_scratch, build.scratch);
        work->builds.push_back(std::move(build));
    };
    const auto room_for_places = [](const Shape& shape, CardBuffer& out) {
        return UnpackPass().pipeline && RayTools::Make(out, shape.list_bytes / sizeof(u32) * PlaceBytes,
                                                       vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR);
    };
    for (const u32 index : plan.build) {
        TreeBuild build;
        Shape& shape = build.shapes.emplace_back();
        if (!Describe(*all[index].mesh, shape)) {
            continue; // its contents are not there yet: tried again in the next frame
        }
        if (shape.list_bytes != 0) {
            if (!room_for_places(shape, shape.places)) {
                continue;
            }
            Retire::Later(shape.places.buffer, shape.places.memory); // only this build reads it
        }
        FillGeometry(build);
        const auto sizes = SizesOf(build);
        Tree tree;
        if (!Make(tree, sizes.accelerationStructureSize, vk::AccelerationStructureTypeKHR::eBottomLevel)) {
            continue;
        }
        tree.made = frame, tree.copies_state = all[index].copies_state, tree.empty = build.empty = std::make_shared<std::atomic_bool>(false);
        build.into = tree.handle;
        trees[keys[index]] = tree;
        tree_bytes += tree.memory.bytes;
        add(std::move(build), sizes);
    }

    for (const u32 index : plan.again) {
        Tree& tree = trees.at(keys[index]);
        TreeBuild build;
        Shape& shape = build.shapes.emplace_back();
        // the same mesh with other places: its tree has the right size already
        if (!Describe(*all[index].mesh, shape) || shape.list_bytes == 0 || (!tree.places.buffer && !room_for_places(shape, tree.places))) {
            continue;
        }
        shape.places = tree.places;
        FillGeometry(build);
        const auto sizes = SizesOf(build);
        if (sizes.accelerationStructureSize > tree.memory.bytes) {
            continue;
        }
        tree.made = frame, tree.copies_state = all[index].copies_state, tree.empty = build.empty = std::make_shared<std::atomic_bool>(false);
        build.into = tree.handle;
        add(std::move(build), sizes);
    }

    std::vector<vk::AccelerationStructureInstanceKHR> places;
    const auto place = [&](const Tree& tree, const std::array<float, 12>& world) {
        vk::AccelerationStructureInstanceKHR& at = places.emplace_back();
        for (u32 row = 0; row < 3; ++row) {
            for (u32 column = 0; column < 4; ++column) {
                at.transform.matrix[row][column] = world[row * 4 + column] - (column == 3 ? eye[row] : 0);
            }
        }
        at.mask = 0xff;
        at.flags = static_cast<VkGeometryInstanceFlagsKHR>(vk::GeometryInstanceFlagBitsKHR::eTriangleFacingCullDisable);
        at.accelerationStructureReference = tree.address;
    };
    for (const u32 index : plan.standing) {
        if (const auto tree = trees.find(keys[index]); tree != trees.end()) {
            tree->second.used = frame;
            place(tree->second, all[index].world);
        }
    }
    TreeBuild moving{.every_frame = true};
    u64 moving_triangles = 0;
    for (const u32 index : plan.posed) {
        if (Shape shape; Describe(*all[index].mesh, shape)) {
            for (const auto& [first, triangles] : shape.parts) {
                moving_triangles += triangles;
            }
            moving.shapes.push_back(std::move(shape));
        }
    }
    if (!moving.shapes.empty()) {
        FillGeometry(moving);
        const auto sizes = SizesOf(moving);
        if (posed.memory.bytes < sizes.accelerationStructureSize) { // with room to grow, so it is not made again every time someone comes closer
            Drop(posed);
            static_cast<void>(Make(posed, sizes.accelerationStructureSize + sizes.accelerationStructureSize / 4, vk::AccelerationStructureTypeKHR::eBottomLevel));
        }
        if (posed.handle) {
            moving.into = posed.handle;
            add(std::move(moving), sizes);
            place(posed, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
        }
    }
    if (!FitTop(most_scratch)) {
        return false;
    }
    work->scratch = scratch, work->top = top.handle, work->place_count = static_cast<u32>(places.size());
    work->places = Stream::HostRing(std::max<u64>(places.size(), 1) * sizeof(places[0]), 16);
    if (work->places.data == nullptr) {
        return false;
    }
    std::memcpy(work->places.data, places.data(), places.size() * sizeof(places[0]));
    scene_eye = eye;
    Stream::Defer(Stream::Work::Dispatch, [work = std::move(work)](vk::CommandBuffer cmd) { work->Record(cmd); });

    Forget([&](const Tree& tree) { return tree.used + UnusedFrames < frame; });
    if (frame == 1 || frame == 60 || frame % 3600 == 0) {
        Say(fmt::format("{} objects in the scene of {}, {} meshes ({} MB, {} made again), {} moving ({} triangles), {} waiting, {} left out", places.size(), all.size(), trees.size(), tree_bytes / MiB,
                        plan.again.size(), plan.posed.size(), moving_triangles, plan.waiting, plan.left_out));
    }
    return true;
}

bool RayTrees::FitTop(u64 most_scratch) {
    if (!top.handle) {
        const vk::AccelerationStructureGeometryKHR geometry{.geometryType = vk::GeometryTypeKHR::eInstances,
                                                            .geometry = {.instances = vk::AccelerationStructureGeometryInstancesDataKHR{}}};
        const vk::AccelerationStructureBuildGeometryInfoKHR info{.type = vk::AccelerationStructureTypeKHR::eTopLevel,
                                                                 .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace, .geometryCount = 1,
                                                                 .pGeometries = &geometry};
        const auto sizes = Card().GetDevice().getAccelerationStructureBuildSizesKHR(vk::AccelerationStructureBuildTypeKHR::eDevice, info, Limits.objects + 1);
        if (!Make(top, sizes.accelerationStructureSize, vk::AccelerationStructureTypeKHR::eTopLevel)) {
            return false;
        }
        top_scratch = sizes.buildScratchSize;
    }
    const u64 wanted = std::max({most_scratch, top_scratch, 32 * MiB});
    if (scratch.bytes < wanted) {
        Retire::Later(scratch.buffer, scratch.memory);
        scratch = {};
        return RayTools::Make(scratch, wanted, vk::BufferUsageFlagBits::eStorageBuffer);
    }
    return true;
}

} // namespace Core::Vk
