// The glue between the C loader and Arico Engine.
#include "base/threads.h"
#include "ui/tlg_overlay.h"
#include "platform/settings/tlg_settings.h"
#include "ui/tlg_keycaps.h"
#ifndef _WIN32
#include <utility>
#include <sys/resource.h>
#endif
#include "tlg_freeze.h"
#include "ui/tlg_fun.h"
#include "ui/tlg_lang.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <boost/asio/io_context.hpp>
#include <cstring>
#include <mutex>
#include <string>
#include <chrono>
#include <thread>
#include <vector>
#include <immintrin.h>
#include <SDL3/SDL.h>
#include "tlggpu.h"
#include "base/game.h"
#include "base/check.h"
#include "base/log.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"
#include "arico/diag/native_timeline.h" // VKB
#include "arico/diag/native_renderdoc.h" // VKB: TLG_RENDERDOC
#include "arico/diag/native_debug_server.h" // VKB
#include "arico/diag/native_dev_keys.h" // VKB
#include "base/guest_memory.h" // VKB
#include "arico/device/graphics_driver.h"
#include "arico/device/table_walk.h"
#include "arico/output/aa_hooks.h"
#include "arico/output/device_hooks.h"
#include "arico/device/frame_features.h"
#include "arico/device/frame_stream.h"
#include "arico/device/game_screen.h"
#include "arico/device/ray_lighting.h"
#include "arico/device/scene_objects.h"
#include "arico/output/frame_hooks.h"
#include "arico/output/screen.h"
#include "arico/output/vkb_presenter.h"
#include "arico/output/vkb_reflex.h"
#include "arico/vk/device_extension_hook.h"
#include "arico/vk/feature_calls.h"
#include "arico/vk/frame_stream_calls.h"
#include "arico/vk/pass_listener.h"
#include "arico/vk/ray_device.h"
#include "arico/vk/ray_recorder.h"
#include "arico/vk/scene_rules.h"
#include "arico/systems/native_game_time.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/settings.h"
#include "platform/window/sdl_window.h"
#include "ui/plug_in.h"
#include "ui/tlg_trophy.h"

#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId();
#endif
void TlgFreeze::NoteSlow(const char* what, std::uintptr_t address, double ms) {
#ifdef _WIN32
    const unsigned long thread = GetCurrentThreadId();
#else
    const unsigned long thread = 0;
#endif
    std::printf("SLOW: %.1f ms %s at %#llx, thread %lu\n", ms, what,
                static_cast<unsigned long long>(address), thread);
    std::fflush(stdout);
}

extern "C" {
int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);
// runtime_kernel.c: one clock for guest and GPU timestamps
uint64_t runtime_process_time_us(void);
uint64_t runtime_tsc_frequency(void);
int32_t* runtime_errno(void);
// runtime.c: exit counters (and the ISA site report), as on the guest's own exit
void runtime_report(void);
}

Frontend::WindowSDL* g_window = nullptr;

namespace {
/// The menu, the developer keys and the game's quit at the window's events
struct WindowUsers final : Frontend::WindowListener {
    void BeforeEvents(SDL_Window* window) override { TlgOverlay::UpdateTextInput(window); }
    bool DeveloperKey(const SDL_Event& event) override {
        static const bool dev_keys = Core::DevKeys::Enabled(true, Core::Diag::Raw("TLG_DEV_KEYS"));
        return dev_keys && event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && Core::DevKeys::Handle(event.key.key, event.key.mod);
    }
    bool HandleEvent(const SDL_Event& event) override { return TlgOverlay::HandleEvent(event); }
    bool CapturesInput() override { return TlgOverlay::CapturesInput(); }
    bool QuitRequested() override { return TlgQuit::Requested(); }
    void RequestQuit() override { TlgQuit::Request("window"); }
};
WindowUsers window_users;
} // namespace

namespace Libraries::Kernel { void RegisterEventQueue(Core::Loader::SymbolsResolver* sym); }

namespace {
struct Symbol {
    std::string nid, library, module;
    u64 address;
};
std::vector<Symbol> g_symbols;
} // namespace

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char* library, const char* module, SymbolType,
                                u64 address) {
    g_symbols.push_back({nid, library, module, address});
}
} // namespace Core::Loader

namespace Base {
u64 GameClock() {
    _mm_lfence(); // nothing before it may be measured after it
    const u64 ticks = __rdtsc();
    _mm_lfence();
    return ticks;
}
u64 GameClockRate() { return runtime_tsc_frequency(); }
u64 MicrosecondsRunning() { return runtime_process_time_us(); }

bool IsGameMemory(VAddr address, u64 bytes) {
    uintptr_t start = 0, end = 0;
    int mapped = 0;
    return runtime_memory_region(address, &start, &end, &mapped) && mapped && address >= start && address + bytes <= end;
}
void ReadGameMemory(VAddr address, void* out, u64 bytes) {
    for (u8* to = static_cast<u8*>(out); bytes != 0;) {
        uintptr_t start = 0, end = 0;
        int mapped = 0;
        if (!runtime_memory_region(address, &start, &end, &mapped)) {
            end = address + bytes;
        }
        const u64 piece = std::min<u64>(bytes, end - address);
        if (!mapped) {
            std::memset(to, 0, piece);
        } else if (!runtime_memory_read_backing(address, to, piece)) {
            std::memcpy(to, reinterpret_cast<const void*>(address), piece);
        }
        address += piece;
        to += piece;
        bytes -= piece;
    }
}
} // namespace Base

namespace {
// SDL video must be driven from one thread: the window lives on its own host thread.
std::thread g_window_thread;
std::mutex g_window_mutex;
std::condition_variable g_window_cv;
bool g_window_ready;
} // namespace

u32 TlgDisplayRefreshHz() {
    static const u32 hz = [] {
        const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(TlgGameDisplay());
        const u32 rate = mode && mode->refresh_rate > 0 ? u32(mode->refresh_rate + 0.5f) : 60;
        std::printf("GPU: vblank follows the display refresh rate, %u Hz\n", rate);
        return std::max<u32>(rate, 60);
    }();
    return hz;
}

#if defined(TLG_PGO_GENERATE) && defined(TLG_PGO_CLANG)
// Clang instrumentation (compiler-rt profile runtime): write (merging into the %m file) and
// reset, so the file sums the intervals like the GCC path below.
extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_reset_counters(void);
static void __gcov_dump(void) { __llvm_profile_write_file(); }
static void __gcov_reset(void) { __llvm_profile_reset_counters(); }
#elif defined(TLG_PGO_GENERATE)
extern "C" void __gcov_dump(void);
extern "C" void __gcov_reset(void);
#endif
#ifdef TLG_PGO_GENERATE
// Instrumented build (TLG_PGO=generate): the game often ends through _exit (watchdog, guest
// exit), which skips the profile write at exit. Write every 30 s and reset: the files sum the
// intervals.
static void StartProfileWriter() {
    std::thread([] {
        Base::NameThisThread("tlg:pgo");
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            __gcov_dump();
            __gcov_reset();
            std::printf("PGO: profile written\n");
        }
    }).detach();
}
#endif

bool TlgHdrStartup() {
    return TlgSettings::Get().startup_hdr;
}

// VKB: guest waits and signals of the runtime for the frame timeline capture (F9 frame profiler, F8 stall profiler); the runtime
// calls these through runtime_set_timeline_hooks (src/runtime.h), set in tlggpu_init.
extern "C" {
typedef struct RuntimeTimelineHooks {
    void (*wait_begin)(void);
    void (*wait_end)(const char* kind, const void* object, const char* name, uintptr_t caller);
    void (*signal)(int kind, const void* object);
} RuntimeTimelineHooks;
void runtime_set_timeline_hooks(const RuntimeTimelineHooks* hooks);
}
namespace {
thread_local u64 timeline_wait_start = 0;
u32 TimelineWaitKind(const char* kind) {
    if (!kind) return 6;
    if (!std::strncmp(kind, "condition", 9)) return 1;
    if (!std::strncmp(kind, "semaphore", 9)) return 2;
    if (!std::strncmp(kind, "sleep", 5)) return 3;
    if (!std::strncmp(kind, "event", 5)) return 4;
    if (!std::strncmp(kind, "mutex", 5)) return 5;
    return 6;
}
// The capture's object id. Semaphores (ids), files (descriptors) and sleeps (microseconds) give small numbers, not pointers: they get the wait kind in
// the top byte, so a semaphore and a file of the same number keep their own name and signals (a semaphore post is kind 7, its waits kind 2).
u64 TimelineObjectId(u32 wait_kind, const void* object) {
    const u64 id = reinterpret_cast<u64>(object);
    return id < (u64(1) << 32) ? id | (u64(wait_kind) << 56) : id;
}
void TimelineWaitBegin() {
    timeline_wait_start = Core::FrameTimeline::capture_active.load(std::memory_order_relaxed) ? Core::FrameTimeline::Now() : 0;
}
void TimelineWaitEnd(const char* kind, const void* object, const char* name, uintptr_t caller) {
    const u64 start = std::exchange(timeline_wait_start, 0);
    if (start == 0 || !Core::FrameTimeline::capture_active.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 end = Core::FrameTimeline::Now();
    if (end - start < 50'000) {
        return;
    }
    const u32 wait_kind = TimelineWaitKind(kind);
    const u64 id = TimelineObjectId(wait_kind, object);
    Core::FrameTimeline::Record(Core::FrameTimeline::GameWait, (end - start) | (u64(wait_kind) << 56), end, id);
    Core::FrameTimeline::Record(Core::FrameTimeline::GameWaitSite, static_cast<u64>(caller), end, id); // the stall profiler pairs this with the wait above
    Core::FrameTimeline::CaptureNote(id, name && name[0] ? name : (kind ? kind : ""));
}
void TimelineSignal(int kind, const void* object) {
    if (Core::FrameTimeline::capture_active.load(std::memory_order_relaxed)) {
        const u64 id = TimelineObjectId(kind == 7 ? 2 : 1, object);
        Core::FrameTimeline::Record(Core::FrameTimeline::GameSignal, static_cast<u64>(kind), Core::FrameTimeline::Now(), id);
    }
}

/// The one place where render features plug themselves into the renderer: Core::Vk::Register for a pass listener (arico/vk/pass_listener.h) or a device extension hook
/// (arico/vk/device_extension_hook.h). It runs once, before the Vulkan instance is made and before anything is recorded, which is when registering is allowed.
/// What is registered lives until the process ends. The order they are called in is with each of them.
void RegisterRenderFeatures() {
    bool all = true;
    for (Core::Vk::DeviceExtensionHook* hook : Core::Output::DeviceHooks()) {
        all &= Core::Vk::Register(*hook);
    }
    all &= Core::Vk::Register(Core::Vk::RayDevice::Hook());
    all &= Core::Vk::Register(Core::Output::AntialiasingListener());
    all &= Core::Vk::Register(Core::Output::AntialiasingStart());
    for (Core::Vk::ReportPart* part : Core::Output::ReportParts()) {
        all &= Core::Vk::Register(*part);
    }
    Core::Vk::SetSubmitIdSource(&VkbVulkan::Reflex::SubmitId);
    Core::Vk::SetSceneRules(&Core::Output::AntialiasingRules());
    Core::Vk::SetHdrPicture(&Core::Output::AntialiasingHdrPicture());
    Core::Device::SetFrameMarkers(&Core::Output::ReflexMarkers());
    Core::Device::SetFrameRules(&Core::Output::AntialiasingFrameRules());
    Core::Device::SetSceneReader(&Core::Vk::RayRecorder::Objects());
    Core::Device::SetRayLighting(&Core::Vk::RayRecorder::Lighting());
    Core::Device::SetFrameStream(&Core::Vk::StreamForFrame());
    Core::Device::SetGameScreen(&Core::Screen::ForEngine());
    Core::GraphicsDriver::AtEachFrame(&Core::NativeGameTime::NoteClock);
    TlgUi::PlugIn();
    ASSERT_MSG(all, "a render feature is registered twice");
}
} // namespace

extern "C" int tlggpu_init(const TlgGpuConfig* config) {
    {
        const RuntimeTimelineHooks hooks{&TimelineWaitBegin, &TimelineWaitEnd, &TimelineSignal};
        runtime_set_timeline_hooks(&hooks);
    }
    TlgSettings::Load();
#ifdef TLG_PGO_GENERATE
    StartProfileWriter();
#endif
#ifdef _WIN32
    if (config->user_dir && !Core::Diag::Current("TLG_GPU_USER_DIR")) _putenv_s("TLG_GPU_USER_DIR", config->user_dir);
#else
    if (config->user_dir) setenv("TLG_GPU_USER_DIR", config->user_dir, 0);
#endif
    Base::game_serial = config->serial ? config->serial : "UNKNOWN"; // names the files of the game's hooks
    Base::game_title = config->title ? config->title : "";
    Base::game_supports_hdr = (config->psf_attributes & (1u << 29)) != 0;
    // VKB: the runtime maps the game's memory from 64 GiB (runtime_memory.c USER_MIN); the backend's heap checks (arico/device/guest_memory.h) use it
    Core::g_guest_heap = {0x1000000000ull, 0x10000000000ull, 0x1000000000ull, 0x10000000000ull};
    Core::DevKeys::InstallHooks(); // the glitch marker's and the frame walk's screenshots, toasts and thumbnails
    Core::DebugServer::StartFiles(); // the crash folder and the counter files in user/log: every run, no port
    // VKB: the debug server (development; TLG_DEBUG_SERVER_PORT, JSON endpoints, arico/diag/native_debug_server.cpp)
    if (const char* port = Core::Diag::Raw("TLG_DEBUG_SERVER_PORT"); port && std::atoi(port) > 0) {
        Core::DebugServer::Start(static_cast<u16>(std::atoi(port)));
    }
    const std::string title = config->title ? config->title : "The Last Guardian";
    const s32 width = config->width, height = config->height;
    g_window_thread = std::thread([title, width, height] {
        Base::NameThisThread("tlg:window");
        auto* window = new Frontend::WindowSDL(width, height, title.c_str(), window_users);
        {
            std::scoped_lock lock{g_window_mutex};
            g_window = window;
            g_window_ready = true;
        }
        g_window_cv.notify_all();
        while (window->PollEvents()) {
            SDL_Delay(2);
        }
        LOG_INFO(Frontend, "Window closed by user");
        runtime_report();
        std::fflush(stdout);
        std::_Exit(0);
    });
    g_window_thread.detach();
    {
        std::unique_lock lock{g_window_mutex};
        g_window_cv.wait(lock, [] { return g_window_ready; });
    }
    VideoCore::LoadRenderDoc(); // TLG_RENDERDOC=1 (arico/diag/native_renderdoc.cpp): before the renderer makes its Vulkan instance
    Core::Loader::SymbolsResolver resolver;
    RegisterRenderFeatures();
    VkbVulkan::g_presenter = std::make_unique<VkbVulkan::Presenter>(*g_window);
    Core::GraphicsDriver::Register(&resolver);
    Core::Screen::Start(Core::Settings::ScreenWidth(), Core::Settings::ScreenHeight());
    Core::Screen::Register(&resolver);
    return 0;
}

namespace Libraries::Kernel { void StartKernelService(); }
extern "C" void tlggpu_register_kernel(void) {
    Libraries::Kernel::StartKernelService();
    Core::Loader::SymbolsResolver resolver;
    Libraries::Kernel::RegisterEventQueue(&resolver);
}

extern "C" uintptr_t tlggpu_resolve(const char* scoped_nid) {
    const char* hash = std::strchr(scoped_nid, '#');
    const size_t length = hash ? size_t(hash - scoped_nid) : std::strlen(scoped_nid);
    for (const auto& symbol : g_symbols) {
        if (symbol.nid.size() == length && !std::memcmp(symbol.nid.data(), scoped_nid, length)) {
            return uintptr_t(symbol.address);
        }
    }
    return 0;
}

extern "C" int tlggpu_handle_fault(void* ucontext, void* address) {
    // tlg: the freeze report shows threads stuck in a page-protection fault (and how many).
    TlgFreeze::faults_in_progress.fetch_add(1, std::memory_order_relaxed);
    int handled;
    {
        TlgFreeze::WaitScope wait{"GPU page fault handler", address};
        handled = Core::Program::TableWalk::OnFault(ucontext, address) ? 1 : 0;
    }
    TlgFreeze::faults_in_progress.fetch_sub(1, std::memory_order_relaxed);
    TlgFreeze::faults_handled.fetch_add(handled, std::memory_order_relaxed);
    return handled;
}

extern "C" void tlggpu_set_guest_image(std::uintptr_t base, std::uint64_t size) {
    TlgFreeze::guest_size.store(size);
    TlgFreeze::guest_base.store(base);
}

extern "C" void tlggpu_set_wait_hooks(TlgGpuWaitBegin begin, TlgGpuWaitEnd end) {
    TlgFreeze::end_hook.store(end);
    TlgFreeze::begin_hook.store(begin);
}

extern "C" void tlggpu_frame_counters(TlgGpuFrameCounters* out) {
    out->submitted = TlgFreeze::flips_submitted.load(std::memory_order_relaxed);
    out->shown = TlgFreeze::flips_shown.load(std::memory_order_relaxed);
    out->presented = TlgFreeze::presents.load(std::memory_order_relaxed);
    out->vblanks = TlgFreeze::vblanks.load(std::memory_order_relaxed);
    out->faults_in_progress = TlgFreeze::faults_in_progress.load(std::memory_order_relaxed);
    out->faults_handled = TlgFreeze::faults_handled.load(std::memory_order_relaxed);
    out->loads_waiting = TlgFreeze::loads_waiting.load(std::memory_order_relaxed);
}

extern "C" unsigned tlggpu_symbol_count(void) {
    return unsigned(g_symbols.size());
}

// Kernel service thread: runs boost::asio timers for equeue timer events.
namespace Libraries::Kernel {
boost::asio::io_context io_context;
static std::mutex m_asio_req;
static std::condition_variable_any cv_asio_req;
static std::atomic<u32> asio_requests;
static std::jthread service_thread;

void KernelSignalRequest() {
    std::unique_lock lock{m_asio_req};
    ++asio_requests;
    cv_asio_req.notify_one();
}

static void KernelServiceThread(std::stop_token stoken) {
    Base::NameThisThread("tlg:kernel_service");
    while (!stoken.stop_requested()) {
        {
            std::unique_lock lock{m_asio_req};
            cv_asio_req.wait(lock, stoken, [] { return asio_requests != 0; });
        }
        if (stoken.stop_requested()) break;
        io_context.run();
        io_context.restart();
        asio_requests = 0;
    }
}

void StartKernelService() {
    service_thread = std::jthread{KernelServiceThread};
}

int* PS4_SYSV_ABI __Error() {
    return runtime_errno();
}
} // namespace Libraries::Kernel

extern "C" void tlggpu_overlay_notice(const char* text, float seconds) {
    TlgOverlay::Notice(text ? text : "", seconds);
}

// The controller the game reads changed (runtime_pad.c): Xbox-style or not, for Button icons: Automatic.
extern "C" void tlggpu_pad_kind(int xbox) {
    TlgSettings::Get().pad_is_xbox = xbox != 0;
    std::printf("Button icons: controller in use is %s\n", xbox ? "Xbox" : "PlayStation");
}

// Keyboard/mouse or controller used last (runtime_pad.c), for Button icons: Automatic (issue #136).
extern "C" void tlggpu_input_device(int kbm) {
    TlgSettings::Get().input_kbm = kbm != 0;
    std::printf("Button icons: input in use is %s\n", kbm ? "keyboard and mouse" : "the controller");
}

// The remaps as the hint pictures need them (runtime_pad.c report_button_maps).
extern "C" void tlggpu_button_maps(const char* keys, const char* pad) {
    TlgKeycaps::SetMaps(keys ? keys : "", pad ? pad : "");
}

extern "C" void tlggpu_pad_game_buttons(uint32_t buttons) {
    TlgOverlay::SetGameButtons(buttons);
}

extern "C" int tlggpu_photo_takes_pad(uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry) {
    return TlgFun::PhotoTakesPad(lx, ly, rx, ry) ? 1 : 0;
}

extern "C" int tlggpu_overlay_captures_input(void) {
    return TlgOverlay::CapturesInput() ? 1 : 0;
}

extern "C" void tlggpu_audio_settings(TlgGpuAudioSettings* out) {
    const auto& s = TlgSettings::Get();
    out->surround = s.audio_surround ? 1 : 0;
    std::snprintf(out->device, sizeof(out->device), "%s", s.audio_device.Get().c_str());
}

extern "C" int tlggpu_audio_muted(void) {
    return TlgSettings::Get().audio_mute ? 1 : 0;
}

extern "C" int tlggpu_rumble(void) {
    return TlgSettings::Get().rumble ? 1 : 0;
}

extern "C" void tlggpu_input_settings(TlgGpuInputSettings* out) {
    const auto& s = TlgSettings::Get();
    out->mouse_enabled = s.mouse_enabled ? 1 : 0;
    out->invert_y = s.mouse_invert_y ? 1 : 0;
    out->sensitivity = s.mouse_sensitivity;
    std::snprintf(out->key_map, sizeof(out->key_map), "%s", s.key_map.Get().c_str());
}

extern "C" void tlggpu_trophy_setup(const void* trp, uint64_t trp_size, const void* npbind, uint64_t npbind_size,
                                    const char* store, int language) {
    const auto* t = static_cast<const unsigned char*>(trp);
    const auto* n = static_cast<const unsigned char*>(npbind);
    TlgTrophy::Setup(t ? std::vector<unsigned char>(t, t + trp_size) : std::vector<unsigned char>{},
                     n ? std::vector<unsigned char>(n, n + npbind_size) : std::vector<unsigned char>{},
                     store ? store : "trophies.txt", language);
}

extern "C" int tlggpu_trophy_unlock(int id, int* platinum) {
    return TlgTrophy::Unlock(id, platinum) ? 1 : 0;
}

extern "C" void tlggpu_trophy_flags(uint32_t flags[4]) {
    TlgTrophy::UnlockFlags(flags);
}

extern "C" int tlggpu_trophy_count(void) {
    return TlgTrophy::Count();
}

extern "C" int tlggpu_trophy_next_locked(void) {
    return TlgTrophy::NextLocked();
}
