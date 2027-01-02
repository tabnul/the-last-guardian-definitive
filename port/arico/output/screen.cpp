// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/output/screen.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "arico/device/game_screen.h"
#include "arico/device/native_display.h"
#include "arico/device/native_frame_events.h"
#include "arico/device/native_presenter.h"
#include "arico/diag/native_flight.h"
#include "arico/diag/native_prof.h"
#include "arico/diag/native_test_delay.h"
#include "arico/diag/settings.h"
#include "arico/diag/switch_reader.h"
#include "arico/output/frame_statistics.h"
#include "arico/output/native_capture.h"
#include "arico/output/vkb_presenter.h"
#include "arico/vk/native_vkb_shader_store.h"
#include "base/check.h"
#include "base/log.h"
#include "base/threads.h"
#include "core/libraries/kernel/equeue.h"
#include "tlg_freeze.h"
#include "platform/settings/tlg_graphics.h"
#include "platform/settings/tlg_settings.h"

namespace Core::Screen {
namespace {

using Clock = std::chrono::steady_clock;
using VkbVulkan::g_presenter;
namespace Kernel = Libraries::Kernel;

/// The thread that hands pictures to the graphics card and the screen. What can block there never holds up the screen thread's refreshes.
class PresentThread {
public:
    void Start() {
        if (Core::Diag::On("TLG_PRESENT_THREAD", true)) {
            thread = std::jthread([this](std::stop_token stop) { Run(stop); });
        }
    }
    void Do(std::function<void()> work) { Take(std::move(work), false); }
    /// Only when nothing else waits (showing the last picture again is pointless while new ones are queued).
    void DoWhenIdle(std::function<void()> work) { Take(std::move(work), true); }

private:
    void Take(std::function<void()> work, bool only_idle) {
        if (!thread.joinable()) {
            work();
            return;
        }
        {
            std::scoped_lock lock{mutex};
            if (only_idle && (busy || !queue.empty())) {
                return;
            }
            queue.push_back(std::move(work));
        }
        wake.notify_one();
    }
    void Run(std::stop_token stop) {
        Base::NameThisThread("tlg:Present");
        while (true) {
            std::function<void()> work;
            {
                std::unique_lock lock{mutex};
                busy = false;
                FLIGHT_SCOPE("present: waiting for a request");
                if (!wake.wait(lock, stop, [this] { return !queue.empty(); })) {
                    return;
                }
                work = std::move(queue.front());
                queue.pop_front();
                busy = true;
            }
            FLIGHT_SCOPE("present: running a request");
            work();
        }
    }

    std::mutex mutex;
    std::condition_variable_any wake;
    std::deque<std::function<void()>> queue;
    bool busy{};
    std::jthread thread; ///< last: it ends before what it uses
};

/// The frame limit of the moment. The menu changes it while the game runs; TLG_FPS_LIMIT and the uncapped presets have a fixed one.
class FrameLimit {
public:
    u32 Now() {
        const auto& settings = TlgSettings::Get();
        // The fixes in the game's scripts set this lock (app/tlg_lua.cpp): 30 while the game's slow motion runs (s06 tail catch, s10 falling bridge; above 30 FPS
        // the catch can be missed and the game waits forever), the s14 column slide and the credits' rate. It goes before every other limit.
        const u32 lock = settings.credits_fps_lock;
        if (fixed && (lock != 0) != lock_over_fixed) {
            lock_over_fixed = lock != 0;
            std::printf("VideoOut: game-fix frame lock %s the fixed limit (TLG_FPS_LIMIT)\n", lock_over_fixed ? "overrides" : "no longer overrides");
        }
        if (lock) {
            return lock;
        }
        if (fixed) {
            return Core::Settings::FrameLimit();
        }
        if (const u32 menu = u32(TlgGraphics::PresentLimit(settings.fps_limit, settings.applied_engine_fps)); menu) {
            return menu;
        }
        // "Unlimited" with the 480 Hz refresh (TLG_FPS=unlocked): the preset's limit (the display's refresh, at most 120)
        if (Core::Settings::VblankRate() == 480) {
            return Core::Settings::FrameLimit();
        }
        // the launcher's modes run a faster refresh than the engine (240 Hz; unlocked 1000 Hz): the limit is the engine's rate
        return u32(TlgGraphics::UnlimitedPresentLimit(settings.applied_engine_fps, int(Core::Settings::VblankRate())));
    }

private:
    const bool fixed = Core::Diag::IsSet("TLG_FPS_LIMIT");
    bool lock_over_fixed{};
};

struct Buffer {
    s32 set{-1}; ///< -1: this number is free
    VAddr address{};
};
struct Set {
    bool used{};
    BufferSettings settings{};
};

struct State {
    ScreenSize size{};
    std::atomic<bool> open{};
    std::atomic<bool> hdr{};
    std::atomic<s32> flip_rate{};
    /// 1 while a buffer waits for the screen or is on it. The game's frame code and the flips read and write these words.
    std::array<volatile u64, MaxBuffers> labels{};

    std::mutex mutex; ///< for the rest of this block
    std::array<Buffer, MaxBuffers> buffers{};
    std::array<Set, MaxSets> sets{};
    FlipState flips{};
    std::vector<s64> queues; ///< the game's event queues that are told about flips

    PresentThread present;
    std::jthread screen; ///< last: it ends before what it uses
};
std::unique_ptr<State> state;

void FreeLabel(u32 buffer) {
    state->labels[buffer] = 0;
    Core::NativeDisplay::Release(buffer);
}

/// Hands a finished picture to the present thread.
void Present(VkbVulkan::Frame* frame, bool again) {
    state->present.Do([frame, again, hdr = state->hdr.load()] {
        g_presenter->SetHDR(hdr);
        if (const std::string shot = Core::TestDelay::XShotPath(again); !shot.empty()) {
            TlgCapture::RequestScreenshotTo(shot);
        }
        g_presenter->Present(frame);
        TlgFreeze::presents.fetch_add(1, std::memory_order_relaxed);
    });
}

/// Shows a flip of the queue and tells the game (the screen thread).
void ShowFlip(const Core::NativePresenter::Request& flip) {
    auto* const frame = static_cast<VkbVulkan::Frame*>(flip.frame);
    if (flip.extra) { // only shown: the game's flip state, its events and its display buffers are untouched
        Present(frame, true);
        return;
    }
    TlgFreeze::flips_shown.fetch_add(1, std::memory_order_relaxed);
    Present(frame, false);
    Core::Vkb::ShaderStore::NoteFrame(); // TLG_SHADER_BUILD_STATS=1: the frame time and the shaders built in it (else nothing)
    Core::FrameStatistics::NoteFlip();

    std::vector<s64> queues;
    {
        std::scoped_lock lock{state->mutex};
        auto& flips = state->flips;
        ++flips.shown;
        flips.shown_at_us = Base::MicrosecondsRunning();
        flips.shown_at_clock = Base::GameClock();
        flips.argument = flip.flip_arg;
        flips.buffer = flip.index;
        flips.waiting_for_card -= flip.eop;
        --flips.waiting;
        queues = state->queues;
    }
    for (const s64 id : queues) {
        if (auto* queue = Kernel::GetEqueue(id)) {
            queue->TriggerEvent(FlipEvent, Kernel::OrbisKernelEvent::Filter::VideoOut, reinterpret_cast<void*>(FlipNews(flip.flip_arg)));
        }
    }
    // The buffer the screen had before is free again
    if (const s32 before = Core::NativePresenter::NoteShown(flip.index); before != -1) {
        FreeLabel(static_cast<u32>(before));
    }
}

/// No flip came: a black picture before the game opens the screen, the last one again while a menu or dialog needs it.
void ShowSomething() {
    if (!state->open) {
        state->present.DoWhenIdle([] { g_presenter->Present(g_presenter->PrepareBlankFrame(true), false, false); });
    } else if (VkbVulkan::Presenter::MustKeepDrawing()) {
        state->present.DoWhenIdle([] {
            if (auto* const frame = g_presenter->PrepareLastFrame()) {
                g_presenter->Present(frame, true);
            }
        });
    }
}

/// The screen thread: one round per refresh. The queue of flips, the slots of the frame limit and what is on screen belong to device/native_presenter.h.
void RunScreen(std::stop_token stop) {
    namespace Queue = Core::NativePresenter;
    Base::NameThisThread("tlg:Screen");
    const std::chrono::nanoseconds refresh(1000000000 / Core::Settings::VblankRate());
    Base::RoundTimer timer{refresh};
    Base::TickWaiter sleeper;
    FrameLimit frame_limit;
    Queue::SetFrameLimit(frame_limit.Now(), Clock::now());
    std::printf("VideoOut: vblank %u Hz, frame limit %u FPS\n", Core::Settings::VblankRate(), Queue::FrameLimit());

    for (u64 round = 0; !stop.stop_requested(); ++round) {
        if (const u32 limit = frame_limit.Now(); limit != Queue::FrameLimit()) {
            Queue::SetFrameLimit(limit, Clock::now());
            std::printf("VideoOut: frame limit %u FPS\n", limit);
        }
        timer.Begin();
        const auto now = Clock::now();
        const auto next_refresh = now + refresh;
        const s32 flip_rate = state->flip_rate;
        if (Queue::SlotOpen(now) && round % static_cast<u32>(flip_rate + 1) == 0) {
            if (Queue::Request flip; Queue::TryTake(flip)) {
                Queue::NoteTaken(now);
                ShowFlip(flip);
            } else {
                Queue::NoteStarved();
                if (timer.Left().count() < 0) { // not faster than the refresh
                    ShowSomething();
                }
            }
        }
        TlgFreeze::vblanks.fetch_add(1, std::memory_order_relaxed);

        if (!Queue::ShowBetweenVblanks() || flip_rate != 0) {
            timer.End();
            continue;
        }
        // With a frame limit a flip is shown as soon as it is there and its slot has come, not only at the next refresh
        while (!stop.stop_requested() && Queue::WaitForRequest(next_refresh)) {
            if (const auto slot = Queue::NextSlot(); Clock::now() < slot) {
                if (slot >= next_refresh) {
                    break;
                }
                sleeper.SleepUntil(slot);
            }
            const auto taken_at = Clock::now();
            if (Queue::Request flip; Queue::TryTake(flip)) {
                Queue::NoteTaken(taken_at);
                ShowFlip(flip);
            }
        }
        sleeper.SleepUntil(next_refresh);
    }
}

/// The settings and the address of a display buffer; false when the number is free.
bool Find(s32 buffer, Texels& texels, VAddr& address) {
    std::scoped_lock lock{state->mutex};
    if (buffer < 0 || buffer >= static_cast<s32>(MaxBuffers) || state->buffers[buffer].set < 0) {
        return false;
    }
    texels = state->sets[state->buffers[buffer].set].settings.texels;
    address = state->buffers[buffer].address;
    return true;
}

/// Prepares the picture on this thread (the presenter does one at a time) and puts it into the queue.
s32 Queue(s32 buffer, s64 argument, bool after_work) {
    Texels texels{};
    VAddr address{};
    if (buffer != -1 && !Find(buffer, texels, address)) {
        LOG_ERROR(Lib_VideoOut, "a flip to display buffer {}, which does not exist", buffer);
        return WrongBuffer;
    }
    {
        std::scoped_lock lock{state->mutex};
        auto& flips = state->flips;
        if (buffer != -1 && flips.waiting > MostWaiting) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return TooManyFlips;
        }
        flips.waiting_for_card += after_work;
        ++flips.waiting;
        flips.asked_at_clock = Base::GameClock();
    }
    TlgFreeze::flips_submitted.fetch_add(1, std::memory_order_relaxed);

    TLG_PROF_LEVEL("present.submit_flip", 1);
    VkbVulkan::Frame* const frame = buffer == -1 ? g_presenter->PrepareBlankFrame(false) : g_presenter->PrepareFrame(texels, address);
    TLG_PROF("present.push_request");
    Core::NativePresenter::Push({.frame = frame, .flip_arg = argument, .index = buffer, .eop = after_work});
    return Ok;
}

void LogSettings(const char* what, s32 number, s32 count, const BufferSettings& s) {
    LOG_INFO(Lib_VideoOut, "{} {} ({} buffers): {}, {}x{}, {} texels a line, {}, option {:#x}", what, number, count, NameOf(s.texels), s.width, s.height, s.pitch,
             s.order == 0 ? "in tiles" : "in lines", s.option);
}
s32 Refuse(s32 answer, const BufferSettings& s) {
    LOG_ERROR(Lib_VideoOut, "display buffer settings refused ({:#x}): {}x{}, {} texels a line, order {}, shape {}", static_cast<u32>(answer), s.width, s.height, s.pitch,
              s.order, s.shape);
    return answer;
}
/// (the state's lock is held)
bool SetInUse(s32 set) {
    const bool used = set >= 0 && set < static_cast<s32>(MaxSets) && state->sets[set].used;
    if (!used) {
        LOG_ERROR(Lib_VideoOut, "there is no set of display buffers with number {}", set);
    }
    return used;
}

} // namespace

void Start(u32 width, u32 height) {
    state = std::make_unique<State>();
    const s32 w = static_cast<s32>(width), h = static_cast<s32>(height);
    state->size = {.width = w, .height = h, .pane_width = w, .pane_height = h};
    state->present.Start();
    state->screen = std::jthread(RunScreen);
}

s32 Open() {
    if (state->open.exchange(true)) {
        return InUse;
    }
    Core::NativeDisplay::SetLabels(state->labels.data());
    return TheScreen;
}

void Close() {
    std::vector<s64> queues;
    {
        std::scoped_lock lock{state->mutex};
        state->open = false;
        state->flip_rate = 0;
        Core::NativePresenter::Reset();
        for (u32 i = 0; i < MaxBuffers; ++i) {
            FreeLabel(i);
        }
        state->buffers = {};
        state->sets = {};
        state->flips = {};
        queues.swap(state->queues);
    }
    for (const s64 id : queues) {
        if (auto* queue = Kernel::GetEqueue(id)) {
            queue->RemoveEvent(FlipEvent, Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
}

bool IsOpen() { return state->open; }
ScreenSize Size() { return state->size; }

s32 AddBuffers(s32 first, const void* const* addresses, s32 count, const BufferSettings& settings) {
    std::scoped_lock lock{state->mutex};
    s32 set = 0;
    while (set < static_cast<s32>(MaxSets) && state->sets[set].used) {
        ++set;
    }
    if (set == static_cast<s32>(MaxSets)) {
        return NoFreeSet;
    }
    if (!Fits(first, count)) {
        LOG_ERROR(Lib_VideoOut, "{} display buffers from number {} on are more than the screen has room for", count, first);
        return WrongValue;
    }
    for (s32 i = first; i < first + count; ++i) {
        if (state->buffers[i].set != -1) {
            return BufferTaken;
        }
    }
    if (const s32 answer = Check(settings); answer != Ok) {
        return Refuse(answer, settings);
    }
    LogSettings("display buffers from number", first, count, settings);
    state->sets[set] = {.used = true, .settings = settings};
    for (s32 i = 0; i < count; ++i) {
        const VAddr address = reinterpret_cast<VAddr>(addresses[i]);
        state->buffers[first + i] = {.set = set, .address = address};
        FreeLabel(static_cast<u32>(first + i));
        LOG_INFO(Lib_VideoOut, "display buffer {} at {:#x}", first + i, address);
    }
    return set;
}

s32 RemoveBuffers(s32 set) {
    std::scoped_lock lock{state->mutex};
    if (!SetInUse(set)) {
        return WrongValue;
    }
    state->sets[set].used = false;
    for (auto& buffer : state->buffers) {
        if (buffer.set == set) {
            buffer.set = -1;
        }
    }
    return Ok;
}

s32 ChangeBuffers(s32 set, const BufferSettings& settings) {
    std::scoped_lock lock{state->mutex};
    if (!SetInUse(set)) {
        return WrongValue;
    }
    if (const s32 answer = Check(settings); answer != Ok) {
        return Refuse(answer, settings);
    }
    LogSettings("new settings for set", set, 0, settings);
    state->sets[set].settings = settings;
    return Ok;
}

void SetFlipRate(s32 every) { state->flip_rate = std::max(every, 0); }

s32 TellQueue(s64 id, void* user_data) {
    auto* const queue = Kernel::GetEqueue(id);
    if (!queue) {
        return WrongQueue;
    }
    Kernel::EqueueEvent event{};
    event.event.ident = FlipEvent;
    event.event.filter = Kernel::OrbisKernelEvent::Filter::VideoOut;
    event.event.flags = Kernel::OrbisKernelEvent::Flags::Add;
    event.event.udata = user_data;
    queue->AddEvent(event);
    std::scoped_lock lock{state->mutex};
    state->queues.push_back(id);
    return Ok;
}

FlipState Flips() {
    std::scoped_lock lock{state->mutex};
    return state->flips;
}

s32 Show(s32 buffer, s64 argument) { return Queue(buffer, argument, false); }

void SetHdr(bool hdr) { state->hdr = hdr; }

namespace {
static_assert(Device::GameScreen::Ok == Ok && Device::GameScreen::WrongScreen == WrongScreen && Device::GameScreen::TooManyFlips == TooManyFlips);

struct EngineScreen final : Device::GameScreen {
    s32 ShowAfterWork(s32 screen, u32 buffer, s64 argument) override {
        if (screen != TheScreen) {
            return WrongScreen;
        }
        if (buffer >= MaxBuffers) {
            return WrongBuffer;
        }
        Core::NativeFrameEvents::SubscribeOnce(Core::NativeFrameEvents::FlipReadyId, [buffer, argument](u32) {
            ASSERT_MSG(state->labels[buffer] == 1, "a flip came out of order: display buffer {} is not waiting for the screen", buffer);
            const s32 answer = Queue(static_cast<s32>(buffer), argument, true);
            ASSERT_MSG(answer == Ok, "the flip at the end of a frame's work was refused: {:#x}", static_cast<u32>(answer));
        });
        return Ok;
    }

    u64 LabelAddress(u32 buffer) override { return reinterpret_cast<u64>(&state->labels[buffer]); }

    bool ShowAgain(s32 buffer) override {
        Texels texels{};
        VAddr address{};
        if (!state->open || !Find(buffer, texels, address)) {
            return false;
        }
        VkbVulkan::Frame* const frame = g_presenter->PrepareFrame(texels, address);
        Core::NativePresenter::Push({.frame = frame, .index = buffer, .extra = true});
        return true;
    }
};
} // namespace

Device::GameScreen& ForEngine() {
    static EngineScreen screen;
    return screen;
}

} // namespace Core::Screen
