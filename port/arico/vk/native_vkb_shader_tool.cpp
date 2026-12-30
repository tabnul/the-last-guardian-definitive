// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/guest_memory.h"
#include "arico/vk/native_vkb_shader_tool.h"
#include "arico/device/table_walk.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <xxhash.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "base/log.h"
#include "base/game.h"
#include "arico/diag/frame_costs.h"
#include "arico/diag/switch_reader.h"
#include "arico/vk/native_vkb_shader_recipe.h"
#include "arico/vk/native_vkb_shader_tool_wire.h"
#include "arico/device/stage_program.h"

namespace Core::Vkb::ShaderTool {
namespace {

constexpr u32 LimitSeconds = 30; ///< one shader; the slowest known takes a few seconds. Longer: the tool hangs
constexpr u32 StartsInVain = 3;  ///< starts in a row without one answer: the tool does not work here, no more starts

std::atomic<u64> c_built{0}, c_failed{0}, c_starts{0}, c_ns{0}, c_ns_max{0};

/// The running tool. Everything here is under `mutex`: one shader at a time.
struct Helper {
    std::mutex mutex;
    int to = -1, from = -1;
    u32 in_vain = 0;
    std::string gave_up; ///< not empty: no more starts, with the reason
#ifdef _WIN32
    HANDLE process = nullptr;
#else
    pid_t process = 0;
#endif
};
Helper& H() {
    static Helper helper;
    return helper;
}

void Kill(Helper& h) { // the caller's reads then end
#ifdef _WIN32
    TerminateProcess(h.process, 1);
#else
    kill(h.process, SIGKILL);
#endif
}

void Close(Helper& h) {
    if (h.to < 0) {
        return;
    }
#ifdef _WIN32
    _close(h.to);
    _close(h.from);
    TerminateProcess(h.process, 1); // its stream is broken or ended: nothing more comes from it
    CloseHandle(h.process);
    h.process = nullptr;
#else
    close(h.to); // the same socket as `from`
    kill(h.process, SIGKILL);
    while (waitpid(h.process, nullptr, 0) < 0 && errno == EINTR) {
    }
    h.process = 0;
#endif
    h.to = h.from = -1;
}

/// Starts the tool on the store's folder; the reason it could not in `why`
bool Start(Helper& h, std::string& why) {
    const auto utf8 = [](const std::filesystem::path& path) {
        const auto text = path.u8string();
        return std::string{text.begin(), text.end()};
    };
    const auto recipes = ShaderRecipe::On() ? ShaderRecipe::Folder() : std::filesystem::path{};
    std::vector<std::string> args{utf8(Program()), "--key", SourceKey(), utf8(ShaderStore::EngineModule()), utf8(ShaderStore::Folder()), "--serve"};
    if (!recipes.empty()) {
        args.push_back(utf8(recipes));
    }
    std::fflush(stdout);
#ifdef _WIN32
    std::wstring command;
    for (const auto& arg : args) {
        command += (command.empty() ? L"\"" : L" \"") + std::filesystem::u8path(arg).wstring() + L"\"";
    }
    const std::scoped_lock lock{StartMutex()};
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE tool_in = nullptr, game_out = nullptr, game_in = nullptr, tool_out = nullptr;
    if (!CreatePipe(&tool_in, &game_out, &inherit, 1 << 20)) {
        why = fmt::format("no pipe (error {})", GetLastError());
        return false;
    }
    if (!CreatePipe(&game_in, &tool_out, &inherit, 1 << 20)) {
        why = fmt::format("no pipe (error {})", GetLastError());
        CloseHandle(tool_in);
        CloseHandle(game_out);
        return false;
    }
    SetHandleInformation(game_out, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(game_in, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = tool_in;
    si.hStdOutput = tool_out;
    si.hStdError = GetStdHandle(STD_OUTPUT_HANDLE); // what it prints goes where the game's own lines go
    PROCESS_INFORMATION pi{};
    const bool started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    const DWORD error = GetLastError();
    CloseHandle(tool_in);
    CloseHandle(tool_out);
    if (!started) {
        CloseHandle(game_in);
        CloseHandle(game_out);
        why = fmt::format("{} could not be started (error {})", args[0], error);
        return false;
    }
    EndWithGame(pi.hProcess); // without the job it still ends: its input closes with the game
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    h.process = pi.hProcess;
    h.to = _open_osfhandle(reinterpret_cast<intptr_t>(game_out), _O_BINARY);
    h.from = _open_osfhandle(reinterpret_cast<intptr_t>(game_in), _O_BINARY);
#else
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) {
        why = fmt::format("no socket pair (error {})", errno);
        return false;
    }
    std::vector<char*> argv;
    for (auto& arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    // as the pre-build's processes: posix_spawn, in a process group of its own. It ends when its end of the socket closes with the game
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, 1, 2); // what it prints goes where the game's own lines go
    posix_spawn_file_actions_adddup2(&files, ends[1], 0);
    posix_spawn_file_actions_adddup2(&files, ends[1], 1);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    const int spawned = posix_spawn(&h.process, argv[0], &files, &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&files);
    close(ends[1]);
    if (spawned != 0) {
        close(ends[0]);
        why = fmt::format("{} could not be started (error {})", args[0], spawned);
        return false;
    }
    h.to = h.from = ends[0];
#endif
    c_starts.fetch_add(1, std::memory_order_relaxed);
    return true;
}

/// Guest memory for the tool's translation, from `ask.address` as far as it can be read (pages in turn, up to ask.most); empty when the least
/// is not there. Read through the system, which refuses an address that is not there instead of stopping the game.
std::vector<u8> ReadGuest(const Wire::MemoryAsk& ask) {
    constexpr u64 Page = 0x1000;
    std::vector<u8> bytes;
    while (bytes.size() < ask.most) {
        const u64 at = ask.address + bytes.size();
        const u64 size = std::min(ask.most - bytes.size(), Page - at % Page);
        const size_t have = bytes.size();
        bytes.resize(have + size);
#ifdef _WIN32
        SIZE_T done = 0;
        bool read = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(at), bytes.data() + have, size, &done) && done == size;
#else
        const iovec to{bytes.data() + have, size}, from{reinterpret_cast<void*>(at), size};
        bool read = process_vm_readv(getpid(), &to, 1, &from, 1, 0) == static_cast<ssize_t>(size);
#endif
        // the game's own page, closed until the GPU's results are back: the touch brings them. Or our arena, which the game's memory map does not know (the fetch
        // shaders lie there): the rule of the translator in the game
        if (!read && (IsOwnArena(at, size) || Base::IsGameMemory(at, size))) {
            std::memcpy(bytes.data() + have, reinterpret_cast<const void*>(at), size);
            read = true;
        }
        if (!read) {
            bytes.resize(have);
            break;
        }
    }
    if (bytes.size() < ask.least) {
        bytes.clear();
    }
    return bytes;
}

/// The walk of the resource tables with the walker the tool's translation made, as the game does it for a stage from the store
std::vector<u32> Walk(const Wire::FlatAsk& ask, std::span<const u8> code) {
    static std::unordered_map<u64, Core::Program::TableWalk::Function> walkers; // (under the helper's mutex) a translation asks for the same walk several times
    std::vector<u32> flat(std::max<size_t>(ask.words, std::size(ask.user_data)));
    std::memcpy(flat.data(), ask.user_data, sizeof(ask.user_data));
    auto [it, fresh] = walkers.try_emplace(XXH3_64bits(code.data(), code.size()), nullptr);
    if (fresh) {
        it->second = Core::Program::TableWalk::Keep(code);
    }
    if (it->second != nullptr) {
        it->second(ask.user_data, flat.data());
    }
    flat.resize(ask.words);
    return flat;
}

/// Stops the tool when one shader takes longer than the limit
class Watchdog {
public:
    explicit Watchdog(Helper& h) : thread_{[this, &h] {
        std::unique_lock lock{mutex_};
        if (!done_.wait_for(lock, std::chrono::seconds{LimitSeconds}, [this] { return ended_; })) {
            fired_ = true;
            Kill(h);
        }
    }} {}
    ~Watchdog() {
        Stop();
    }
    /// True: it had to stop the tool
    bool Stop() {
        {
            const std::scoped_lock lock{mutex_};
            ended_ = true;
        }
        done_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
        return fired_;
    }

private:
    std::mutex mutex_;
    std::condition_variable done_;
    bool ended_ = false, fired_ = false;
    std::thread thread_;
};

/// One shader by the running tool (started when there is none). True: it is in the store's folder; `text`: its file, or the reason.
bool Ask(Helper& h, const std::vector<u8>& recipe, std::string& text) {
    if (h.to < 0) {
        if (!h.gave_up.empty()) {
            text = h.gave_up;
            return false;
        }
        const bool started = Start(h, text);
        if (++h.in_vain >= StartsInVain) {
            h.gave_up = fmt::format("the tool was started {} times without one answer", h.in_vain);
        }
        if (!started) {
            return false;
        }
    }
    Watchdog watchdog{h};
    bool alive = Wire::Send(h.to, Wire::Kind::Build, std::span<const u8>{recipe});
    while (alive) {
        Wire::Message message;
        alive = Wire::Receive(h.from, message);
        if (!alive) {
            break;
        }
        if (message.kind == Wire::Kind::Memory && message.bytes.size() == sizeof(Wire::MemoryAsk)) {
            Wire::MemoryAsk ask;
            std::memcpy(&ask, message.bytes.data(), sizeof(ask));
            alive = ask.most <= Wire::Detail::Largest / 2 && Wire::Send(h.to, Wire::Kind::Answer, std::span<const u8>{ReadGuest(ask)});
        } else if (message.kind == Wire::Kind::Flat && message.bytes.size() > sizeof(Wire::FlatAsk)) {
            Wire::FlatAsk ask;
            std::memcpy(&ask, message.bytes.data(), sizeof(ask));
            const auto flat = Walk(ask, std::span<const u8>{message.bytes}.subspan(sizeof(ask)));
            alive = Wire::Send(h.to, Wire::Kind::Answer, std::span<const u8>{reinterpret_cast<const u8*>(flat.data()), flat.size() * sizeof(u32)});
        } else if (message.kind == Wire::Kind::Done && !message.bytes.empty()) {
            text.assign(message.bytes.begin() + 1, message.bytes.end());
            const auto result = static_cast<Wire::Result>(message.bytes[0]);
            if (watchdog.Stop() || result == Wire::Result::FailedAndEnds) { // (stopped in the last moment: it is gone too)
                Close(h);
            }
            h.in_vain = 0; // it works, whatever became of this shader
            h.gave_up.clear();
            return result == Wire::Result::Built;
        } else {
            alive = false; // not a message of this build
        }
    }
    text = watchdog.Stop() ? fmt::format("no answer for {} s, stopped", LimitSeconds) : "the tool ended";
    Close(h);
    return false;
}

} // namespace

bool On() {
    static const bool on = [] {
        std::error_code ec;
        if (std::filesystem::is_regular_file(Program(), ec)) {
            return true;
        }
        const auto file = Program().string();
        std::printf("Shader tool (new engine): %s is not there; %s\n", file.c_str(),
                    "only it can translate shaders, so those the store lacks are missing from the picture");
        LOG_ERROR(Render_Vulkan, "vkb shader tool: {} is not there", file);
        return false;
    }();
    return on;
}

std::filesystem::path Program() {
#ifdef _WIN32
    return ShaderStore::EngineModule().parent_path() / "tlg-shader-build.exe";
#else
    return ShaderStore::EngineModule().parent_path() / "tlg-shader-build";
#endif
}

const char* SourceKey() {
    return TLG_TRANSLATOR_KEY;
}

bool Fetch(const ShaderStore::Inputs& in, u32 local_x, ShaderStore::Translation& out) {
    const u32 stage = static_cast<u32>(in.runtime.sw_stage);
    const auto failed = [&](const std::string& why) {
        c_failed.fetch_add(1, std::memory_order_relaxed);
        LOG_ERROR(Render_Vulkan, "vkb shader miss: program {:#x} (stage {}) not built by the shader tool: {}", in.params.hash, stage, why);
        return false;
    };
    if (ShaderStore::Folder().empty()) {
        return failed("the shader store is not on disk");
    }
    const FrameCosts::Timer timer{FrameCosts::Kind::ShaderBuild};
    const auto t0 = std::chrono::steady_clock::now();
    const auto* code = reinterpret_cast<const u8*>(in.params.code.data());
    const auto recipe = ShaderRecipe::Encode(in, {}, local_x, {{in.params.Base(), std::vector<u8>{code, code + in.params.code.size_bytes()}}});
    std::string text;
    {
        Helper& h = H();
        const std::scoped_lock lock{h.mutex};
        if (!Ask(h, recipe, text)) {
            return failed(text);
        }
    }
    bool found = false;
    for (u32 tries = 0; tries < 10 && !found; ++tries) { // a thread that looks up the same program may be reading the new file: it is there in a moment
        if (tries != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        ShaderStore::Rescan();
        found = ShaderStore::Find(in, out);
    }
    if (!found) { // what the translation read changed meanwhile
        return failed(fmt::format("{} does not fit the draw's resources any more", text));
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    c_built.fetch_add(1, std::memory_order_relaxed);
    c_ns.fetch_add(ns, std::memory_order_relaxed);
    for (u64 most = c_ns_max.load(); ns > most && !c_ns_max.compare_exchange_weak(most, ns);) {
    }
    LOG_WARNING(Render_Vulkan, "vkb shader miss: program {:#x} (stage {}) built by the shader tool: {}, the frame waited {:.1f} ms", in.params.hash, stage, text,
                static_cast<double>(ns) / 1e6);
    return true;
}

bool EndWithGame([[maybe_unused]] void* process) {
#ifdef _WIN32
    // the game's job object: its processes end with the game (the job closes with the game's last handle)
    static const HANDLE job = [] {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (h == nullptr || !SetInformationJobObject(h, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            std::printf("Shader build (new engine): no job object (error %lu): build processes may outlive the game\n", GetLastError());
            return HANDLE{nullptr};
        }
        return h;
    }();
    if (job == nullptr) {
        return false;
    }
    if (!AssignProcessToJobObject(job, process)) {
        std::printf("Shader build (new engine): a build process is not in the game's job object (error %lu): it may outlive the game\n", GetLastError());
        return false;
    }
#endif
    return true;
}

std::mutex& StartMutex() {
    static std::mutex mutex;
    return mutex;
}

nlohmann::json Report() {
    const u64 built = c_built.load();
    return {{"on", On()},
            {"misses_built", built},
            {"misses_failed", c_failed.load()},
            {"tool_starts", c_starts.load()},
            {"wait_ms_mean", built ? static_cast<double>(c_ns.load()) / 1e6 / static_cast<double>(built) : 0.0},
            {"wait_ms_max", static_cast<double>(c_ns_max.load()) / 1e6}};
}

} // namespace Core::Vkb::ShaderTool
