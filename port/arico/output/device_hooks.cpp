// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/output/device_hooks.h"

#include "arico/output/native_vkb_aa.h"
#include "arico/output/native_vkb_dlss_glue.h"
#include "arico/output/native_vkb_xess_glue.h"
#include "arico/output/vkb_reflex.h"
#include "arico/vk/device_extension_hook.h"
#include "arico/vk/vk_context.h"
#include "base/log.h"

namespace Core::Output {

namespace {

/// FSR 4 native AA (native_vkb_fsr4.cpp, TLG_VKB_FSR4): its INT8 model passes; =0: the device without what they need
struct FsrHook final : Vk::DeviceExtensionHook {
    FsrHook() : DeviceExtensionHook{"FSR", 0} {}
    bool RunsModelShaders() const override { return Vkb::Aa::Fsr4Switch(); }
};

/// NGX looks after a missing extension itself, so DLSS takes what there is
struct DlssHook final : Vk::DeviceExtensionHook {
    DlssHook() : DeviceExtensionHook{"DLSS", 10, Need::WhatThereIs} {}
    void AppendInstanceExtensions(std::vector<const char*>& extensions) override { Vkb::DlssGlue::AppendInstanceExtensions(extensions); }
    void AppendExtensions(vk::Instance instance, vk::PhysicalDevice physical, std::vector<const char*>& extensions) override {
        Vkb::DlssGlue::AppendDeviceExtensions(instance, physical, extensions);
    }
    void OnDeviceReady(const Vk::Context& context) override { Vkb::DlssGlue::Initialize(context.GetInstance(), context.GetPhysicalDevice(), context.GetDevice()); }
};

/// VK_NV_low_latency2 with present ids (vkb_reflex.h), asked for whenever the card has the present id feature: the NVIDIA Reflex setting changes live
struct ReflexHook final : Vk::DeviceExtensionHook {
    ReflexHook() : DeviceExtensionHook{"Reflex", 20} {}
    void AppendExtensions(vk::Instance, vk::PhysicalDevice physical, std::vector<const char*>& extensions) override {
        asked = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDevicePresentIdFeaturesKHR>().get<vk::PhysicalDevicePresentIdFeaturesKHR>().presentId;
        if (asked) {
            extensions = {VK_KHR_PRESENT_ID_EXTENSION_NAME, VK_NV_LOW_LATENCY_2_EXTENSION_NAME};
        }
    }
    void OnExtensionsRefused(const std::string& why) override {
        asked = false;
        LOG_INFO(Render_Vulkan, "vkb reflex: {}", why);
    }
    /// Behind the last structure: the chain keeps its first one, which XeSS starts from
    void AppendFeatures(vk::Instance, vk::PhysicalDevice, void*& chain) override {
        if (asked) {
            auto* last = static_cast<vk::BaseOutStructure*>(chain);
            while (last->pNext != nullptr) {
                last = last->pNext;
            }
            last->pNext = reinterpret_cast<vk::BaseOutStructure*>(&present_id);
        }
    }
    void OnDeviceReady(const Vk::Context& context) override { VkbVulkan::Reflex::Init(context.GetDevice(), asked); }

    vk::PhysicalDevicePresentIdFeaturesKHR present_id{.presentId = true};
    bool asked{}; ///< and, once the device is made, on
};

/// XeSS takes all of its extensions or none: a missing one would fail inside XeSS later
struct XessHook final : Vk::DeviceExtensionHook {
    XessHook() : DeviceExtensionHook{"XeSS", 30} {}
    void AppendInstanceExtensions(std::vector<const char*>& extensions) override { Vkb::XessGlue::AppendInstanceExtensions(extensions); }
    void AppendExtensions(vk::Instance instance, vk::PhysicalDevice physical, std::vector<const char*>& extensions) override {
        Vkb::XessGlue::AppendDeviceExtensions(instance, physical, extensions);
    }
    void OnExtensionsRefused(const std::string& why) override { Vkb::XessGlue::DeviceExtensionsRefused(why); }
    void AppendFeatures(vk::Instance instance, vk::PhysicalDevice physical, void*& chain) override {
        chain = Vkb::XessGlue::AppendDeviceFeatures(instance, physical, chain);
    }
    void OnDeviceReady(const Vk::Context& context) override { Vkb::XessGlue::Initialize(context.GetInstance(), context.GetPhysicalDevice(), context.GetDevice()); }
};

} // namespace

std::array<Vk::DeviceExtensionHook*, 4> DeviceHooks() {
    static FsrHook fsr;
    static DlssHook dlss;
    static ReflexHook reflex;
    static XessHook xess;
    return {&fsr, &dlss, &reflex, &xess};
}

} // namespace Core::Output
