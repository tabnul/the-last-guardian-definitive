// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: a shader the store lacks (native_vkb_shader_tool.h). The game's side asks the real tlg-shader-build, which reads the program's resource
// table out of this process, writes the stage into the store's folder and keeps its recipe; then the stage comes from the store.
//   shader-miss-test            the tool builds two variants of one shader; where the translator is linked, each is what it makes here
//   shader-miss-test no-tool    the tool is not there: the miss is refused at once, the process goes on
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "arico/vk/native_vkb_shader_recipe.h"
#include "arico/vk/native_vkb_shader_store.h"
#include "arico/vk/native_vkb_shader_tool.h"
#include "arico/device/write_window.h"
#include "tools/shader-build/shader_recompiler/backend/spirv/emit_spirv.h"
#include "tools/shader-build/shader_recompiler/recompiler.h"

#undef NDEBUG
#include <cassert>

namespace {
namespace Store = Core::Vkb::ShaderStore;
namespace Tool = Core::Vkb::ShaderTool;

constexpr u64 Guest = 0x2000000000; // the program, and its resource table one page on

void SetSwitch(const char* name, const std::string& value) {
#ifdef _WIN32
    assert(_putenv_s(name, value.c_str()) == 0);
#else
    assert(setenv(name, value.c_str(), 1) == 0);
#endif
}

void MapGuest() {
#ifdef _WIN32
    void* at = VirtualAlloc(reinterpret_cast<void*>(Guest), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* at = mmap(reinterpret_cast<void*>(Guest), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
#endif
    assert(at == reinterpret_cast<void*>(Guest));
}

size_t FilesIn(const std::filesystem::path& folder, const char* extension) {
    size_t files = 0;
    std::error_code ec;
    for (const auto& item : std::filesystem::directory_iterator{folder, ec}) {
        files += item.path().extension() == extension;
    }
    return files;
}

int RunTool(const std::string& arguments) {
    std::string command = "\"" + Tool::Program().string() + "\" " + arguments;
    std::fflush(stdout);
#ifdef _WIN32 // started as the game starts it, without cmd and a console window in between
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD result = 0;
    GetExitCodeProcess(pi.hProcess, &result);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::printf("the shader tool ended with %lx\n", result);
    return static_cast<int>(result);
#else
    const int result = std::system(command.c_str());
    return WIFEXITED(result) ? WEXITSTATUS(result) : -1;
#endif
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _set_error_mode(_OUT_TO_STDERR);
#endif
    const bool no_tool = argc > 1 && std::strcmp(argv[1], "no-tool") == 0;
    const auto folder = std::filesystem::temp_directory_path() / (no_tool ? "tlg-shader-miss-test-no-tool" : "tlg-shader-miss-test");
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    SetSwitch("TLG_GPU_USER_DIR", folder.string());
    SetSwitch("TLG_VKB_SHADER_RECIPES", "1");
    if (no_tool) { // an engine module with no tool next to it
        std::ofstream{folder / "engine.bin"} << "engine";
        Store::SetEngineModule(folder / "engine.bin");
    }

    // s_load_dwordx4 s[4:7], s[0:1], 0; v_mov_b32 v1, 7; buffer_store_dword v1, v0, s[4:7], 0 idxen; s_endpgm
    constexpr std::array<u32, 5> Program{0xC0820100, 0x7E020287, 0xE0702000, 0x80010100, 0xBF810000};
    MapGuest();
    auto* code = reinterpret_cast<u32*>(Guest);
    std::memcpy(code, Program.data(), sizeof(Program));
    auto* table = reinterpret_cast<u32*>(Guest + 0x1000);
    const u64 target = Guest + 0x2000;
    const auto set_stride = [&](u32 stride) {
        table[0] = static_cast<u32>(target);
        table[1] = static_cast<u32>(target >> 32) | stride << 16;
        table[2] = 64;
        table[3] = 0x27FAC; // xyzw, one 32-bit float
    };
    std::array<u32, Core::Program::ShaderParams::NumShaderUserData> user_data{};
    user_data[0] = static_cast<u32>(Guest + 0x1000);
    user_data[1] = static_cast<u32>((Guest + 0x1000) >> 32);

    Core::Program::Options profile{};
    profile.supported_spirv = 0x00010600;
    profile.subgroup_size = 32;
    profile.support_int64 = true;
    Store::Open(profile);
    assert(!Store::Folder().empty());

    Core::Program::RuntimeInfo runtime{};
    runtime.Initialize(Core::Program::HwStage::Compute, Core::Program::SwStage::Compute);
    runtime.props.num_user_data = 2;
    runtime.props.num_allocated_vgprs = 4;
    runtime.hw.cs.workgroup_size = {8, 1, 1};
    const Core::Program::ShaderParams params{.user_data = user_data, .code = {code, Program.size()}, .hash = 0x5ade};
    const Store::Inputs in{.params = params, .runtime = runtime, .start = {}, .salt = 8};
    set_stride(4);

    Store::Translation stored;
    assert(!Store::Find(in, stored));
    if (no_tool) {
        assert(!Tool::On());
        assert(!Tool::Fetch(in, 8, stored));
        assert(!Tool::Fetch(in, 8, stored));
        assert(Tool::Report()["misses_failed"] == 2);
        std::filesystem::remove_all(folder);
        std::printf("shader miss without the tool: ok\n");
        return 0;
    }

    assert(Tool::On());
    assert(Tool::Fetch(in, 8, stored));
    assert(!stored.spv.empty() && stored.info != nullptr);
    const auto recipes = Core::Vkb::ShaderRecipe::Folder();
    assert(FilesIn(recipes, ".vkr") == 1); // on the list for the next build of the engine
    Store::Translation again;
    assert(Store::Find(in, again) && again.spv == stored.spv);

    // the same program with a resource of another kind: another stage, by the same tool, which now has the first one's walker from the store
    set_stride(8);
    assert(!Store::Find(in, again));
    assert(Tool::Fetch(in, 8, again));
    assert(FilesIn(recipes, ".vkr") == 2);

    // another program, by the same running tool
    const Core::Program::ShaderParams other{.user_data = user_data, .code = {code + 4, 1}, .hash = 0xe4d};
    const Store::Inputs end_only{.params = other, .runtime = runtime, .start = {}, .salt = 8};
    assert(Tool::Fetch(end_only, 8, again));

    const auto report = Tool::Report();
    std::printf("%s\n", report.dump().c_str());
    assert(report["misses_built"] == 3 && report["misses_failed"] == 0 && report["tool_starts"] == 1);

    // a tool of another build refuses
    const std::string module = "\"" + Store::EngineModule().string() + "\" \"" + Store::Folder().string() + "\"";
    assert(RunTool("--key another " + module + " --serve") == 2);
    // the start's import from the recipes: into the same store, which has them all
    assert(RunTool("--key " + std::string{Tool::SourceKey()} + " " + module + " --recipes \"" + recipes.string() + "\" 0 1") == 0);
    // one shader from its recipe, into an emptied store
    std::filesystem::path recipe;
    for (const auto& item : std::filesystem::directory_iterator{recipes}) {
        recipe = item.path().extension() == ".vkr" ? item.path() : recipe;
    }
    std::vector<std::filesystem::path> stages;
    for (const auto& item : std::filesystem::directory_iterator{Store::Folder()}) {
        if (item.path().extension() == ".vst") {
            stages.push_back(item.path());
        }
    }
    assert(!stages.empty());
    for (const auto& stage : stages) {
        std::filesystem::remove(stage);
    }
    assert(RunTool("--key " + std::string{Tool::SourceKey()} + " " + module + " --recipe \"" + recipe.string() + "\"") == 0);
    assert(FilesIn(Store::Folder(), ".vst") == 1);

    std::printf("shader miss: ok\n");
    std::fflush(stdout);
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    return 0;
}
