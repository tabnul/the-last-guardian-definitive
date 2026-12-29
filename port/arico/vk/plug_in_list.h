// SPDX-License-Identifier: GPL-2.0-or-later
// The registered objects of one plug-in point (pass_listener.h, device_extension_hook.h), in a fixed order.
#pragma once

#include <algorithm>
#include <string_view>
#include <vector>

namespace Core::Vk {

/// `T` has `name` and `order`: a lower order comes first, equal orders go by name, so the order never depends on who registered first.
/// The list does not own the objects, and has no lock: the plug-in point says when it may change.
template <class T>
class PlugInList {
public:
    /// False, and nothing changes, when something of that name is in the list already (the object itself included)
    [[nodiscard]] bool Add(T& item) {
        const std::string_view name{item.name};
        if (std::ranges::any_of(items, [&](const T* other) { return name == other->name; })) {
            return false;
        }
        items.insert(std::ranges::find_if(items, [&](const T* other) { return item.order != other->order ? item.order < other->order : name < other->name; }), &item);
        return true;
    }
    /// An object that is not in the list is no error
    void Remove(T& item) { std::erase(items, &item); }

    [[nodiscard]] bool Empty() const { return items.empty(); }
    [[nodiscard]] auto begin() const { return items.begin(); }
    [[nodiscard]] auto end() const { return items.end(); }
    [[nodiscard]] auto rbegin() const { return items.rbegin(); }
    [[nodiscard]] auto rend() const { return items.rend(); }

private:
    std::vector<T*> items;
};

} // namespace Core::Vk
