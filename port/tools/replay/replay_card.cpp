// SPDX-License-Identifier: GPL-2.0-or-later
#include "tools/replay/replay_card.h"

#include <array>
#include <cstring>
#include <memory>
#include <vector>

#include <fmt/format.h>

#include "arico/output/vkb_device.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_setup.h"
#include "platform/window/sdl_window.h" // the kinds of windows

namespace Core::Replay {

bool HasCard(std::string& why) {
    static vk::detail::DynamicLoader loader{std::string{}};
    const auto get = loader.success() ? loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr") : nullptr;
    if (get == nullptr) {
        why = "there is no Vulkan driver";
        return false;
    }
    const auto version_of = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    u32 version = 0;
    if (version_of == nullptr || create == nullptr || version_of(&version) != VK_SUCCESS || version < Vk::TargetVulkanApiVersion) {
        why = "the Vulkan driver is older than 1.3";
        return false;
    }
    const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = Vk::TargetVulkanApiVersion};
    const VkInstanceCreateInfo info{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    VkInstance instance{};
    if (create(&info, nullptr, &instance) != VK_SUCCESS) {
        why = "the Vulkan driver does not start";
        return false;
    }
    const auto devices_of = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get(instance, "vkEnumeratePhysicalDevices"));
    const auto facts_of = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get(instance, "vkGetPhysicalDeviceProperties"));
    const auto extensions_of = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get(instance, "vkEnumerateDeviceExtensionProperties"));
    u32 count = 0;
    devices_of(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    devices_of(instance, &count, devices.data());
    why = "no graphics card with a Vulkan driver";
    bool found = false;
    for (const VkPhysicalDevice device : devices) {
        VkPhysicalDeviceProperties facts{};
        facts_of(device, &facts);
        u32 number = 0;
        extensions_of(device, nullptr, &number, nullptr);
        std::vector<VkExtensionProperties> has(number);
        extensions_of(device, nullptr, &number, has.data());
        const char* missing = facts.apiVersion < Vk::TargetVulkanApiVersion ? "Vulkan 1.3" : nullptr;
        for (const char* name : {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
                                 VK_EXT_ROBUSTNESS_2_EXTENSION_NAME}) { // (what Context cannot do without)
            bool there = false;
            for (const VkExtensionProperties& e : has) {
                there |= std::strcmp(e.extensionName, name) == 0;
            }
            missing = missing != nullptr || there ? missing : name;
        }
        if (missing == nullptr) {
            found = true;
            break;
        }
        why = fmt::format("{} lacks {}", facts.deviceName, missing);
    }
    reinterpret_cast<PFN_vkDestroyInstance>(get(instance, "vkDestroyInstance"))(instance, nullptr);
    return found;
}

bool OpenCard(int card, std::string& error) {
    static std::unique_ptr<Vk::Context> context; // (never taken down: the process ends with it)
    context = std::make_unique<Vk::Context>(Frontend::WindowSystemType::Headless, card);
    Vkb::Device::Init(*context);
    if (!Device::CardMemory::Open()) {
        error = "the draw path's store does not open";
        return false;
    }
    return true;
}

} // namespace Core::Replay
