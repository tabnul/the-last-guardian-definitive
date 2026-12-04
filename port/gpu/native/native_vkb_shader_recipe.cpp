// SPDX-License-Identifier: GPL-2.0-or-later
// TLG_VKB_SHADER_RECIPES: the new engine's shader recipes and the build process that fills the shader store from them (see the header)

#include "native/native_vkb_shader_recipe.h"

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
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <csignal>
#include <unistd.h>
#endif

#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "native/native_vkb_shader_fields.h"
#include "native/native_vkb_pipeline_warm.h"
#include "native/native_vkb_shader_list.h"
#include "native/native_vkb_write_window.h"
#include "video_core/renderer_vulkan/shader_list.h" // the normal renderer's list reader and game-file reader (read only)
#include "native/shadps4/shader_recompiler/backend/spirv/emit_spirv.h"
#include "native/shadps4/shader_recompiler/frontend/fetch_shader.h"
#include "native/shadps4/shader_recompiler/recompiler.h"

namespace Core::Vkb::ShaderRecipe {
namespace {

constexpr u32 Magic = 0x524b5654; // "TVKR"
constexpr u32 Version = 1;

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

std::filesystem::path RecipeFolder() {
    static const std::filesystem::path dir = [] {
        auto d = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / (MemoryPatcher::g_game_serial + "-vkb-recipes");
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
    /// a shader list entry: the vertex input layout in place of the fetch shader's code (VkbShader::Gcn::replay_fetch)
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

/// Guest pages mapped at their own addresses in the build process, for one recipe (the normal renderer's GuestMapping,
/// video_core/renderer_vulkan/shader_recipe.cpp, copied: the engine does not use the normal renderer's code)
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
        VkbShader::replay_flat = &rc.flat;
        VkbShader::guest_valid_hook = &Recorded;
        VkbShader::Gcn::replay_fetch = rc.fetch ? &*rc.fetch : nullptr;
    }
    ~Replay() {
        VkbShader::Gcn::replay_fetch = nullptr;
        VkbShader::replay_flat = nullptr;
        VkbShader::guest_valid_hook = nullptr;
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
    out.info = std::make_unique<VkbShader::Info>(rc.hw_stage, rc.sw_stage, params);
    VkbShader::Info& info = *out.info;
    info.pgm_base = params.Base();
    // R2: a record-mode graphics stage (salt 1) is translated as the game's CompileStage does (native_vkb_graphics.cpp): resources through
    // the global set and the draw's row, with the constant offset layout (`profile` is then the record profile: StageProfile)
    info.indexed = RecordMode(rc);
    info.constant_offsets = RecordMode(rc);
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

// ---- the shader list (native_vkb_shader_list.h: the normal renderer's list, converted) ----

/// A recipe from a list entry in the new engine's form and its program (read from the game files); nullopt with the reason in `why` when it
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

bool On() {
    // default on, as the normal renderer's recipes (TLG_SHADER_RECIPES); =0: none recorded and none imported (the old behaviour)
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_SHADER_RECIPES"); return e == nullptr || e[0] != '0'; }();
    return on;
}

std::filesystem::path Folder() {
    return RecipeFolder();
}

Recording::Recording(bool active) : active_{active} {
    if (active_) {
        regions.clear();
        recording_broken = nullptr;
        VkbShader::guest_read_hook = &Record;
    }
}

Recording::~Recording() {
    if (active_) {
        VkbShader::guest_read_hook = nullptr;
        regions.clear();
        c_not_taken.fetch_add(1, std::memory_order_relaxed);
    }
}

void Recording::Take(const ShaderStore::Inputs& in, const VkbShader::Info& info, u32 local_x) {
    if (!active_) {
        return;
    }
    active_ = false;
    VkbShader::guest_read_hook = nullptr;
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

    Writer w;
    w.Pod(Magic);
    w.Pod(Version);
    w.Pod(static_cast<u32>(sizeof(VkbShader::RuntimeInfo)));
    w.Pod(static_cast<u32>(sizeof(VkbShader::Backend::Bindings)));
    w.Pod(ShaderFields::LayoutId());
    w.Pod(static_cast<u32>(in.runtime.hw_stage == VkbShader::HwStage::Compute ? 1 : 0));
    w.Pod(static_cast<u32>(in.runtime.hw_stage));
    w.Pod(static_cast<u32>(in.runtime.sw_stage));
    w.Pod(static_cast<u64>(in.params.hash));
    w.Pod(static_cast<u64>(in.params.Base()));
    w.Pod(static_cast<u64>(in.params.code.size()));
    w.Raw(in.params.user_data.data(), in.params.user_data.size_bytes());
    const auto flat = info.FlatUserData();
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
    const u64 digest = XXH3_64bits(w.out.data(), w.out.size());
    if (ShaderStore::QueueWrite(folder / fmt::format("{:016x}_{}_{}_{:016x}.vkr", in.params.hash, static_cast<u32>(in.runtime.hw_stage), static_cast<u32>(in.runtime.sw_stage), digest),
                            std::move(w.out))) {
        c_recorded.fetch_add(1, std::memory_order_relaxed);
    }
}

namespace {

enum class Built { Yes, Already, No };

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
    const auto params = ParamsOf(rc);
    const Replay replay{rc}; // also for Find: its resource-kind check refreshes the flattened user data, from the recipe here
    const ShaderStore::Inputs in{.params = params, .runtime = rc.runtime, .start = rc.start, .salt = rc.salt};
    ShaderStore::Translation stored;
    if (ShaderStore::Find(in, stored, file)) {
        if (end != nullptr) {
            *end = stored.end;
        }
        return Built::Already;
    }
    const auto t0 = std::chrono::steady_clock::now();
    ShaderStore::Translation t;
    const VkbShader::Profile stage_profile = StageProfile(rc, profile);
    why = Translate(rc, params, pools, stage_profile, t);
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    if (why.empty() && !ShaderStore::Keep(in, stage_profile, *t.info, t.runtime, t.end, t.spv, t.windows, ns, file)) {
        why = "the store does not keep this stage (a geometry stage)";
    }
    pools.ReleaseContents();
    if (end != nullptr) {
        *end = t.end;
    }
    return why.empty() ? Built::Yes : Built::No;
}

} // namespace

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

int BuildStore(const std::filesystem::path& store_folder, const std::filesystem::path& recipe_dir, u32 part, u32 parts) {
#ifndef _WIN32
    prctl(PR_SET_PDEATHSIG, SIGKILL); // started by the game: it ends with the game (Windows: the game's job object, native_vkb_shader_prebuild.cpp)
#endif
    FixedLayout();
    const auto t0 = std::chrono::steady_clock::now();
    VkbShader::Profile profile{};
    std::string why;
    if (parts == 0 || part >= parts) {
        std::printf("vkb-build-store: part %u of %u: no such part\n", part, parts);
        return 2;
    }
    if (!ShaderStore::OpenForBuild(store_folder, profile, why)) {
        std::printf("vkb-build-store: refused: %s\n", why.c_str());
        return 2;
    }
    const auto store = ShaderStore::Folder();
    std::error_code ec;
    if (!std::filesystem::is_directory(recipe_dir, ec)) {
        std::printf("vkb-build-store: refused: the recipe folder %s cannot be read\n", recipe_dir.string().c_str());
        return 3;
    }
    const Pending pending = FindPending(store, recipe_dir, part, parts);
    if (pending.folder_unreadable) {
        std::printf("vkb-build-store: refused: the recipe folder %s cannot be read\n", recipe_dir.string().c_str());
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
    if (const char* env = std::getenv("TLG_VKB_SHADER_PREBUILD_TEST_STOP"); env != nullptr && std::strstr(env, ".vkr") != nullptr) {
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
            std::printf("vkb-build-store: %s skipped: %s\n", file.filename().string().c_str(), reason.c_str());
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
            std::printf("vkb-build-store: test stop at %s (%s)\n", test_stop_at.c_str(), test_hang ? "hang" : "crash");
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
        std::printf("vkb-build-store: part %u: %u recipes skipped: %s\n", part, n, reason.c_str());
    }
    std::printf("vkb-build-store: part %u of %u: %llu recipes (%llu already held by the store, %llu that this build cannot make, %llu left out after a stop); "
                "%zu to build (%llu of them because their stage file was gone): %u stages built, %u already in the store, %u skipped; %llu files written, "
                "%llu writes failed; %s, %lld ms\n",
                part, parts, static_cast<unsigned long long>(pending.recipes), static_cast<unsigned long long>(pending.held),
                static_cast<unsigned long long>(pending.cannot), static_cast<unsigned long long>(pending.left_out), pending.files.size(),
                static_cast<unsigned long long>(pending.repaired), built, already, skipped, static_cast<unsigned long long>(report.value("files_written", u64{0})),
                static_cast<unsigned long long>(write_failed), store.string().c_str(), static_cast<long long>(ms));
    return write_failed != 0 ? 4 : 0;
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
    auto list = Vulkan::ShaderList::Read(list_path, why); // the normal renderer's list and reader (native_vkb_shader_list.h)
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
    Vulkan::ShaderList::GameFiles programs{game_dir, *list};
    std::FILE* progress = nullptr;
#ifdef _WIN32
    _wfopen_s(&progress, ShaderList::ProgressFile(store, part).c_str(), L"wb");
#else
    progress = std::fopen(ShaderList::ProgressFile(store, part).c_str(), "wb");
#endif
    // test only (the proof that a build process that stops never stops the game): TLG_VKB_SHADER_PREBUILD_TEST_STOP=<entry>:crash|hang
    long long test_stop_at = -1;
    bool test_hang = false;
    if (const char* env = std::getenv("TLG_VKB_SHADER_PREBUILD_TEST_STOP"); env != nullptr && *env != '\0' && std::strstr(env, ".vkr") == nullptr) { // a recipe file: BuildStore's
        char* end = nullptr;
        test_stop_at = std::strtoll(env, &end, 10);
        test_hang = end != nullptr && std::strcmp(end, ":hang") == 0;
    }
    VkbShader::Pools pools;
    u32 mine = 0, built = 0, already = 0, skipped = 0, fixed_dx10_clamp = 0, fixed_depth_before_shader = 0;
    std::map<std::string, u32> reasons;
    const auto skip = [&](size_t index, const Vulkan::ShaderList::Entry& item, const std::string& reason) {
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
    // TLG_VKB_SHADER_LIST_RECORD: the record-mode stages of each stage pair of the list's keys, as the game's Compile makes a record-mode twin
    // (native_vkb_graphics.cpp): salt 1, the record profile, one binding counter from zero, the pixel stage first and the vertex stage from
    // where the pixel stage's bindings end. The runtime info and user data are the entries' (the game sets them alike for both twins). A pair is
    // built in the part of its pixel stage's program (its vertex stage's without one), so a pixel stage is translated once per part; its number
    // in the progress and left-out files is the list's entry count plus its place among the pairs, and while its pixel stage is built that
    // stage's own number (the entry count, plus the pair count, plus the pixel entry's number): a pixel stage a process stopped on is left out
    // for every pair that shares it.
    u32 record_pairs = 0, record_done = 0, record_built = 0, record_already = 0;
    std::map<std::string, u32> record_reasons;
    if (ShaderList::RecordStages()) {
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
    if (ShaderList::RecordStages()) {
        std::printf("vkb-build-list: part %u of %u: %u record-mode pairs, %u complete, %u record-mode stages built, %u already in the store\n", part, parts,
                    record_pairs, record_done, record_built, record_already);
    }
    std::printf("vkb-build-list: part %u of %u: %u entries of %zu, %u stages built, %u already in the store, %u skipped; fixed values set: dx10_clamp %u, "
                "depth_before_shader %u; %llu files written, %llu writes failed; %lld ms\n",
                part, parts, mine, list->entries.size(), built, already, skipped, fixed_dx10_clamp, fixed_depth_before_shader,
                static_cast<unsigned long long>(report.value("files_written", u64{0})), static_cast<unsigned long long>(write_failed), static_cast<long long>(ms));
    return write_failed != 0 ? 4 : 0;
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

extern "C" int tlg_vkb_build_store(const char* store_folder, const char* recipe_dir, unsigned part, unsigned parts) {
    return Core::Vkb::ShaderRecipe::BuildStore(std::filesystem::u8path(store_folder), std::filesystem::u8path(recipe_dir), part, parts);
}

extern "C" int tlg_vkb_build_list(const char* store_folder, const char* list, const char* game_dir, unsigned part, unsigned parts) {
    return Core::Vkb::ShaderRecipe::BuildList(std::filesystem::u8path(store_folder), std::filesystem::u8path(list), std::filesystem::u8path(game_dir), part, parts);
}
