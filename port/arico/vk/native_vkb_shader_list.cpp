// SPDX-License-Identifier: GPL-2.0-or-later
// Arico Engine's shader list, the Classic Engine's list converted (see the header)

#include "arico/vk/native_vkb_shader_list.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string_view>
#include <type_traits>
#include <fmt/format.h>
#include <xxhash.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "arico/device/stage_rate_rules.h"
#include "arico/diag/switch_reader.h"
#include "arico/vk/native_vkb_list_file.h"
#include "arico/vk/native_vkb_shader_fields.h"

extern "C" int runtime_file_translate(const char* guest, char* out, size_t size);

namespace Core::Vkb::ShaderList {
namespace {

std::vector<u8> ReadAll(const std::filesystem::path& path) {
    std::ifstream f{path, std::ios::binary};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::filesystem::path ExecutableDir() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return n ? std::filesystem::path{std::wstring{exe, n}}.parent_path() : std::filesystem::path{};
#else
    std::error_code error;
    return std::filesystem::read_symlink("/proc/self/exe", error).parent_path();
#endif
}

/// A member's name in a field list, with its place among the members of that name ("in.param_index#3": the fourth input's)
struct Names {
    std::map<std::string, u32, std::less<>> seen;
    std::string Next(std::string_view name) {
        auto it = seen.try_emplace(std::string{name}, 0).first;
        return fmt::format("{}#{}", name, it->second++);
    }
};

/// Arico Engine's members, set from the normal entry's by name, or by the rules of the header
struct Assign {
    static constexpr bool AllVariants = false;
    const std::map<std::string, u64>& normal;
    Names names;
    std::set<std::string> used; ///< the normal members taken
    u32 fixed_dx10_clamp = 0, fixed_depth_before_shader = 0;
    std::string failed; ///< the first member without a value or whose value does not fit
    u64 Normal(const std::string& key) const {
        const auto it = normal.find(key);
        return it == normal.end() ? 0 : it->second;
    }
    template <typename Get, typename Set>
    void Field(std::string_view name, Get, Set set) {
        const std::string key = names.Next(name);
        u64 v = 0;
        if (name == "r.props.dx10_clamp") {
            v = FixedDx10Clamp;
            ++fixed_dx10_clamp;
        } else if (name == "fs.depth_before_shader") {
            v = FixedDepthBeforeShader;
            ++fixed_depth_before_shader;
        } else if (name == "r.props.reserved" || name == "b.indexed") {
            v = 0;
        } else if (name == "vs.is_indirect") {
            v = Normal("vs.vertex_sgpr_offset#0") != 0 || Normal("vs.instance_sgpr_offset#0") != 0;
        } else if (const auto it = normal.find(key); it != normal.end()) {
            v = it->second;
            used.insert(key);
        } else {
            if (failed.empty()) {
                failed = fmt::format("Arico Engine's setting {} is not in the entry", key);
            }
            return;
        }
        if (!set(v) && failed.empty()) {
            failed = fmt::format("the value {} of {} does not fit Arico Engine's setting", v, key);
        }
    }
};

/// The normal members Arico Engine does not have and drops (the header)
constexpr std::string_view Dropped[] = {"b.user_data#0"};

/// The first normal member that was not taken and is not dropped: empty when there is none
std::string Leftover(const std::map<std::string, u64>& normal, const std::set<std::string>& used) {
    for (const auto& [key, value] : normal) {
        if (!used.contains(key) && std::ranges::find(Dropped, std::string_view{key}) == std::end(Dropped)) {
            return fmt::format("the entry's setting {} has no place in Arico Engine", key);
        }
    }
    return {};
}

} // namespace

std::filesystem::path Path() {
    if (const char* env = Core::Diag::Raw("TLG_VKB_SHADER_LIST"); env != nullptr && *env != '\0') {
        return std::strcmp(env, "0") == 0 ? std::filesystem::path{} : std::filesystem::u8path(env);
    }
    // The Classic Engine's list (ShaderList::Path): one list for every region. The US game (CUSA03627, 1.03) has the same shader archives and
    // eboot.bin as the European one (CUSA03745, 1.03) it was made from; for the other discs each entry's length and CRC-32 check what is read
    // from the player's files.
    const auto dir = ExecutableDir();
    for (const auto& candidate : {dir / "shader-list" / "shaders.tlgsl", dir.parent_path() / "shader-list" / "shaders.tlgsl"}) {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error)) {
            return candidate;
        }
    }
    return {};
}

u64 FileId(const std::filesystem::path& path) {
    const auto bytes = ReadAll(path);
    return bytes.empty() ? 0 : XXH3_64bits_withSeed(bytes.data(), bytes.size(), bytes.size());
}

std::optional<Stage> Convert(const ListFile::Entry& e, std::string& why) {
    if (e.hw_stage > static_cast<u32>(Core::Program::HwStage::Compute) || e.sw_stage >= Core::Program::MaxStageTypes) {
        why = "names a stage Arico Engine does not know";
        return std::nullopt;
    }
    if (e.hw_stage == static_cast<u32>(Core::Program::HwStage::Geometry) || !e.vs_copy.empty()) {
        why = "is a geometry stage (Arico Engine has none)";
        return std::nullopt;
    }
    // the entry's members by name, as the list's field lists name them (the stage's variants only)
    const auto normal = ListFile::NamedFields(e);
    if (normal.empty() || e.user_data.size() != Core::Program::ShaderParams::NumShaderUserData || e.length == 0 || e.length % 4 != 0) {
        why = "is damaged (sizes)";
        return std::nullopt;
    }
    Stage s;
    s.hw_stage = static_cast<Core::Program::HwStage>(e.hw_stage);
    s.sw_stage = static_cast<Core::Program::SwStage>(e.sw_stage);
    s.kind = s.hw_stage == Core::Program::HwStage::Compute ? 1 : 0;
    s.pgm_hash = e.pgm_hash;
    s.pgm_base = e.pgm_base;
    s.code_words = e.length / 4;
    std::memcpy(s.user_data.data(), e.user_data.data(), sizeof(s.user_data));
    s.flat = e.flat;
    s.regions = e.regions;
    s.runtime = ShaderFields::ZeroRuntime();
    std::memset(static_cast<void*>(&s.start), 0, sizeof(s.start));
    Assign assign{.normal = normal};
    ShaderFields::RuntimeFields(assign, s.runtime);
    ShaderFields::BindingsFields(assign, s.start);
    if (!assign.failed.empty()) {
        why = assign.failed;
        return std::nullopt;
    }
    if (auto left = Leftover(normal, assign.used); !left.empty()) {
        why = std::move(left);
        return std::nullopt;
    }
    if (s.runtime.hw_stage != s.hw_stage || s.runtime.sw_stage != s.sw_stage) {
        why = "names other stages in its runtime info";
        return std::nullopt;
    }
    s.fixed_dx10_clamp = assign.fixed_dx10_clamp != 0;
    s.fixed_depth_before_shader = assign.fixed_depth_before_shader != 0;
    if (s.kind == 1) { // Arico Engine's compute rule: the salt and the local size are the workgroup's size x (native_vkb_compute.cpp)
        s.salt = s.runtime.hw.cs.workgroup_size[0];
        if (const auto* rate = Core::Program::RateRules::Find(s.pgm_hash); rate != nullptr && Core::Program::RateRules::SwitchedOn(rate->kind)) {
            s.salt = Core::Program::RateRules::TaggedSalt(s.salt);
        }
        s.local_x = s.runtime.hw.cs.workgroup_size[0];
    }
    if (e.fetch) {
        auto& fetch = s.fetch.emplace();
        fetch.size = e.fetch->size;
        fetch.vertex_offset_sgpr = e.fetch->vertex_offset_sgpr;
        fetch.instance_offset_sgpr = e.fetch->instance_offset_sgpr;
        for (const auto& a : e.fetch->attributes) { // without `semantic`, which Arico Engine's layout does not have
            fetch.attributes.push_back({.dest_vgpr = a.dest_vgpr,
                                        .num_elements = a.num_elements,
                                        .sgpr_base = a.sgpr_base,
                                        .dword_offset = a.dword_offset,
                                        .instance_data = a.instance_data,
                                        .inst_offset = a.inst_offset,
                                        .data_format = a.data_format,
                                        .num_format = a.num_format});
        }
    }
    return s;
}

std::filesystem::path HostGameDir() {
    char host[4096];
    if (runtime_file_translate("/app0/eboot.bin", host, sizeof(host)) != 0) {
        return {};
    }
    return std::filesystem::u8path(host).parent_path();
}

} // namespace Core::Vkb::ShaderList
