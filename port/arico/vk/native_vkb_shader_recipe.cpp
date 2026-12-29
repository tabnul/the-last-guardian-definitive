// SPDX-License-Identifier: GPL-2.0-or-later
// TLG_VKB_SHADER_RECIPES: Arico Engine's shader recipes (see the header); the build process that reads them is native_vkb_shader_build.cpp

#include "arico/vk/native_vkb_shader_recipe.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <xxhash.h>

#include "base/log.h"
#include "base/game.h"
#include "base/folders.h"
#include "arico/diag/switch_reader.h"
#include "arico/vk/native_vkb_shader_fields.h"
#include "arico/vk/native_vkb_shader_recipe_format.h"
#include "arico/device/stage_program.h"

namespace Core::Vkb::ShaderRecipe {
namespace {

// ---- recording ----

/// Guest memory the translator read on this thread since the recording started, by address (the bytes as it read them)
thread_local std::map<u64, std::vector<u8>> regions;
/// a read at an address already kept with other bytes, or no memory for the copy: this recording gives no recipe (counted)
thread_local const char* recording_broken = nullptr;

void Record(const void* address, const void* bytes, size_t size) noexcept { // called from the translator's noexcept reads
    if (address == nullptr || size == 0) {
        return;
    }
    try {
        auto& kept = regions[reinterpret_cast<u64>(address)];
        const size_t common = std::min(kept.size(), size);
        if (std::memcmp(kept.data(), bytes, common) != 0) { // the game changed it between two reads of one translation
            recording_broken = "the translation read one address twice with different bytes";
        }
        if (kept.size() < size) {
            kept.assign(static_cast<const u8*>(bytes), static_cast<const u8*>(bytes) + size);
        }
    } catch (...) {
        recording_broken = "no memory for the recording";
    }
}

struct Writer {
    std::vector<u8> out;
    void Raw(const void* p, size_t n) {
        const auto* b = static_cast<const u8*>(p);
        out.insert(out.end(), b, b + n);
    }
    template <typename T>
    void Pod(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        Raw(&v, sizeof(T));
    }
    void Bytes(const void* p, size_t n) {
        Pod(static_cast<u64>(n));
        Raw(p, n);
    }
};

std::filesystem::path build_folder; ///< SetFolder: a build process has no game serial to name the folder with

std::filesystem::path RecipeFolder() {
    if (!build_folder.empty()) {
        return build_folder;
    }
    static const std::filesystem::path dir = [] {
        auto d = Base::PathOf(Base::Folder::Cache) / (Base::game_serial + "-vkb-recipes");
        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        if (ec) {
            LOG_ERROR(Render_Vulkan, "vkb shader recipes: could not create {}: {}; no recipes are kept", d.string(), ec.message());
            return std::filesystem::path{};
        }
        return d;
    }();
    return dir;
}

std::atomic<u64> c_recorded{0}, c_not_taken{0}, c_no_folder{0}, c_broken{0};

} // namespace

bool On() {
    // default on; =0: none recorded and none imported (the old behaviour)
    static const bool on = Core::Diag::On("TLG_VKB_SHADER_RECIPES", true);
    return on;
}

std::filesystem::path Folder() {
    return RecipeFolder();
}

void SetFolder(const std::filesystem::path& folder) {
    build_folder = folder;
}

Recording::Recording(bool active) : active_{active} {
    if (active_) {
        regions.clear();
        recording_broken = nullptr;
        Core::Program::guest_read_hook = &Record;
    }
}

Recording::~Recording() {
    if (active_) {
        Core::Program::guest_read_hook = nullptr;
        regions.clear();
        c_not_taken.fetch_add(1, std::memory_order_relaxed);
    }
}

std::vector<u8> Encode(const ShaderStore::Inputs& in, std::span<const u32> flat, u32 local_x, const std::map<u64, std::vector<u8>>& read) {
    Writer w;
    w.Pod(Magic);
    w.Pod(Version);
    w.Pod(static_cast<u32>(sizeof(Core::Program::RuntimeInfo)));
    w.Pod(static_cast<u32>(sizeof(Core::Program::Bindings)));
    w.Pod(ShaderFields::LayoutId());
    w.Pod(static_cast<u32>(in.runtime.hw_stage == Core::Program::HwStage::Compute ? 1 : 0));
    w.Pod(static_cast<u32>(in.runtime.hw_stage));
    w.Pod(static_cast<u32>(in.runtime.sw_stage));
    w.Pod(static_cast<u64>(in.params.hash));
    w.Pod(static_cast<u64>(in.params.Base()));
    w.Pod(static_cast<u64>(in.params.code.size()));
    w.Raw(in.params.user_data.data(), in.params.user_data.size_bytes());
    w.Bytes(flat.data(), flat.size_bytes());
    w.Pod(in.runtime);
    w.Pod(in.start);
    w.Pod(in.salt);
    w.Pod(local_x);
    w.Pod(static_cast<u64>(read.size()));
    for (const auto& [address, bytes] : read) {
        w.Pod(address);
        w.Bytes(bytes.data(), bytes.size());
    }
    w.Pod(static_cast<u64>(XXH3_64bits(w.out.data(), w.out.size())));
    return std::move(w.out);
}

void Recording::Take(const ShaderStore::Inputs& in, const Core::Program::StageInfo& info, u32 local_x) {
    if (!active_) {
        return;
    }
    active_ = false;
    Core::Program::guest_read_hook = nullptr;
    auto read = std::move(regions);
    regions.clear();
    const auto folder = RecipeFolder();
    if (folder.empty()) { // said once when the folder could not be made; every recipe lost so is counted (report: dropped_no_folder)
        c_no_folder.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // the program itself, at its guest address (the translation reads it there: its base, inline constants)
    auto& program = read[in.params.Base()];
    if (program.size() > in.params.code.size_bytes()) {
        recording_broken = "the translation read past the end of the program's code";
    } else if (std::memcmp(program.data(), in.params.code.data(), program.size()) != 0) {
        recording_broken = "the program's bytes changed during the translation";
    }
    program.assign(reinterpret_cast<const u8*>(in.params.code.data()), reinterpret_cast<const u8*>(in.params.code.data()) + in.params.code.size_bytes());
    if (recording_broken != nullptr) {
        if (c_broken.fetch_add(1) < 3) { // all are counted (report: dropped_recording_broken)
            LOG_WARNING(Render_Vulkan, "vkb shader recipes: no recipe for program {:#x}: {}", in.params.hash, recording_broken);
        }
        return;
    }

    auto recipe = Encode(in, info.FlatUserData(), local_x, read);
    const u64 digest = XXH3_64bits(recipe.data(), recipe.size());
    if (ShaderStore::QueueWrite(folder / fmt::format("{:016x}_{}_{}_{:016x}.vkr", in.params.hash, static_cast<u32>(in.runtime.hw_stage), static_cast<u32>(in.runtime.sw_stage), digest),
                            std::move(recipe))) {
        c_recorded.fetch_add(1, std::memory_order_relaxed);
    }
}

namespace {

/// The recipe import's record of `store` (every recipes-built-<part>.txt): recipe file name -> every store file that held its stage, or "-"
/// (this build cannot make it: its reason was counted when it was tried). A recipe has a line per start that handled it, in the part file
/// of that start's part count, so the lines are facts without an order: the recipe is held while any of its files exists.
std::unordered_map<std::string, std::vector<std::string>> ReadRecord(const std::filesystem::path& store) {
    std::unordered_map<std::string, std::vector<std::string>> record;
    std::error_code ec;
    for (std::filesystem::directory_iterator it{store, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (!name.starts_with("recipes-built-") || !name.ends_with(".txt")) {
            continue;
        }
        std::ifstream f{it->path()};
        std::string line;
        while (std::getline(f, line)) { // line by line: a line cut by a stopped process spoils only itself
            std::istringstream words{line};
            std::string recipe, held, more;
            if (words >> recipe >> held && !(words >> more) && recipe.ends_with(".vkr") && (held == "-" || held.ends_with(".vst"))) {
                record[recipe].push_back(held);
            }
        }
    }
    return record;
}

/// Recipes a build process stopped on before (crash, hang), by file name: the game's parent wrote them (native_vkb_shader_prebuild.cpp)
std::unordered_map<std::string, std::string> ReadLeftOut(const std::filesystem::path& store) {
    std::unordered_map<std::string, std::string> left;
    std::ifstream f{RecipeLeftOutFile(store)};
    std::string name, how;
    while (f >> name && std::getline(f, how)) {
        left.emplace(name, how.empty() ? "?" : how.substr(1));
    }
    return left;
}

} // namespace

Pending FindPending(const std::filesystem::path& store, const std::filesystem::path& recipe_dir, u32 part, u32 parts) {
    Pending p;
    const auto record = ReadRecord(store);
    const auto left = ReadLeftOut(store);
    std::unordered_set<std::string> stored; // the store's files (a recorded file that is gone, removed as damaged or by hand, is built again)
    std::error_code ec;
    for (std::filesystem::directory_iterator it{store, ec}, end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".vst") {
            stored.insert(it->path().filename().string());
        }
    }
    for (std::filesystem::directory_iterator it{recipe_dir, ec}, end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".vkr") {
            continue;
        }
        const auto name = it->path().filename().string();
        const u64 pgm = std::strtoull(name.c_str(), nullptr, 16); // <program>_<hw>_<sw>_<digest>.vkr: a program's recipes stay in one part
        if (parts != 0 && pgm % parts != part) {
            continue;
        }
        ++p.recipes;
        if (left.contains(name)) {
            ++p.left_out;
            continue;
        }
        if (const auto r = record.find(name); r != record.end()) {
            if (std::ranges::any_of(r->second, [&](const std::string& held) { return stored.contains(held); })) {
                ++p.held;
                continue;
            }
            if (std::ranges::find(r->second, "-") != r->second.end()) {
                ++p.cannot;
                continue;
            }
            ++p.repaired; // its stage's file is gone: built again
        }
        p.files.push_back(it->path());
    }
    p.folder_unreadable = static_cast<bool>(ec);
    std::sort(p.files.begin(), p.files.end());
    return p;
}

nlohmann::json Report() {
    return {{"on", On()},
            {"kept", c_recorded.load()},
            {"dropped_translation_failed_or_stage_not_kept", c_not_taken.load()},
            {"dropped_no_folder", c_no_folder.load()},
            {"dropped_recording_broken", c_broken.load()},
            {"layout_id", fmt::format("{:016x}", ShaderFields::LayoutId())}};
}

} // namespace Core::Vkb::ShaderRecipe
