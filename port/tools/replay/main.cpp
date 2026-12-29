// SPDX-License-Identifier: GPL-2.0-or-later
// tlg-replay: plays one recorded frame (TLG_TRACE_FRAME) on the game's own device layer, without the game, and writes the picture. How to use it: README.md.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

#include "arico/device/device.h"
#include "tools/replay/replay_card.h"
#include "tools/replay/replay_crash.h"
#include "tools/replay/replay_frame.h"

namespace {

enum Exit { Done = 0, Failed = 1, BadUse = 2, Differs = 3, NoCard = 77 };

int Usage() {
    std::fputs("tlg-replay <trace> <picture.png> [--recorded <picture.png>] [--tolerance <levels>] [--card <number>] [--verbose]\n"
               "    plays the recorded frame and writes its picture; compares it with the one the game made\n"
               "    recorded with anti-aliasing: also compares the picture just before it; the replay takes what comes out of it from the file\n"
               "    --recorded   also writes the picture the game made\n"
               "    --tolerance  how much a colour (0 to 255) may differ, 0 when not given\n"
               "    --card       the graphics card by its number, the one the game would take when not given\n"
               "    --verbose    a line on stderr for every block of the file before it is played\n"
               "tlg-replay --info <trace>\n"
               "    what is in the file; needs no graphics card\n"
               "ends with 0: done, the pictures are the same; 1: an error; 2: wrong use; 3: the pictures differ; 77: no graphics card it can run on\n",
               stderr);
    return BadUse;
}

std::vector<std::string> Arguments(int argc, char** argv) {
#ifdef _WIN32 // UTF-8, whatever the code page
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

std::filesystem::path Path(const std::string& text) { return {reinterpret_cast<const char8_t*>(text.c_str())}; }

bool Number(const std::string& text, int& out) {
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    out = static_cast<int>(value);
    return !text.empty() && *end == '\0' && value >= 0 && value < 1000;
}

/// Before the first switch is read
void SetSwitch(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value); // (an empty value takes it away)
#else
    *value != '\0' ? setenv(name, value, 1) : unsetenv(name);
#endif
}

/// Without taking Vulkan down: the draw path's threads run to the end of the process, as in the game
[[noreturn]] void Leave(int code) {
    std::fflush(nullptr);
    std::_Exit(code);
}

int Fail(const std::string& error) {
    std::fprintf(stderr, "tlg-replay: %s\n", error.c_str());
    return Failed;
}

/// Says whether they are the same; `what`: which point of the frame they are of
bool Same(const char* what, const Core::Replay::Picture& here, const Core::Replay::Picture& game, int tolerance) {
    const Core::Replay::Difference d = Core::Replay::Compare(here, game, static_cast<unsigned>(tolerance));
    if (d.pixels == 0) {
        std::printf("%s: the same as in the game (largest difference of a colour: %u of 255)\n", what, d.largest);
        return true;
    }
    std::printf("%s: NOT the same as in the game: %llu of %llu pixels differ by more than %d; the largest difference is %u of 255, at %u, %u\n", what,
                static_cast<unsigned long long>(d.pixels), static_cast<unsigned long long>(here.width) * here.height, tolerance, d.largest, d.x, d.y);
    return false;
}

int Info(const std::string& path) {
    Core::Trace::File file;
    std::string error;
    if (!Core::Trace::ReadFile(path, file, error)) {
        return Fail(error);
    }
    std::map<Core::Trace::Block, std::pair<unsigned long long, unsigned long long>> kinds;
    for (const Core::Trace::BlockView& block : file.blocks) {
        ++kinds[block.kind].first;
        kinds[block.kind].second += block.bytes.size();
        if (block.kind == Core::Trace::Block::Info) {
            std::fwrite(block.bytes.data(), 1, block.bytes.size(), stdout);
        }
    }
    for (const auto& [kind, sum] : kinds) {
        std::printf("%-9s %8llu blocks %14llu bytes\n", Core::Trace::Name(kind), sum.first, sum.second);
    }
    return Done;
}

} // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args = Arguments(argc, argv);
    if (args.size() == 2 && args[0] == "--info") {
        return Info(args[1]);
    }
    if (args.size() < 2 || args[0].starts_with("--")) {
        return Usage();
    }
    std::string recorded_path;
    int tolerance = 0, card = -1;
    bool verbose = false;
    for (size_t i = 2; i < args.size(); i += 2) {
        const bool more = i + 1 < args.size();
        if (args[i] == "--verbose") {
            verbose = true;
            --i; // (it has no value)
            continue;
        }
        if (more && args[i] == "--recorded") {
            recorded_path = args[i + 1];
        } else if (!(more && args[i] == "--tolerance" && Number(args[i + 1], tolerance)) && !(more && args[i] == "--card" && Number(args[i + 1], card))) {
            return Usage();
        }
    }
    SetSwitch("TLG_VKB_AA", "off");
    SetSwitch("TLG_TRACE_FRAME", "");

    Core::Replay::Crash::Catch();
    std::string error;
    Core::Trace::File file;
    if (!Core::Trace::ReadFile(args[0], file, error)) {
        return Fail(error);
    }
    Core::Replay::Frame frame{file, Core::Device::Current()};
    frame.verbose = verbose;
    if (!frame.Prepare(error)) {
        return Fail(error);
    }
    Core::Replay::Crash::At("opening the graphics card");
    if (!Core::Replay::HasCard(error)) {
        std::fprintf(stderr, "tlg-replay: %s\n", error.c_str());
        return NoCard;
    }
    if (!Core::Replay::OpenCard(card, error) || !frame.Play(error) || !Core::Replay::WritePng(Path(args[1]), frame.picture, error) ||
        (!recorded_path.empty() && frame.has_recorded && !Core::Replay::WritePng(Path(recorded_path), frame.recorded, error))) {
        Leave(Fail(error));
    }
    std::printf("%s\n", frame.summary.c_str());
    for (const std::string& warning : frame.warnings) {
        std::printf("warning: %s\n", warning.c_str());
    }
    std::printf("picture: %s (%u x %u)\n", args[1].c_str(), frame.picture.width, frame.picture.height);
    bool same = true;
    for (const Core::Replay::Frame::Scene& scene : frame.scenes) {
        same &= Same("picture before anti-aliasing", scene.here, scene.game, tolerance);
        if (scene.unequal != 0) {
            std::printf("    (%llu of its pixels are not the same to the last bit)\n", static_cast<unsigned long long>(scene.unequal));
        }
    }
    if (!frame.has_recorded) {
        Leave(same ? Done : Differs);
    }
    if (Core::Replay::OneColour(frame.recorded)) {
        std::printf("warning: the game's picture is one single colour (faded out, or loading): that both are the same proves little; record another frame\n");
    }
    same &= Same(frame.scenes.empty() ? "finished picture" : "finished picture (what came out of the anti-aliasing is taken from the file)", frame.picture, frame.recorded, tolerance);
    Leave(same ? Done : Differs);
}
