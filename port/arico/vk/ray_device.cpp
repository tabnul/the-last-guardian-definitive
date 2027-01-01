// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/ray_device.h"

#include <algorithm>
#include <cstdio>

#include "arico/vk/vk_context.h"
#include "base/log.h"

namespace Core::Vk::RayDevice {
namespace {

bool on = false;
u32 scratch_alignment = 256;

class RayHook final : public DeviceExtensionHook {
public:
    RayHook() : DeviceExtensionHook("Ray tracing", 40, Need::All) {}

    void AppendExtensions(vk::Instance, vk::PhysicalDevice physical, std::vector<const char*>& extensions) override {
        // the features are asked for only where the extensions are: a driver may leave a structure it does not know untouched
        const auto known = physical.enumerateDeviceExtensionProperties();
        const auto has = [&](const char* name) {
            return known.result == vk::Result::eSuccess && std::ranges::any_of(known.value, [&](const auto& e) { return std::string_view{e.extensionName} == name; });
        };
        if (!has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) || !has(VK_KHR_RAY_QUERY_EXTENSION_NAME) || !has(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)) {
            return;
        }
        const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceAccelerationStructureFeaturesKHR, vk::PhysicalDeviceRayQueryFeaturesKHR>();
        asked = features.get<vk::PhysicalDeviceAccelerationStructureFeaturesKHR>().accelerationStructure && features.get<vk::PhysicalDeviceRayQueryFeaturesKHR>().rayQuery;
        if (asked) {
            extensions = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
        }
    }

    void OnExtensionsRefused(const std::string& why) override {
        LOG_WARNING(Render_Vulkan, "ray tracing: not available: {}", why);
        asked = false;
    }

    void AppendFeatures(vk::Instance, vk::PhysicalDevice, void*& chain) override {
        if (!asked) {
            return;
        }
        structures = vk::PhysicalDeviceAccelerationStructureFeaturesKHR{.accelerationStructure = true};
        queries = vk::PhysicalDeviceRayQueryFeaturesKHR{.pNext = nullptr, .rayQuery = true};
        structures.pNext = &queries;
        auto* last = static_cast<vk::BaseOutStructure*>(chain);
        while (last->pNext != nullptr) {
            last = last->pNext;
        }
        last->pNext = reinterpret_cast<vk::BaseOutStructure*>(&structures);
    }

    void OnDeviceReady(const Context& context) override {
        if (asked) {
            const auto limits = context.GetPhysicalDevice()
                                    .getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceAccelerationStructurePropertiesKHR>()
                                    .get<vk::PhysicalDeviceAccelerationStructurePropertiesKHR>();
            scratch_alignment = std::max(256u, limits.minAccelerationStructureScratchOffsetAlignment);
        }
        on = asked;
        std::printf("ray tracing: this card %s\n", on ? "can do it" : "cannot do it");
    }

private:
    bool asked = false;
    vk::PhysicalDeviceAccelerationStructureFeaturesKHR structures{};
    vk::PhysicalDeviceRayQueryFeaturesKHR queries{};
};

} // namespace

DeviceExtensionHook& Hook() {
    static RayHook hook;
    return hook;
}

bool On() {
    return on;
}

VkBufferUsageFlags BufferUse() {
    return on ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR : 0;
}

u32 ScratchAlignment() {
    return scratch_alignment;
}

} // namespace Core::Vk::RayDevice
