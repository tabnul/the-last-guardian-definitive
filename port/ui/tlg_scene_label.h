// tlg: the scene the game is in, for log lines.
#pragma once
#include <mutex>
#include <string>
#include <string_view>

namespace TlgStats {
/// The scene the game is in, for log lines (tlg_lua.cpp sets it at every mission scene).
inline std::mutex scene_label_mutex;
inline std::string scene_label{"(boot)"};
inline void SetScene(std::string_view label) {
    std::scoped_lock lock{scene_label_mutex};
    scene_label.assign(label);
}
inline std::string SceneLabel() {
    std::scoped_lock lock{scene_label_mutex};
    return scene_label;
}
} // namespace TlgStats
