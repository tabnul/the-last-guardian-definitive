// SPDX-License-Identifier: GPL-2.0-or-later
// The plug-in point around making the Vulkan device: the order of the hooks, which extensions they get, and what happens when they cannot have them.
#include <array>
#include <cassert>
#include <cstdio>
#include <string>
#include <utility>

#include "arico/vk/device_extension_hook.h"

using namespace Core::Vk;
using Need = DeviceExtensionHook::Need;
using Names = std::vector<std::string>;

namespace {
std::string calls;
std::string Taken() { return std::exchange(calls, {}); }

struct Noting : DeviceExtensionHook {
    using DeviceExtensionHook::DeviceExtensionHook;
    std::vector<const char*> needs;
    std::string refused;
    vk::BaseOutStructure own{};
    const Context* ready{};
    void Note(const char* what) const { calls += std::string{name} + what + " "; }

    void AppendInstanceExtensions(std::vector<const char*>& extensions) override { extensions.push_back(name); }
    void AppendExtensions(vk::Instance, vk::PhysicalDevice, std::vector<const char*>& extensions) override {
        Note("+");
        assert(extensions.empty()); // each hook has a list of its own
        extensions = needs;
    }
    void OnExtensionsRefused(const std::string& why) override {
        Note("!");
        refused = why;
    }
    void AppendFeatures(vk::Instance, vk::PhysicalDevice, void*& chain) override {
        own.pNext = static_cast<vk::BaseOutStructure*>(chain);
        chain = &own;
    }
    void OnDeviceReady(const Context& context) override {
        Note(">");
        ready = &context;
    }
    void OnDeviceDestroy() override { Note("<"); }
};

const std::array<const char*, 2> enabled{"on1", "on2"};
const std::array<std::string, 6> available{"on1", "on2", "x1", "x2", "x3", "x4"};
Names Ask(size_t room = 100) {
    const auto got = DeviceExtensions({}, {}, enabled, available, room);
    return {got.begin(), got.end()};
}

void EmptyList() {
    assert(!AnyDeviceExtensionHook());
    std::vector<const char*> extensions{"engine"};
    AppendInstanceExtensions(extensions);
    assert(extensions.size() == 1);
    assert(Ask().empty());
    int features{};
    void* chain = &features;
    AppendFeatures({}, {}, chain);
    assert(chain == &features);
    DeviceDestroy();
    DeviceExtensionHook silent{"silent", 0}; // overrides nothing: is called, and changes nothing
    assert(Register(silent) && AnyDeviceExtensionHook());
    AppendFeatures({}, {}, chain);
    assert(chain == &features && Ask().empty());
    assert(!AnyRunsModelShaders());
    Unregister(silent);
    assert(!AnyDeviceExtensionHook());
}

void ModelShaders() {
    struct Model : DeviceExtensionHook {
        using DeviceExtensionHook::DeviceExtensionHook;
        bool runs{};
        bool RunsModelShaders() const override { return runs; }
    };
    Model first{"first", 1}, second{"second", 2};
    assert(!AnyRunsModelShaders());
    assert(Register(first) && Register(second));
    assert(!AnyRunsModelShaders());
    second.runs = true;
    assert(AnyRunsModelShaders()); // one of them is enough
    Unregister(second);
    assert(!AnyRunsModelShaders());
    Unregister(first);
}

void Order() {
    alignas(16) static const std::array<char, 16> storage{}; // a hook here only looks at which context it gets, never into it
    const Context& context = reinterpret_cast<const Context&>(storage);
    Noting late{"late", 9}, b{"b", 5}, a{"a", 5}, early{"early", -1};
    const std::array<std::array<Noting*, 4>, 3> orders{{{&late, &b, &a, &early}, {&a, &b, &early, &late}, {&b, &early, &late, &a}}};
    for (const auto& order : orders) {
        for (Noting* hook : order) {
            assert(Register(*hook));
        }
        std::vector<const char*> extensions{"engine"};
        AppendInstanceExtensions(extensions);
        assert((Names{extensions.begin(), extensions.end()} == Names{"engine", "early", "a", "b", "late"}));
        (void)Ask();
        assert(Taken() == "early+ a+ b+ late+ ");
        vk::BaseOutStructure engine{};
        void* chain = &engine;
        AppendFeatures({}, {}, chain);
        assert(chain == &late.own && late.own.pNext == &b.own && b.own.pNext == &a.own && a.own.pNext == &early.own && early.own.pNext == &engine);
        DeviceReady(context);
        assert(Taken() == "early> a> b> late> " && a.ready == &context);
        DeviceDestroy(); // the opposite order
        assert(Taken() == "late< b< a< early< ");
        for (Noting* hook : order) {
            Unregister(*hook);
        }
    }
}

void NamesAndUnregister() {
    Noting a{"a", 1}, same_name{"a", 2}, b{"b", 1}, stranger{"stranger", 1};
    assert(Register(a) && Register(b));
    assert(!Register(a) && !Register(same_name));
    Unregister(stranger);
    Unregister(same_name);
    DeviceDestroy();
    assert(Taken() == "b< a< ");
    Unregister(a);
    DeviceDestroy();
    assert(Taken() == "b< ");
    Unregister(b);
    assert(!AnyDeviceExtensionHook());
}

void Extensions() {
    Noting first{"first", 1}, second{"second", 2, Need::WhatThereIs}, third{"third", 3};
    assert(Register(first) && Register(second) && Register(third));

    // what is on already, or asked for before, is not added again
    first.needs = {"on1", "x1", "x1"};
    second.needs = {"x1", "x2"};
    third.needs = {"x2", "on2", "x3"};
    assert((Ask() == Names{"x1", "x2", "x3"}));
    assert(first.refused.empty() && second.refused.empty() && third.refused.empty());

    // one the graphics card lacks: "all" gets nothing and is told which one, "what there is" gets the others; the hooks after it get theirs
    first.needs = {"x1", "gone", "x2"};
    second.needs = {"lost", "x3"};
    third.needs = {"x4"};
    (void)Taken();
    assert((Ask() == Names{"x3", "x4"}));
    assert(Taken() == "first+ first! second+ third+ "); // told right after it asked
    assert(first.refused.find("gone") != std::string::npos && first.refused.find("x1") == std::string::npos);
    assert(second.refused.empty() && third.refused.empty());

    // the engine's list is full: the same, and no more than fits
    first.refused.clear();
    first.needs = {"x1"};
    second.needs = {"x2", "x3"};
    third.needs = {"on1", "x4"};
    assert((Ask(2) == Names{"x1", "x2"}));
    assert(first.refused.empty() && second.refused.empty() && third.refused.find("x4") != std::string::npos);
    // a refused hook leaves the room to the next one
    first.needs = {"x1", "x2", "x3"};
    second.needs = {"x4"};
    third.needs = {};
    assert((Ask(2) == Names{"x4"}));
    assert(!first.refused.empty());
    // with no room at all, what is on already is no reason to refuse
    first.refused.clear();
    first.needs = {"on1", "on2"};
    second.needs = {};
    assert(Ask(0).empty() && first.refused.empty());

    for (Noting* hook : {&first, &second, &third}) {
        Unregister(*hook);
    }
}
} // namespace

int main() {
    EmptyList();
    ModelShaders();
    Order();
    NamesAndUnregister();
    Extensions();
    std::puts("device-extension-hook-test: ok");
}
