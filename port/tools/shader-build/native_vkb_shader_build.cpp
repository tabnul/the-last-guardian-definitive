// SPDX-License-Identifier: GPL-2.0-or-later
// The build process that fills the shader store from recipes and from the shader list (native_vkb_shader_recipe.h: BuildStore, BuildList).
// It belongs to the shader translator (gpu/CMakeLists.txt, TRANSLATOR_SOURCES), which is only in tools/shader-build.

#include "arico/vk/native_vkb_shader_recipe.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <xxhash.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <csignal>
#include <unistd.h>
#endif

#include "base/log.h"
#include "base/game.h"
#include "base/folders.h"
#include "arico/diag/switch_reader.h"
#include "arico/vk/native_vkb_list_file.h"
#include "arico/vk/native_vkb_shader_fields.h"
#include "arico/vk/native_vkb_pipeline_warm.h"
#include "arico/vk/native_vkb_shader_list.h"
#include "arico/vk/native_vkb_shader_recipe_format.h"
#include "arico/vk/native_vkb_shader_tool_wire.h"
#include "tools/shader-build/native_vkb_write_window.h"
#include "tools/shader-build/shader_recompiler/backend/spirv/emit_spirv.h"
#include "tools/shader-build/shader_recompiler/frontend/fetch_shader.h"
#include "tools/shader-build/shader_recompiler/recompiler.h"

namespace Core::Vkb::ShaderRecipe {
namespace {

struct Reader {
    const u8* p;
    size_t left;
    bool ok = true;
    void Raw(void* dst, size_t n) {
        if (!ok || n > left) {
            ok = false;
            std::memset(dst, 0, n);
            return;
        }
        std::memcpy(dst, p, n);
        p += n;
        left -= n;
    }
    template <typename T>
    T Pod() {
        static_assert(std::is_trivially_copyable_v<T>);
        T v;
        Raw(&v, sizeof(T));
        return v;
    }
    std::vector<u8> Bytes() {
        const u64 n = Pod<u64>();
        if (!ok || n > left) {
            ok = false;
            return {};
        }
        std::vector<u8> v(p, p + n);
        p += n;
        left -= n;
        return v;
    }
};

// ---- the build process ----

struct Recipe {
    u32 kind{}; ///< 0 graphics, 1 compute
    VkbShader::HwStage hw_stage{};
    VkbShader::SwStage sw_stage{};
    u64 pgm_hash{};
    u64 pgm_base{};
    u64 code_words{};
    std::array<u32, VkbShader::ShaderParams::NumShaderUserData> user_data{};
    std::vector<u32> flat;
    VkbShader::RuntimeInfo runtime{};
    VkbShader::Backend::Bindings start{};
    u64 salt{};
    u32 local_x{};
    std::vector<std::pair<u64, std::vector<u8>>> regions;
    /// a shader list entry: the vertex input layout in place of the fetch shader's code (Core::Program::listed_layout)
    std::optional<VkbShader::Gcn::FetchShaderData> fetch;
};

/// A recipe file; nullopt with the reason in `why` when this build cannot read it
std::optional<Recipe> Parse(const std::vector<u8>& bytes, const char*& why) {
    if (bytes.size() < 8 + 24 || XXH3_64bits(bytes.data(), bytes.size() - 8) != [&] { u64 v; std::memcpy(&v, bytes.data() + bytes.size() - 8, 8); return v; }()) {
        why = "is damaged or cut";
        return std::nullopt;
    }
    Reader r{bytes.data(), bytes.size() - 8};
    const u32 magic = r.Pod<u32>(), version = r.Pod<u32>(), runtime_size = r.Pod<u32>(), bindings_size = r.Pod<u32>();
    const u64 layout = r.Pod<u64>();
    if (magic != Magic) {
        why = "is not a new-engine recipe";
        return std::nullopt;
    }
    if (version != Version) {
        why = "has a recipe version this build does not read";
        return std::nullopt;
    }
    if (runtime_size != sizeof(VkbShader::RuntimeInfo) || bindings_size != sizeof(VkbShader::Backend::Bindings) || layout != ShaderFields::LayoutId()) {
        why = "was made by a build that lays its runtime info or bindings out otherwise (layout id differs)";
        return std::nullopt;
    }
    Recipe rc;
    rc.kind = r.Pod<u32>();
    rc.hw_stage = static_cast<VkbShader::HwStage>(r.Pod<u32>());
    rc.sw_stage = static_cast<VkbShader::SwStage>(r.Pod<u32>());
    rc.pgm_hash = r.Pod<u64>();
    rc.pgm_base = r.Pod<u64>();
    rc.code_words = r.Pod<u64>();
    r.Raw(rc.user_data.data(), sizeof(rc.user_data));
    const std::vector<u8> flat = r.Bytes();
    rc.flat.resize(flat.size() / sizeof(u32));
    std::memcpy(rc.flat.data(), flat.data(), rc.flat.size() * sizeof(u32));
    r.Raw(&rc.runtime, sizeof(rc.runtime));
    r.Raw(&rc.start, sizeof(rc.start));
    rc.salt = r.Pod<u64>();
    rc.local_x = r.Pod<u32>();
    const u64 count = r.Pod<u64>();
    bool addresses_ok = true;
    for (u64 i = 0; r.ok && i < count; ++i) {
        const u64 address = r.Pod<u64>();
        rc.regions.emplace_back(address, r.Bytes());
        // a guest address: above the first 64 KB and below the 40-bit range the PS4's graphics chip addresses (no wrap-around)
        addresses_ok &= address >= 0x10000 && address < (u64{1} << 40) && rc.regions.back().second.size() <= (u64{1} << 40) - address;
    }
    if (r.ok && !addresses_ok) {
        why = "names memory outside the game's address range";
        return std::nullopt;
    }
    if (r.ok && (static_cast<u32>(rc.hw_stage) > static_cast<u32>(VkbShader::HwStage::Compute) || static_cast<u32>(rc.sw_stage) >= VkbShader::MaxStageTypes)) {
        why = "names a stage this build does not know";
        return std::nullopt;
    }
    // the recording keeps them by address, in order: overlaps must agree, or the replay is not what the game read
    for (size_t i = 1; r.ok && i < rc.regions.size(); ++i) {
        const auto& [b, bbytes] = rc.regions[i];
        if (b < rc.regions[i - 1].first) {
            why = "is damaged (regions out of order)";
            return std::nullopt;
        }
        for (size_t j = 0; j < i; ++j) {
            const auto& [a, abytes] = rc.regions[j];
            if (b < a + abytes.size() && std::memcmp(abytes.data() + (b - a), bbytes.data(), std::min<u64>(a + abytes.size() - b, bbytes.size())) != 0) {
                why = "holds two overlapping reads with different bytes";
                return std::nullopt;
            }
        }
    }
    if (!r.ok || r.left != 0 || rc.kind > 1 || flat.size() % sizeof(u32) != 0) {
        why = "is damaged";
        return std::nullopt;
    }
    const auto program = std::ranges::find(rc.regions, rc.pgm_base, &std::pair<u64, std::vector<u8>>::first);
    if (program == rc.regions.end() || program->second.size() != rc.code_words * sizeof(u32) || rc.code_words == 0) {
        why = "holds no program code";
        return std::nullopt;
    }
    return rc;
}

/// Guest pages mapped at their own addresses in the build process, for one recipe (the Classic Engine's GuestMapping,
/// video_core/renderer_vulkan/shader_recipe.cpp, copied: the engine does not use the Classic Engine's code)
class GuestMapping {
public:
    explicit GuestMapping(const std::vector<std::pair<u64, std::vector<u8>>>& regions) {
        constexpr u64 Page = 0x10000; // Windows' allocation granularity, also fine on Linux
        std::map<u64, u64> spans;     // start -> end, page aligned and merged
        for (const auto& [address, bytes] : regions) {
            u64 start = address & ~(Page - 1);
            u64 end = (address + bytes.size() + Page - 1) & ~(Page - 1);
            auto it = spans.upper_bound(start);
            if (it != spans.begin() && std::prev(it)->second >= start) {
                --it;
                start = it->first;
            }
            while (it != spans.end() && it->first <= end) {
                end = std::max(end, it->second);
                it = spans.erase(it);
            }
            spans.emplace(start, end);
        }
        for (const auto& [start, end] : spans) {
            if (!Map(start, end - start)) {
                ok = false;
                failed_at = start;
                return;
            }
            mapped.emplace_back(start, end - start);
        }
        for (const auto& [address, bytes] : regions) {
            std::memcpy(reinterpret_cast<void*>(address), bytes.data(), bytes.size());
        }
    }
    ~GuestMapping() {
        for (const auto& [address, size] : mapped) {
#ifdef _WIN32
            VirtualFree(reinterpret_cast<void*>(address), 0, MEM_RELEASE);
#else
            munmap(reinterpret_cast<void*>(address), size);
#endif
        }
    }
    GuestMapping(const GuestMapping&) = delete;
    GuestMapping& operator=(const GuestMapping&) = delete;
    /// Maps what is not mapped yet of these pages (zeros); false when an address is taken in this process
    bool Extend(u64 address, u64 size) {
        constexpr u64 Page = 0x10000;
        for (u64 at = address & ~(Page - 1); at < address + size; at += Page) {
            if (std::ranges::any_of(mapped, [&](const auto& span) { return at >= span.first && at < span.first + span.second; })) {
                continue;
            }
            if (!Map(at, Page)) {
                failed_at = at;
                return false;
            }
            mapped.emplace_back(at, Page);
        }
        return true;
    }
    bool ok = true;
    u64 failed_at = 0;

private:
    static bool Map(u64 address, u64 size) {
#ifdef _WIN32
        return VirtualAlloc(reinterpret_cast<void*>(address), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == reinterpret_cast<void*>(address);
#else
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
        void* p = mmap(reinterpret_cast<void*>(address), size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) {
            return false;
        }
        if (p != reinterpret_cast<void*>(address)) { // a kernel without MAP_FIXED_NOREPLACE
            munmap(p, size);
            return false;
        }
        return true;
#endif
    }
    std::vector<std::pair<u64, u64>> mapped;
};

/// The recorded memory of the recipe being built (guest_valid_hook): an address the game's translator could read is in it
thread_local const std::vector<std::pair<u64, std::vector<u8>>>* replay_regions = nullptr;
bool Recorded(const void* address, size_t size) {
    const u64 a = reinterpret_cast<u64>(address);
    for (const auto& [start, bytes] : *replay_regions) {
        if (a >= start && a + size <= start + bytes.size()) {
            return true;
        }
    }
    return false;
}

/// Sets the replay hooks of the translator for one recipe, and clears them at the end
struct Replay {
    Replay(const Recipe& rc) {
        replay_regions = &rc.regions;
        Core::Program::replay_flat = &rc.flat;
        Core::Program::guest_valid_hook = &Recorded;
        Core::Program::listed_layout = rc.fetch ? &*rc.fetch : nullptr;
    }
    ~Replay() {
        Core::Program::listed_layout = nullptr;
        Core::Program::replay_flat = nullptr;
        Core::Program::guest_valid_hook = nullptr;
        replay_regions = nullptr;
    }
    Replay(const Replay&) = delete;
    Replay& operator=(const Replay&) = delete;
};

/// R2 (native_vkb_graphics.cpp, CompileStage): the game keeps a record-mode graphics stage under salt 1
bool RecordMode(const Recipe& rc) {
    return rc.kind == 0 && rc.salt == 1;
}

/// The profile the game translates the stage with: a record-mode stage takes the record profile (the folder's profile with the constant
/// offset layout, as the game's record_profile)
VkbShader::Profile StageProfile(const Recipe& rc, const VkbShader::Profile& profile) {
    VkbShader::Profile p = profile;
    if (RecordMode(rc)) {
        p.constant_offsets = true;
    }
    return p;
}

/// One translation of a recipe (its memory mapped, its replay hooks set): the result in `out`, or the reason it gave none
std::string Translate(const Recipe& rc, const VkbShader::ShaderParams& params, VkbShader::Pools& pools, const VkbShader::Profile& profile,
                      ShaderStore::Translation& out) {
    VkbShader::Info info(rc.hw_stage, rc.sw_stage, params);
    info.pgm_base = params.Base();
    // R2: a record-mode graphics stage (salt 1) is translated as the game's CompileStage does (native_vkb_graphics.cpp): resources through
    // the global set and the draw's row, with the constant offset layout (`profile` is then the record profile: StageProfile)
    info.indexed = RecordMode(rc);
    info.constant_offsets = RecordMode(rc);
    if (rc.kind == 1) { // a feather or grass program asked for with its corrections for frame rates above 30
        info.rate_rules = Core::Program::RateRules::RulesFor(rc.pgm_hash, rc.salt, params.code);
    }
    out.runtime = rc.runtime;
    out.end = rc.start;
    out.spv.clear();
    out.windows.clear();
    std::string failed;
    try {
        const auto program = VkbShader::TranslateProgram(params.code, pools, info, out.runtime, profile);
        if (info.translation_failed) {
            failed = "the translation failed";
        } else {
            out.spv = VkbShader::Backend::SPIRV::EmitSPIRV(profile, out.runtime, program, out.end);
            if (rc.kind == 1) {
                out.windows = WriteWindow::Analyze(program, info, rc.local_x);
            }
        }
    } catch (const std::exception& e) {
        failed = fmt::format("the translation stopped: {}", e.what());
    }
    // the game\'s part of the description; what only the translation needs ends here
    out.info = std::make_unique<Core::Program::StageInfo>(std::move(static_cast<Core::Program::StageInfo&>(info)));
    if (failed.empty() && out.spv.empty()) {
        failed = "the translation gave no module";
    }
    return failed; // the caller releases the pools' contents (after Keep, as before)
}

VkbShader::ShaderParams ParamsOf(const Recipe& rc) {
    return VkbShader::ShaderParams{
        .user_data = std::span<const u32, VkbShader::ShaderParams::NumShaderUserData>{rc.user_data.data(), VkbShader::ShaderParams::NumShaderUserData},
        .code = std::span<const u32>{reinterpret_cast<const u32*>(rc.pgm_base), static_cast<size_t>(rc.code_words)},
        .hash = rc.pgm_hash,
    };
}

// ---- the shader list (native_vkb_shader_list.h: the Classic Engine's list, converted) ----

/// A recipe from a list entry in Arico Engine's form and its program (read from the game files); nullopt with the reason in `why` when it
/// names memory outside the game's range, a program of another length, or memory reads that disagree
std::optional<Recipe> FromStage(ShaderList::Stage stage, std::vector<u8> program, const char*& why) {
    Recipe rc;
    rc.kind = stage.kind;
    rc.hw_stage = stage.hw_stage;
    rc.sw_stage = stage.sw_stage;
    rc.pgm_hash = stage.pgm_hash;
    rc.pgm_base = stage.pgm_base;
    rc.code_words = stage.code_words;
    rc.user_data = stage.user_data;
    rc.flat = std::move(stage.flat);
    rc.runtime = stage.runtime;
    rc.start = stage.start;
    rc.salt = stage.salt;
    rc.local_x = stage.local_x;
    rc.fetch = std::move(stage.fetch);
    rc.regions = std::move(stage.regions);
    bool addresses_ok = true;
    for (const auto& [address, bytes] : rc.regions) {
        addresses_ok &= address >= 0x10000 && address < (u64{1} << 40) && bytes.size() <= (u64{1} << 40) - address;
    }
    if (!addresses_ok || rc.pgm_base < 0x10000 || rc.pgm_base >= (u64{1} << 40) || program.size() > (u64{1} << 40) - rc.pgm_base) {
        why = "names memory outside the game's address range";
        return std::nullopt;
    }
    if (rc.code_words == 0 || program.size() != rc.code_words * sizeof(u32)) {
        why = "names a program of another length";
        return std::nullopt;
    }
    rc.regions.emplace_back(rc.pgm_base, std::move(program));
    std::ranges::sort(rc.regions, {}, &std::pair<u64, std::vector<u8>>::first);
    for (size_t i = 1; i < rc.regions.size(); ++i) {
        if (rc.regions[i].first == rc.regions[i - 1].first) {
            why = "names its program's address twice";
            return std::nullopt;
        }
        // the build maps the regions as they are: overlaps must agree, or the replay is not what the game read
        for (size_t j = 0; j < i; ++j) {
            const auto& [a, abytes] = rc.regions[j];
            const auto& [b, bbytes] = rc.regions[i];
            if (b < a + abytes.size() && std::memcmp(abytes.data() + (b - a), bbytes.data(), std::min<u64>(a + abytes.size() - b, bbytes.size())) != 0) {
                why = "holds two overlapping memory reads with different bytes";
                return std::nullopt;
            }
        }
    }
    return rc;
}

/// Linux: a build process maps the recorded guest memory at its own addresses, some of them in the first gigabyte (the game's own data).
/// This kernel places the heap of a program like tlg-probe (not position independent) anywhere in that gigabyte at random, so a mapping
/// failed now and then (2 of 12 runs of one list part on this box). The process therefore starts itself again once without address
/// randomization (its heap then starts right after the program, below 0x1000000): the first thing each build entry does. When that is not
/// possible it goes on as it is (a mapping that fails is counted, as before).
void FixedLayout() {
#ifndef _WIN32
    const int persona = personality(0xffffffff);
    if (persona != -1 && (persona & ADDR_NO_RANDOMIZE) != 0) {
        return;
    }
    if (persona == -1) { // a sandbox may refuse the call
        std::printf("vkb build process: address randomization cannot be turned off here; guest memory that the heap holds is counted as not mapped\n");
        return;
    }
    std::ifstream f{"/proc/self/cmdline", std::ios::binary};
    const std::string cmdline{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    std::vector<char*> argv;
    for (size_t at = 0; at < cmdline.size(); at += std::strlen(cmdline.data() + at) + 1) {
        argv.push_back(const_cast<char*>(cmdline.data() + at));
    }
    if (argv.empty() || personality(static_cast<unsigned long>(persona) | ADDR_NO_RANDOMIZE) == -1) {
        std::printf("vkb build process: address randomization cannot be turned off here; guest memory that the heap holds is counted as not mapped\n");
        return;
    }
    argv.push_back(nullptr);
    std::fflush(stdout);
    execv("/proc/self/exe", argv.data());
    personality(static_cast<unsigned long>(persona)); // exec failed: on as it is
    std::printf("vkb build process: could not start again without address randomization; guest memory that the heap holds is counted as not mapped\n");
#endif
}

} // namespace

namespace {

enum class Built { Yes, Already, No };

/// BuildOne's work on memory that is there. `record`: a new stage's recipe is kept, as the game keeps one for a stage it translates
Built BuildMapped(const Recipe& rc, VkbShader::Pools& pools, const VkbShader::Profile& profile, std::string& why, std::string* file,
                  VkbShader::Backend::Bindings* end, bool record) {
    const auto params = ParamsOf(rc);
    const ShaderStore::Inputs in{.params = params, .runtime = rc.runtime, .start = rc.start, .salt = rc.salt};
    ShaderStore::Translation stored;
    if (ShaderStore::Find(in, stored, file)) {
        if (end != nullptr) {
            *end = stored.end;
        }
        return Built::Already;
    }
    Recording recording{record};
    const auto t0 = std::chrono::steady_clock::now();
    ShaderStore::Translation t;
    const VkbShader::Profile stage_profile = StageProfile(rc, profile);
    why = Translate(rc, params, pools, stage_profile, t);
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    if (why.empty() && !ShaderStore::Keep(in, stage_profile, *t.info, t.runtime, t.end, t.spv, t.windows, ns, file)) {
        why = "the store does not keep this stage (a geometry stage)";
    }
    if (why.empty()) {
        recording.Take(in, *t.info, rc.local_x);
    }
    pools.ReleaseContents();
    if (end != nullptr) {
        *end = t.end;
    }
    return why.empty() ? Built::Yes : Built::No;
}

/// Builds one recipe into the opened store, by the store's own rule: its memory mapped at its own addresses, Find first (same inputs and
/// resources of the same kinds: Already), else a translation kept through Keep. No: the reason in `why`.
/// `end` (optional): where the stage's bindings end (stored or new), the start of the pipeline's next stage
Built BuildOne(const Recipe& rc, VkbShader::Pools& pools, const VkbShader::Profile& profile, std::string& why, std::string* file = nullptr,
               VkbShader::Backend::Bindings* end = nullptr) {
    GuestMapping mapping{rc.regions};
    if (!mapping.ok) {
        why = fmt::format("its guest memory cannot be mapped at its own address (taken in this process near {:#x})", mapping.failed_at);
        return Built::No;
    }
    const Replay replay{rc}; // also for Find: its resource-kind check refreshes the flattened user data, from the recipe here
    return BuildMapped(rc, pools, profile, why, file, end, false);
}

/// Serve: the running game's memory while one shader is built. What the translator is about to read is asked for and put at its own
/// address here, once per range (one shader's reads are all of one moment, as nearly as in the game).
class GameMemory {
public:
    GameMemory(int from, int to, const Recipe& rc, GuestMapping& mapping) : from_{from}, to_{to}, mapping_{mapping} {
        for (const auto& [address, bytes] : rc.regions) {
            known_.emplace_back(address, address + bytes.size());
        }
        current = this;
        Core::Program::guest_need_hook = [](const void* address, size_t size) { current->Need(reinterpret_cast<u64>(address), size); };
        // the fetch shader's reader checks its first word only, then reads on to its end: 4 KB hold the longest
        Core::Program::guest_valid_hook = [](const void* address, size_t size) { return current->Bring(reinterpret_cast<u64>(address), size, 0x1000); };
        Core::Program::guest_flat_hook = [](const Core::Program::StageInfo& info, std::vector<u32>& flat) { current->Walk(info, flat); };
    }
    ~GameMemory() {
        Core::Program::guest_need_hook = nullptr;
        Core::Program::guest_valid_hook = nullptr;
        Core::Program::guest_flat_hook = nullptr;
        current = nullptr;
    }
    GameMemory(const GameMemory&) = delete;
    GameMemory& operator=(const GameMemory&) = delete;

private:
    /// The translation cannot go on without what it needs (its reads have no way to fail): this process ends, the game starts another
    [[noreturn]] void End(const std::string& why) {
        const auto result = ShaderTool::Wire::Result::FailedAndEnds;
        ShaderTool::Wire::Send(to_, ShaderTool::Wire::Kind::Done, ShaderTool::Wire::BytesOf(result),
                               std::span<const u8>{reinterpret_cast<const u8*>(why.data()), why.size()});
        std::fflush(stdout);
        std::_Exit(5);
    }
    ShaderTool::Wire::Message Answer() {
        ShaderTool::Wire::Message message;
        if (!ShaderTool::Wire::Receive(from_, message) || message.kind != ShaderTool::Wire::Kind::Answer) {
            std::_Exit(0); // the game ended
        }
        return message;
    }
    bool Bring(u64 address, u64 least, u64 most) {
        if (std::ranges::any_of(known_, [&](const auto& range) { return address >= range.first && address + least <= range.second; })) {
            return true;
        }
        ShaderTool::Wire::Send(to_, ShaderTool::Wire::Kind::Memory, ShaderTool::Wire::BytesOf(ShaderTool::Wire::MemoryAsk{address, least, most}));
        const auto bytes = Answer().bytes;
        if (bytes.size() < least || bytes.empty()) {
            return false;
        }
        if (!mapping_.Extend(address, bytes.size())) {
            End(fmt::format("guest memory cannot be mapped at its own address (taken in the tool near {:#x})", mapping_.failed_at));
        }
        std::memcpy(reinterpret_cast<void*>(address), bytes.data(), bytes.size());
        known_.emplace_back(address, address + bytes.size());
        return true;
    }
    void Need(u64 address, u64 size) {
        if (!Bring(address, size, size)) {
            End(fmt::format("it reads guest memory that is not there ({} bytes at {:#x})", size, address));
        }
    }
    void Walk(const Core::Program::StageInfo& info, std::vector<u32>& flat) {
        flat.assign(std::max<size_t>(info.srt_info.flattened_bufsize_dw, info.user_data.size()), 0);
        std::ranges::copy(info.user_data, flat.begin());
        if (info.srt_info.walker_func != nullptr) {
            const std::vector<u8> code = Core::Program::TableWalk::CodeOf(info.srt_info.walker_func);
            if (code.empty()) {
                End("the walker of its resource tables has no code");
            }
            ShaderTool::Wire::FlatAsk ask{};
            std::ranges::copy(info.user_data.first(std::min(info.user_data.size(), std::size(ask.user_data))), ask.user_data);
            ask.words = info.srt_info.flattened_bufsize_dw;
            ShaderTool::Wire::Send(to_, ShaderTool::Wire::Kind::Flat, ShaderTool::Wire::BytesOf(ask), std::span<const u8>{code});
            const auto bytes = Answer().bytes;
            if (bytes.size() != ask.words * sizeof(u32)) {
                End("the game did not walk its resource tables");
            }
            std::memcpy(flat.data(), bytes.data(), bytes.size());
        }
        flat.resize(info.srt_info.flattened_bufsize_dw);
    }

    static thread_local GameMemory* current;
    int from_, to_;
    GuestMapping& mapping_;
    std::vector<std::pair<u64, u64>> known_; ///< start, end
};
thread_local GameMemory* GameMemory::current = nullptr;

} // namespace

int BuildStore(const std::filesystem::path& store_folder, const std::filesystem::path& recipe_dir, u32 part, u32 parts) {
#ifndef _WIN32
    prctl(PR_SET_PDEATHSIG, SIGKILL); // started by the game: it ends with the game (Windows: the game's job object, native_vkb_shader_prebuild.cpp)
#endif
    FixedLayout();
    const auto t0 = std::chrono::steady_clock::now();
    VkbShader::Profile profile{};
    std::string why;
    if (parts == 0 || part >= parts) {
        std::printf("shader-build: part %u of %u: no such part\n", part, parts);
        return 2;
    }
    if (!ShaderStore::OpenForBuild(store_folder, profile, why)) {
        std::printf("shader-build: refused: %s\n", why.c_str());
        return 2;
    }
    const auto store = ShaderStore::Folder();
    std::error_code ec;
    if (!std::filesystem::is_directory(recipe_dir, ec)) {
        std::printf("shader-build: refused: the recipe folder %s cannot be read\n", recipe_dir.string().c_str());
        return 3;
    }
    const Pending pending = FindPending(store, recipe_dir, part, parts);
    if (pending.folder_unreadable) {
        std::printf("shader-build: refused: the recipe folder %s cannot be read\n", recipe_dir.string().c_str());
        return 3;
    }
    // what each recipe was built into (or "-": it cannot be built by this build), so the next start builds only new recipes and those whose
    // stage file is gone; written line by line, so a process that stops keeps what it did
    std::ofstream record{RecipeRecordFile(store, part), std::ios::binary | std::ios::app};
    // the counts, one line per recipe as it ends, so a process that is stopped (and started again) leaves every recipe it handled counted;
    // each run of a part adds its lines, the parent sums them
    std::ofstream result{RecipeResultFile(store, part), std::ios::binary | std::ios::app};
    // test only (the proof that a build process that stops never stops the game): TLG_VKB_SHADER_PREBUILD_TEST_STOP=<recipe file>:crash|hang
    std::string test_stop_at;
    bool test_hang = false;
    if (const char* env = Core::Diag::Raw("TLG_VKB_SHADER_PREBUILD_TEST_STOP"); env != nullptr && std::strstr(env, ".vkr") != nullptr) {
        test_stop_at = env;
        if (const auto colon = test_stop_at.rfind(':'); colon != std::string::npos) {
            test_hang = test_stop_at.substr(colon) == ":hang";
            test_stop_at.resize(colon);
        }
    }
    std::FILE* progress = nullptr;
#ifdef _WIN32
    _wfopen_s(&progress, RecipeProgressFile(store, part).c_str(), L"wb");
#else
    progress = std::fopen(RecipeProgressFile(store, part).c_str(), "wb");
#endif
    VkbShader::Pools pools;
    u32 built = 0, already = 0, skipped = 0, reached = 0;
    std::map<std::string, u32> reasons; // skipped recipes, by reason
    // `again`: not recorded, so the next start tries it again (it could not be read now); else recorded as one this build cannot make
    const auto skip = [&](const std::filesystem::path& file, const std::string& reason, bool again = false) {
        ++skipped;
        if (reasons[reason]++ < 3) { // every one is counted; the first three of a reason are named
            std::printf("shader-build: %s skipped: %s\n", file.filename().string().c_str(), reason.c_str());
        }
        result << "skipped 1 " << reason << "\n" << std::flush;
        if (!again) {
            record << file.filename().string() << " -\n" << std::flush;
        }
    };
    for (size_t index = 0; index < pending.files.size(); ++index) {
        const auto& file = pending.files[index];
        ++reached;
        if (progress != nullptr) { // the parent reads which recipe a process that stopped was building (its name: the folder may grow meanwhile)
            std::fseek(progress, 0, SEEK_SET);
            std::fprintf(progress, "%20zu %10u %s\n", index, reached, file.filename().string().c_str());
            std::fflush(progress);
        }
        if (!test_stop_at.empty() && file.filename().string() == test_stop_at) [[unlikely]] {
            std::printf("shader-build: test stop at %s (%s)\n", test_stop_at.c_str(), test_hang ? "hang" : "crash");
            std::fflush(stdout);
            if (test_hang) {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::seconds{1});
                }
            }
            std::abort();
        }
        std::ifstream f{file, std::ios::binary};
        const std::vector<u8> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        if (!f.good() && !f.eof()) {
            skip(file, "the recipe file could not be read (tried again at the next start)", true);
            continue;
        }
        const char* parse_why = "";
        auto rc = Parse(bytes, parse_why);
        if (!rc) {
            skip(file, fmt::format("the recipe {}", parse_why));
            continue;
        }
        std::string failed_reason, held;
        switch (BuildOne(*rc, pools, profile, failed_reason, &held)) {
        case Built::Yes:
            ++built;
            result << "built 1\n" << std::flush;
            break;
        case Built::Already:
            ++already;
            result << "already 1\n" << std::flush;
            break;
        case Built::No:
            skip(file, failed_reason);
            continue;
        }
        if (!held.empty()) { // in memory only (no file): not recorded, tried again next time
            record << file.filename().string() << " " << held << "\n" << std::flush;
        }
    }
    if (progress != nullptr) {
        std::fclose(progress);
    }
    std::filesystem::remove(RecipeProgressFile(store, part), ec);
    ShaderStore::Flush();
    const auto report = ShaderStore::Report();
    const u64 write_failed = report.value("files_write_failed", u64{0});
    result << "write_failed " << write_failed << "\n" << std::flush;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    for (const auto& [reason, n] : reasons) {
        std::printf("shader-build: part %u: %u recipes skipped: %s\n", part, n, reason.c_str());
    }
    std::printf("shader-build: part %u of %u: %llu recipes (%llu already held by the store, %llu that this build cannot make, %llu left out after a stop); "
                "%zu to build (%llu of them because their stage file was gone): %u stages built, %u already in the store, %u skipped; %llu files written, "
                "%llu writes failed; %s, %lld ms\n",
                part, parts, static_cast<unsigned long long>(pending.recipes), static_cast<unsigned long long>(pending.held),
                static_cast<unsigned long long>(pending.cannot), static_cast<unsigned long long>(pending.left_out), pending.files.size(),
                static_cast<unsigned long long>(pending.repaired), built, already, skipped, static_cast<unsigned long long>(report.value("files_written", u64{0})),
                static_cast<unsigned long long>(write_failed), store.string().c_str(), static_cast<long long>(ms));
    return write_failed != 0 ? 4 : 0;
}

int BuildRecipe(const std::filesystem::path& store_folder, const std::filesystem::path& recipe) {
    FixedLayout();
    VkbShader::Profile profile{};
    std::string why;
    if (!ShaderStore::OpenForBuild(store_folder, profile, why)) {
        std::printf("vkb-build-recipe: refused: %s\n", why.c_str());
        return 2;
    }
    const auto name = recipe.filename().string();
    std::ifstream f{recipe, std::ios::binary};
    if (!f) {
        std::printf("vkb-build-recipe: %s cannot be read\n", name.c_str());
        return 3;
    }
    const std::vector<u8> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    const char* parse_why = "";
    const auto rc = Parse(bytes, parse_why);
    if (!rc) {
        std::printf("vkb-build-recipe: the recipe %s %s\n", name.c_str(), parse_why);
        return 3;
    }
    VkbShader::Pools pools;
    std::string held;
    const Built built = BuildOne(*rc, pools, profile, why, &held);
    if (built == Built::No) {
        std::printf("vkb-build-recipe: %s not built: %s\n", name.c_str(), why.c_str());
        return 3;
    }
    ShaderStore::Flush();
    if (ShaderStore::Report().value("files_write_failed", u64{0}) != 0) {
        std::printf("vkb-build-recipe: %s: its stage could not be written\n", name.c_str());
        return 4;
    }
    std::printf("vkb-build-recipe: %s: %s, %s\n", name.c_str(), built == Built::Yes ? "built" : "already in the store", held.c_str());
    return 0;
}

const char* TranslatorKey() {
    return TLG_TRANSLATOR_KEY;
}

int Serve(const std::filesystem::path& store_folder, const std::filesystem::path& recipe_folder) {
    FixedLayout(); // no parent-death signal: that follows the thread that started this process, and the game's threads come and go. Its input ends with the game
    std::fflush(stdout);
#ifdef _WIN32
    const int from = _dup(0), to = _dup(1);
    if (_dup2(2, 1) != 0) { // what is printed goes where the game's lines go; without such a place (a game without a console), nowhere
        if (const int nowhere = _open("NUL", _O_WRONLY); nowhere >= 0) {
            _dup2(nowhere, 1);
        }
    }
    _setmode(from, _O_BINARY);
    _setmode(to, _O_BINARY);
#else
    const int from = dup(0), to = dup(1);
    dup2(2, 1);
#endif
    namespace Wire = ShaderTool::Wire;
    VkbShader::Profile profile{};
    std::string why;
    if (from < 0 || to < 0 || !ShaderStore::OpenForBuild(store_folder, profile, why)) {
        std::printf("vkb shader tool: refused: %s\n", from < 0 || to < 0 ? "it was not started by a game" : why.c_str());
        return 2;
    }
    const bool record = !recipe_folder.empty() && On();
    if (record) {
        SetFolder(recipe_folder);
    }
    VkbShader::Pools pools;
    u64 write_failed = 0;
    for (Wire::Message message; Wire::Receive(from, message);) {
        if (message.kind != Wire::Kind::Build) {
            std::printf("vkb shader tool: message %u is not a shader to build\n", static_cast<u32>(message.kind));
            return 1;
        }
        std::string file;
        auto result = Wire::Result::Failed;
        const char* parse_why = "";
        why.clear();
        if (const auto rc = Parse(message.bytes, parse_why); !rc) {
            why = fmt::format("the request {}", parse_why);
        } else if (GuestMapping mapping{rc->regions}; !mapping.ok) {
            why = fmt::format("its program cannot be mapped at its own address (taken in the tool near {:#x})", mapping.failed_at);
        } else {
            const GameMemory memory{from, to, *rc, mapping};
            if (BuildMapped(*rc, pools, profile, why, &file, nullptr, record) != Built::No) {
                ShaderStore::Flush();
                const u64 failed = ShaderStore::Report().value("files_write_failed", u64{0});
                if (file.empty() || failed != write_failed) {
                    why = "its stage could not be written";
                } else {
                    result = Wire::Result::Built;
                }
                write_failed = failed;
            }
        }
        std::fflush(stdout);
        const std::string& text = result == Wire::Result::Built ? file : why;
        if (!Wire::Send(to, Wire::Kind::Done, Wire::BytesOf(result), std::span<const u8>{reinterpret_cast<const u8*>(text.data()), text.size()})) {
            break;
        }
    }
    ShaderStore::Flush(); // the last recipe
    return 0;
}

int BuildList(const std::filesystem::path& store_folder, const std::filesystem::path& list_path, const std::filesystem::path& game_dir, u32 part, u32 parts) {
#ifndef _WIN32
    prctl(PR_SET_PDEATHSIG, SIGKILL); // started by the game: it ends with the game (Windows: the game's job object, native_vkb_shader_prebuild.cpp)
#endif
    FixedLayout();
    const auto t0 = std::chrono::steady_clock::now();
    VkbShader::Profile profile{};
    std::string why;
    if (parts == 0 || part >= parts) {
        std::printf("vkb-build-list: part %u of %u: no such part\n", part, parts);
        return 2;
    }
    if (!ShaderStore::OpenForBuild(store_folder, profile, why)) {
        std::printf("vkb-build-list: refused: %s\n", why.c_str());
        return 2;
    }
    const auto store = ShaderStore::Folder();
    auto list = ListFile::Read(list_path, why); // the list and Arico Engine's own reader (native_vkb_list_file.h)
    if (!list) {
        std::printf("vkb-build-list: the list %s is not read: %s\n", list_path.string().c_str(), why.c_str());
        return 3;
    }
    std::map<u64, std::string> left; // entries a build process stopped on before (crash, hang): the parent wrote them
    {
        std::ifstream f{ShaderList::LeftOutFile(store)};
        std::string line;
        std::getline(f, line); // "list <id>": the game's parent removes a file of another list before it starts a build
        unsigned long long index = 0;
        std::string how;
        while (f >> index && std::getline(f, how)) {
            left.emplace(index, how);
        }
    }
    ListFile::GameFiles programs{game_dir, *list};
    std::FILE* progress = nullptr;
#ifdef _WIN32
    _wfopen_s(&progress, ShaderList::ProgressFile(store, part).c_str(), L"wb");
#else
    progress = std::fopen(ShaderList::ProgressFile(store, part).c_str(), "wb");
#endif
    // test only (the proof that a build process that stops never stops the game): TLG_VKB_SHADER_PREBUILD_TEST_STOP=<entry>:crash|hang
    long long test_stop_at = -1;
    bool test_hang = false;
    if (const char* env = Core::Diag::Raw("TLG_VKB_SHADER_PREBUILD_TEST_STOP"); env != nullptr && *env != '\0' && std::strstr(env, ".vkr") == nullptr) { // a recipe file: BuildStore's
        char* end = nullptr;
        test_stop_at = std::strtoll(env, &end, 10);
        test_hang = end != nullptr && std::strcmp(end, ":hang") == 0;
    }
    VkbShader::Pools pools;
    u32 mine = 0, built = 0, already = 0, skipped = 0, fixed_dx10_clamp = 0, fixed_depth_before_shader = 0;
    std::map<std::string, u32> reasons;
    const auto skip = [&](size_t index, const ListFile::Entry& item, const std::string& reason) {
        ++skipped;
        if (reasons[reason]++ < 3) {
            std::printf("vkb-build-list: entry %zu (program %#018llx) skipped: %s\n", index, static_cast<unsigned long long>(item.pgm_hash), reason.c_str());
        }
    };
    for (size_t index = 0; index < list->entries.size(); ++index) {
        const auto& item = list->entries[index];
        if (item.pgm_hash % parts != part) { // a program's entries stay in one part (its archive entry is read once)
            continue;
        }
        ++mine;
        if (const auto it = left.find(index); it != left.end()) {
            skip(index, item, fmt::format("a build process stopped on it before ({})", it->second.empty() ? "?" : it->second.substr(1)));
            continue;
        }
        if (progress != nullptr) { // the parent reads which entry a process that stopped was building (before its program is read: a crash there names this entry too)
            std::fseek(progress, 0, SEEK_SET);
            std::fprintf(progress, "%20zu %10u\n", index, mine); // and how many entries of its part it has reached (the corner note "Building shaders NN%")
            std::fflush(progress);
        }
        auto program = programs.Program(item);
        if (!program) {
            skip(index, item, "its program is not in the game files (another version of the game, or a packed game folder)");
            continue;
        }
        std::string convert_why;
        auto stage = ShaderList::Convert(item, convert_why);
        if (!stage) {
            skip(index, item, fmt::format("the entry {}", convert_why));
            continue;
        }
        // way A: each value the conversion fixed is counted (the normal list does not hold them)
        fixed_dx10_clamp += stage->fixed_dx10_clamp;
        fixed_depth_before_shader += stage->fixed_depth_before_shader;
        const char* stage_why = "";
        auto rc = FromStage(std::move(*stage), std::move(*program), stage_why);
        if (!rc) {
            skip(index, item, fmt::format("the entry {}", stage_why));
            continue;
        }
        if (static_cast<long long>(index) == test_stop_at) [[unlikely]] {
            std::printf("vkb-build-list: test stop at entry %zu (%s)\n", index, test_hang ? "hang" : "crash");
            if (test_hang) {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::seconds{1});
                }
            }
            std::abort();
        }
        std::string failed;
        switch (BuildOne(*rc, pools, profile, failed)) {
        case Built::Yes:
            ++built;
            break;
        case Built::Already:
            ++already;
            break;
        case Built::No:
            skip(index, item, failed);
            break;
        }
    }
    // the record-mode stages of each stage pair of the list's keys, as the game's Compile makes a record-mode twin
    // (native_vkb_graphics.cpp): salt 1, the record profile, one binding counter from zero, the pixel stage first and the vertex stage from
    // where the pixel stage's bindings end. The runtime info and user data are the entries' (the game sets them alike for both twins). A pair is
    // built in the part of its pixel stage's program (its vertex stage's without one), so a pixel stage is translated once per part; its number
    // in the progress and left-out files is the list's entry count plus its place among the pairs, and while its pixel stage is built that
    // stage's own number (the entry count, plus the pair count, plus the pixel entry's number): a pixel stage a process stopped on is left out
    // for every pair that shares it.
    u32 record_pairs = 0, record_done = 0, record_built = 0, record_already = 0;
    std::map<std::string, u32> record_reasons;
    {
        std::map<std::string, u64> keys_left; // the parent counts them (it reads the same list)
        const auto pairs = PipelineWarm::ListPairs(*list, keys_left);
        // one record-mode stage of `entry` from `start`: Built, and where its bindings end
        const auto record_stage = [&](s64 entry, const VkbShader::Backend::Bindings& start, VkbShader::Backend::Bindings& end, std::string& failed) {
            const auto& item = list->entries[static_cast<size_t>(entry)];
            auto program = programs.Program(item);
            if (!program) {
                failed = "its program is not in the game files (another version of the game, or a packed game folder)";
                return Built::No;
            }
            std::string convert_why;
            auto stage = ShaderList::Convert(item, convert_why);
            if (!stage) {
                failed = fmt::format("the entry {}", convert_why);
                return Built::No;
            }
            if (stage->kind != 0) {
                failed = "the entry is not a graphics stage";
                return Built::No;
            }
            const char* stage_why = "";
            auto rc = FromStage(std::move(*stage), std::move(*program), stage_why);
            if (!rc) {
                failed = fmt::format("the entry {}", stage_why);
                return Built::No;
            }
            rc->salt = 1; // RecordMode: the record profile, info.indexed and constant_offsets (Translate, StageProfile)
            rc->start = start;
            return BuildOne(*rc, pools, profile, failed, nullptr, &end);
        };
        struct PixelEnd {
            bool ok = false;
            VkbShader::Backend::Bindings end{};
            std::string why;
        };
        std::map<s64, PixelEnd> pixel_ends; // per pixel entry of this part: its record-mode stage's end (or why it has none)
        const auto count = [&](Built b) {
            record_built += b == Built::Yes;
            record_already += b == Built::Already;
        };
        const auto record_skip = [&](size_t p, const std::string& reason) {
            if (record_reasons[reason]++ < 3) {
                std::printf("vkb-build-list: record-mode pair %zu (entries %lld, %lld) skipped: %s\n", p, static_cast<long long>(pairs[p].first),
                            static_cast<long long>(pairs[p].second), reason.c_str());
            }
        };
        const auto note_progress = [&](size_t number) {
            if (progress != nullptr) { // the second number: entries and pairs of this part reached (the corner note)
                std::fseek(progress, 0, SEEK_SET);
                std::fprintf(progress, "%20zu %10u\n", number, mine + record_pairs);
                std::fflush(progress);
            }
        };
        const auto stopped_before = [&](size_t number) {
            const auto it = left.find(number);
            return it == left.end() ? std::string{}
                                    : fmt::format("a build process stopped on it before ({})", it->second.empty() ? "?" : it->second.substr(1));
        };
        for (size_t p = 0; p < pairs.size(); ++p) {
            const auto [vs, ps] = pairs[p]; // ListPairs: entries of this list
            if (list->entries[static_cast<size_t>(ps >= 0 ? ps : vs)].pgm_hash % parts != part) {
                continue;
            }
            ++record_pairs;
            const size_t index = list->entries.size() + p;
            if (auto before = stopped_before(index); !before.empty()) {
                record_skip(p, before);
                continue;
            }
            note_progress(index);
            if (static_cast<long long>(index) == test_stop_at) [[unlikely]] {
                std::printf("vkb-build-list: test stop at record-mode pair %zu, number %zu (%s)\n", p, index, test_hang ? "hang" : "crash");
                if (test_hang) {
                    for (;;) {
                        std::this_thread::sleep_for(std::chrono::seconds{1});
                    }
                }
                std::abort();
            }
            VkbShader::Backend::Bindings start{}; // Compile: one counter from zero
            if (ps >= 0) {
                auto [it, fresh] = pixel_ends.try_emplace(ps);
                if (fresh) {
                    const size_t pixel_number = list->entries.size() + pairs.size() + static_cast<size_t>(ps);
                    if (auto before = stopped_before(pixel_number); !before.empty()) {
                        it->second.why = before;
                    } else {
                        note_progress(pixel_number);
                        if (static_cast<long long>(pixel_number) == test_stop_at) [[unlikely]] {
                            std::printf("vkb-build-list: test stop at the record-mode pixel stage of entry %lld, number %zu (%s)\n", static_cast<long long>(ps),
                                        pixel_number, test_hang ? "hang" : "crash");
                            if (test_hang) {
                                for (;;) {
                                    std::this_thread::sleep_for(std::chrono::seconds{1});
                                }
                            }
                            std::abort();
                        }
                        const Built b = record_stage(ps, VkbShader::Backend::Bindings{}, it->second.end, it->second.why);
                        count(b);
                        it->second.ok = b != Built::No;
                        note_progress(index);
                    }
                }
                if (!it->second.ok) {
                    record_skip(p, "its pixel stage: " + it->second.why); // the game's Compile stops there too (no vertex stage)
                    continue;
                }
                start = it->second.end;
            }
            VkbShader::Backend::Bindings end{};
            std::string failed;
            const Built b = record_stage(vs, start, end, failed);
            count(b);
            if (b == Built::No) {
                record_skip(p, "its vertex stage: " + failed);
                continue;
            }
            ++record_done;
        }
    }
    if (progress != nullptr) {
        std::fclose(progress);
    }
    std::error_code ec;
    std::filesystem::remove(ShaderList::ProgressFile(store, part), ec);
    ShaderStore::Flush();
    const auto report = ShaderStore::Report();
    const u64 write_failed = report.value("files_write_failed", u64{0});
    {
        std::ofstream f{ShaderList::ResultFile(store, part), std::ios::trunc};
        f << "entries " << mine << "\nbuilt " << built << "\nalready " << already << "\nwrite_failed " << write_failed << "\nfixed_dx10_clamp "
          << fixed_dx10_clamp << "\nfixed_depth_before_shader " << fixed_depth_before_shader << "\n";
        for (const auto& [reason, n] : reasons) {
            f << "skipped " << n << " " << reason << "\n";
        }
        f << "record_pairs " << record_pairs << "\nrecord_done " << record_done << "\nrecord_built " << record_built << "\nrecord_already " << record_already << "\n";
        for (const auto& [reason, n] : record_reasons) {
            f << "record_skipped " << n << " " << reason << "\n";
        }
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    for (const auto& [reason, n] : reasons) {
        std::printf("vkb-build-list: part %u: %u entries skipped: %s\n", part, n, reason.c_str());
    }
    for (const auto& [reason, n] : record_reasons) {
        std::printf("vkb-build-list: part %u: %u record-mode pairs skipped: %s\n", part, n, reason.c_str());
    }
    std::printf("vkb-build-list: part %u of %u: %u record-mode pairs, %u complete, %u record-mode stages built, %u already in the store\n", part, parts,
                record_pairs, record_done, record_built, record_already);
    std::printf("vkb-build-list: part %u of %u: %u entries of %zu, %u stages built, %u already in the store, %u skipped; fixed values set: dx10_clamp %u, "
                "depth_before_shader %u; %llu files written, %llu writes failed; %lld ms\n",
                part, parts, mine, list->entries.size(), built, already, skipped, fixed_dx10_clamp, fixed_depth_before_shader,
                static_cast<unsigned long long>(report.value("files_written", u64{0})), static_cast<unsigned long long>(write_failed), static_cast<long long>(ms));
    return write_failed != 0 ? 4 : 0;
}

} // namespace Core::Vkb::ShaderRecipe

extern "C" int tlg_vkb_build_store(const char* store_folder, const char* recipe_dir, unsigned part, unsigned parts) {
    return Core::Vkb::ShaderRecipe::BuildStore(std::filesystem::u8path(store_folder), std::filesystem::u8path(recipe_dir), part, parts);
}

extern "C" int tlg_vkb_build_list(const char* store_folder, const char* list, const char* game_dir, unsigned part, unsigned parts) {
    return Core::Vkb::ShaderRecipe::BuildList(std::filesystem::u8path(store_folder), std::filesystem::u8path(list), std::filesystem::u8path(game_dir), part, parts);
}
