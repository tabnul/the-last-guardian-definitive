// SPDX-License-Identifier: GPL-2.0-or-later
// The scene the rays shoot at: a search tree for every mesh that stands still, one for everything that moves, and one over all of them.
#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "arico/device/scene_objects.h"
#include "arico/vk/ray_tools.h"
#include "platform/settings/ray_settings.h"

namespace Core::Vk {

class RayTrees {
public:
    /// From the game's thread that walks the scene, while the lighting may be at work with the list before
    void Take(std::shared_ptr<const Device::SceneObjects> list);

    /// Brings the trees up to the newest list, once for each list; the passes after the first use what is there.
    /// False: there is no scene to shoot at. Places in it are metres from Eye().
    [[nodiscard]] bool Build(const std::array<float, 3>& eye, const RaySettings::Values& now, const std::array<float, 3>& to_sun);

    [[nodiscard]] vk::AccelerationStructureKHR Top() const { return top.handle; }
    [[nodiscard]] const std::array<float, 3>& Eye() const { return scene_eye; }
    [[nodiscard]] u64 Frame() const { return frame; }

    /// Gives all memory back
    void DropAll();

private:
    struct Tree {
        vk::AccelerationStructureKHR handle{};
        RayTools::CardBuffer memory;
        vk::DeviceAddress address{};
        u64 used{}; ///< the last frame that needed it
        u64 made{};
        u64 copies_state{}; ///< SceneObject::copies_state its contents were made from
        RayTools::CardBuffer places; ///< the vertices of a packed mesh written out; kept once the tree was made again, for it often is every frame
        std::shared_ptr<std::atomic_bool> empty; ///< set by the job that found nothing to read; null: never
    };

    [[nodiscard]] static bool Make(Tree& out, u64 bytes, vk::AccelerationStructureTypeKHR type);
    static void Drop(Tree& tree);
    template <typename Which>
    void Forget(Which&& which);
    [[nodiscard]] bool FitTop(u64 most_scratch);

    std::mutex handover;
    std::shared_ptr<const Device::SceneObjects> newest; ///< under the lock
    u64 built{}, frame{}; ///< the list the scene was made from; scenes made
    std::array<float, 3> scene_eye{};
    std::unordered_map<u64, Tree> trees; ///< of the meshes that stand still, by MeshKey
    u64 tree_bytes{};
    Tree posed, top;
    RayTools::CardBuffer scratch;
    u64 top_scratch{};
};

} // namespace Core::Vk
