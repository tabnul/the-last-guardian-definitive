// SPDX-License-Identifier: GPL-2.0-or-later
// Plug-in point for features that need something of the Vulkan instance or device (extensions, device features) and start with it: DLSS, XeSS, Reflex.
//
// Register before the Vulkan context is made (RegisterRenderFeatures, app/tlggpu.cpp): the context asks for the instance's extensions first thing. The hooks are
// called on the thread that makes the context, one after the other; the list needs no lock.
//
// The calls, in this order: AppendInstanceExtensions, AppendExtensions (OnExtensionsRefused right after it), AppendFeatures, OnDeviceReady, and at the end OnDeviceDestroy.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "arico/vk/vk_common.h"
#include "base/types.h"

namespace Core::Vk {

class Context;

struct DeviceExtensionHook {
    /// What happens when not every device extension a hook asks for can be had
    enum class Need {
        All,         ///< it gets none of them, and is told so
        WhatThereIs, ///< it gets the others
    };

    const char* const name; ///< unique
    const int order;        ///< lower comes first; equal: by name
    const Need need;

    DeviceExtensionHook(const char* name_, int order_, Need need_ = Need::All) : name{name_}, order{order_}, need{need_} {}
    DeviceExtensionHook(const DeviceExtensionHook&) = delete;
    DeviceExtensionHook& operator=(const DeviceExtensionHook&) = delete;
    virtual ~DeviceExtensionHook() = default;

    /// Adds to the list the instance is made with, which has the engine's own in it: only names it lacks, and only ones the system has
    virtual void AppendInstanceExtensions(std::vector<const char*>&) {}
    /// Adds the device extensions the feature needs to an empty list of its own; one that is on already may be named again. The names stay valid for good.
    virtual void AppendExtensions(vk::Instance, vk::PhysicalDevice, std::vector<const char*>&) {}
    /// The feature runs a model in compute shaders: the device gets derivatives in compute shaders and packed integer dot products, where it has them. Asked before
    /// AppendExtensions; what came of it is in the context (IsFsr4Int8Supported).
    [[nodiscard]] virtual bool RunsModelShaders() const { return false; }
    /// Need::All, and not all could be had: none is on. The feature stays off, and adds nothing in AppendFeatures.
    virtual void OnExtensionsRefused([[maybe_unused]] const std::string& why) {}
    /// `chain`: the structures the device is made with, from vk::PhysicalDeviceFeatures2 on (or from what a hook before this one put in front). The feature switches on what
    /// it needs in the structures that are there, and links in the ones that are not; it owns those, and they stay until OnDeviceReady. `chain` is the new first one.
    virtual void AppendFeatures(vk::Instance, vk::PhysicalDevice, [[maybe_unused]] void*& chain) {}
    /// The device is there. Of the context only GetInstance, GetPhysicalDevice and GetDevice can be used: its queues and its memory allocator come right after this.
    virtual void OnDeviceReady(const Context&) {}
    /// The device is still there and goes next. Called in the opposite order. Closing the game ends the process without it.
    virtual void OnDeviceDestroy() {}
};

/// False: a hook of that name is there already
[[nodiscard]] bool Register(DeviceExtensionHook& hook);
void Unregister(DeviceExtensionHook& hook);
[[nodiscard]] bool AnyDeviceExtensionHook();
[[nodiscard]] bool AnyRunsModelShaders();

/// These call all hooks.
void AppendInstanceExtensions(std::vector<const char*>& extensions);
/// The device extensions to add for the hooks: not in `enabled`, in `available`, each once, and no more than `room`
[[nodiscard]] std::vector<const char*> DeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device, std::span<const char* const> enabled,
                                                        std::span<const std::string> available, size_t room);
void AppendFeatures(vk::Instance instance, vk::PhysicalDevice physical_device, void*& chain);
void DeviceReady(const Context& context);
void DeviceDestroy();

} // namespace Core::Vk
