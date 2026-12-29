// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/device_extension_hook.h"

#include <algorithm>
#include <string_view>

#include "arico/vk/plug_in_list.h"

namespace Core::Vk {

namespace {
PlugInList<DeviceExtensionHook> hooks;

template <class Names>
bool Has(const Names& names, std::string_view name) {
    return std::ranges::any_of(names, [&](const auto& other) { return name == other; });
}
} // namespace

bool Register(DeviceExtensionHook& hook) { return hooks.Add(hook); }
void Unregister(DeviceExtensionHook& hook) { hooks.Remove(hook); }
bool AnyDeviceExtensionHook() { return !hooks.Empty(); }
bool AnyRunsModelShaders() {
    return std::ranges::any_of(hooks, [](const DeviceExtensionHook* hook) { return hook->RunsModelShaders(); });
}

void AppendInstanceExtensions(std::vector<const char*>& extensions) {
    for (DeviceExtensionHook* hook : hooks) {
        hook->AppendInstanceExtensions(extensions);
    }
}

std::vector<const char*> DeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device, std::span<const char* const> enabled,
                                          std::span<const std::string> available, size_t room) {
    std::vector<const char*> added;
    for (DeviceExtensionHook* hook : hooks) {
        std::vector<const char*> asked;
        hook->AppendExtensions(instance, physical_device, asked);
        const size_t before = added.size();
        std::string why;
        for (const char* name : asked) {
            if (Has(enabled, name) || Has(added, name)) {
                continue;
            }
            if (!Has(available, name)) {
                why += std::string{why.empty() ? "" : ", "} + "the graphics card has no " + name;
            } else if (added.size() >= room) {
                why += std::string{why.empty() ? "" : ", "} + "no room in the engine's list for " + name;
            } else {
                added.push_back(name);
            }
        }
        if (hook->need == DeviceExtensionHook::Need::All && !why.empty()) {
            added.resize(before);
            hook->OnExtensionsRefused(why);
        }
    }
    return added;
}

void AppendFeatures(vk::Instance instance, vk::PhysicalDevice physical_device, void*& chain) {
    for (DeviceExtensionHook* hook : hooks) {
        hook->AppendFeatures(instance, physical_device, chain);
    }
}

void DeviceReady(const Context& context) {
    for (DeviceExtensionHook* hook : hooks) {
        hook->OnDeviceReady(context);
    }
}

void DeviceDestroy() {
    for (auto hook = hooks.rbegin(); hook != hooks.rend(); ++hook) {
        (*hook)->OnDeviceDestroy();
    }
}

} // namespace Core::Vk
