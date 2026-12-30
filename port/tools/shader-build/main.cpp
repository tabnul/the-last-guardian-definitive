// SPDX-License-Identifier: GPL-2.0-or-later
// tlg-shader-build: Arico's shader translator as a program of its own. It fills a shader store folder of the game
// (arico/vk/native_vkb_shader_store.h, <user>/cache/<serial>-vkb-shaders/<id>) with the engine's own code, in the store's own format.
//
// The first argument is the file of the game's engine module (tlg-probe.exe; Linux: libtlggpu.so): it names the build in the folder's id, so
// a folder of another build is refused. It runs with the game's environment (the translator's switches are part of the id too). No graphics
// device is used, no window is opened.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "arico/vk/native_vkb_shader_recipe.h"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

int Usage() {
    std::fputs("tlg-shader-build [--key <key>] <engine module> <store folder> <what>\n"
               "  <recipe folder>                          every recorded recipe the store lacks\n"
               "  --recipes <recipe folder> <part> <parts> the same, one part of the work\n"
               "  --recipe <file.vkr>                      one shader\n"
               "  --list <list> <game folder> [<part> <parts>]  the shader list\n"
               "  --serve [<recipe folder>]                the shaders a running game asks for (the game starts it so)\n"
               "--key: refuse the work when this program's translator is not the one the key names\n",
               stderr);
    return 2;
}

unsigned Number(const std::string& text) {
    return static_cast<unsigned>(std::strtoul(text.c_str(), nullptr, 10));
}

std::vector<std::string> Arguments(int argc, char** argv) {
#ifdef _WIN32 // UTF-8, whatever the code page: folder names of players
    (void)argc;
    (void)argv;
    int count = 0;
    wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &count);
    std::vector<std::string> args;
    for (int i = 1; i < count; ++i) {
        std::string arg(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, arg.data(), static_cast<int>(arg.size()), nullptr, nullptr);
        arg.pop_back(); // the terminator
        args.push_back(std::move(arg));
    }
    LocalFree(wide);
    return args;
#else
    return {argv + 1, argv + argc};
#endif
}

} // namespace

int main(int argc, char** argv) {
    namespace Recipe = Core::Vkb::ShaderRecipe;
    std::vector<std::string> args = Arguments(argc, argv);
    if (args.size() > 2 && args[0] == "--key") {
        if (args[1] != Recipe::TranslatorKey()) {
            std::fprintf(stderr, "tlg-shader-build: refused: the game was built with another shader translator (%s) than this program (%s)\n", args[1].c_str(),
                         Recipe::TranslatorKey());
            return 2;
        }
        args.erase(args.begin(), args.begin() + 2);
    }
    if (args.size() < 3) {
        return Usage();
    }
    const auto path = [&](size_t i) { return std::filesystem::u8path(args[i]); };
    std::error_code ec;
    const auto module = std::filesystem::absolute(path(0), ec);
    if (ec || !std::filesystem::is_regular_file(module, ec)) {
        std::fprintf(stderr, "tlg-shader-build: %s is not a file\n", args[0].c_str());
        return 2;
    }
    Core::Vkb::ShaderStore::SetEngineModule(module);
    const std::string& what = args[2];
    if (args.size() == 3 && !what.starts_with("--")) {
        return Recipe::BuildStore(path(1), path(2), 0, 1);
    }
    if ((args.size() == 3 || args.size() == 4) && what == "--serve") {
        return Recipe::Serve(path(1), args.size() == 4 ? path(3) : std::filesystem::path{});
    }
    if (args.size() == 6 && what == "--recipes") {
        return Recipe::BuildStore(path(1), path(3), Number(args[4]), Number(args[5]));
    }
    if (args.size() == 4 && what == "--recipe") {
        return Recipe::BuildRecipe(path(1), path(3));
    }
    if (args.size() == 5 && what == "--list") {
        return Recipe::BuildList(path(1), path(3), path(4), 0, 1);
    }
    if (args.size() == 7 && what == "--list") {
        return Recipe::BuildList(path(1), path(3), path(4), Number(args[5]), Number(args[6]));
    }
    return Usage();
}
