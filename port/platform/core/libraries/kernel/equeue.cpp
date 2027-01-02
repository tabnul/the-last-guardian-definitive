// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <thread>

#include "base/check.h"
#include "base/log.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "base/game.h"
#include "core/libraries/libs.h"
#include "switches.h"
#include "tlg_freeze.h"
#include "base/threads.h"
#include "platform/native_intrin.h"
#include "platform/core/libraries/kernel/lock_retry.h"
#include <cstdlib>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <string>

namespace Libraries::Kernel {

extern boost::asio::io_context io_context;
extern void KernelSignalRequest();

static std::unordered_map<s32, EqueueInternal*> kqueues;
// The game makes its event queues on several threads while others already wait on theirs: a table that grows under a reader crashed the start (seen once).
static std::shared_mutex kqueues_mutex;

/// The queue of a handle, nullptr: none. (A queue the game deletes while it is used is the game's own mistake, as on the console.)
static EqueueInternal* FindQueue(s32 eq) {
    std::shared_lock lock{kqueues_mutex};
    const auto it = kqueues.find(eq);
    return it != kqueues.end() ? it->second : nullptr;
}
static void AddQueue(s32 eq, EqueueInternal* queue) {
    std::unique_lock lock{kqueues_mutex};
    kqueues[eq] = queue;
}
static EqueueInternal* TakeQueue(s32 eq) {
    std::unique_lock lock{kqueues_mutex};
    const auto it = kqueues.find(eq);
    if (it == kqueues.end()) {
        return nullptr;
    }
    EqueueInternal* const queue = it->second;
    kqueues.erase(it);
    return queue;
}
static constexpr auto HrTimerSpinlockThresholdNs = 1200000u;

EqueueInternal* GetEqueue(OrbisKernelEqueue eq) {
    EqueueInternal* const queue = FindQueue(eq);
    if (queue == nullptr) {
        return nullptr;
    }
    return queue;
}

static void HrTimerCallback(OrbisKernelEqueue eq, const OrbisKernelEvent& kevent) {
    if (EqueueInternal* const queue = FindQueue(eq); queue != nullptr) {
        queue->TriggerEvent(kevent.ident, OrbisKernelEvent::Filter::HrTimer, kevent.udata);
    }
}

// Events are uniquely identified by id and filter.
bool EqueueInternal::AddEvent(EqueueEvent& event) {
    // Save id and filter before event is moved into m_events.
    const u64 id = event.event.ident;
    const auto filter = event.event.filter;

    {
        std::scoped_lock lock{m_mutex};

        // Calculate timer interval
        if (event.event.filter == OrbisKernelEvent::Filter::HrTimer) {
            // Retrieve inputted time, this is stored in the bintime format.
            OrbisKernelBintime* time = reinterpret_cast<OrbisKernelBintime*>(event.event.data);

            // Convert the bintime format to a timespec.
            OrbisKernelTimespec ts;
            ts.tv_sec = time->sec;
            ts.tv_nsec = (1000000000 * (time->frac >> 32)) >> 32;

            // Then use the timespec to set the timer interval.
            event.timer_interval = std::chrono::nanoseconds(ts.tv_nsec + ts.tv_sec * 1000000000);
        }

        // First, check if there's already an event with the same id and filter.
        const auto& find_it = std::ranges::find_if(m_events, [id, filter](auto& ev) {
            return ev.event.ident == id && ev.event.filter == filter;
        });
        // If there is a duplicate event, we need to update that instead.
        if (find_it != m_events.cend()) {
            // Specifically, update user data and timer_interval.
            // Trigger status and event data should remain intact.
            auto& old_event = *find_it;
            old_event.timer_interval = event.timer_interval;
            old_event.event.udata = event.event.udata;
            return true;
        }

        // Clear input data from event.
        event.event.data = 0;

        // Remove add flag from event
        event.event.flags &= ~OrbisKernelEvent::Flags::Add;

        // Clear flag is appended internally.
        event.event.flags |= OrbisKernelEvent::Flags::Clear;

        const auto& it = std::ranges::find(m_events, event);
        if (it != m_events.cend()) {
            *it = std::move(event);
        } else {
            m_events.emplace_back(std::move(event));
        }
    }

    // Schedule callbacks for timer events
    if (filter == OrbisKernelEvent::Filter::HrTimer) {
        return this->ScheduleEvent(id, OrbisKernelEvent::Filter::HrTimer, HrTimerCallback);
    }

    return true;
}

bool EqueueInternal::ScheduleEvent(u64 id, s16 filter,
                                   void (*callback)(OrbisKernelEqueue, const OrbisKernelEvent&)) {
    std::scoped_lock lock{m_mutex};

    const auto& it = std::ranges::find_if(m_events, [id, filter](auto& ev) {
        return ev.event.ident == id && ev.event.filter == filter;
    });
    if (it == m_events.cend()) {
        return false;
    }

    const auto& event = *it;
    ASSERT(event.event.filter == OrbisKernelEvent::Filter::HrTimer);

    it->timer = std::make_unique<boost::asio::steady_timer>(io_context, event.timer_interval);

    it->timer->async_wait(
        [this, event_data = event.event, callback](const boost::system::error_code& ec) {
            if (ec) {
                if (ec != boost::system::errc::operation_canceled) {
                    LOG_ERROR(Kernel_Event, "Timer callback error: {}", ec.message());
                } else {
                    // Timer was cancelled (removed) before it triggered
                    LOG_DEBUG(Kernel_Event, "Timer cancelled");
                }
                return;
            }
            callback(this->m_handle, event_data);
        });
    KernelSignalRequest();

    return true;
}

bool EqueueInternal::RemoveEvent(u64 id, s16 filter) {
    bool has_found = false;
    std::scoped_lock lock{m_mutex};

    const auto& it = std::ranges::find_if(m_events, [id, filter](auto& ev) {
        return ev.event.ident == id && ev.event.filter == filter;
    });
    if (it != m_events.cend()) {
        m_events.erase(it);
        has_found = true;
    }
    return has_found;
}

int EqueueInternal::WaitForEvents(OrbisKernelEvent* ev, int num, const OrbisKernelUseconds* timo) {
    if (timo != nullptr && *timo == 0) {
        // Effectively acts as a poll; only events that have already
        // arrived at the time of this function call can be received
        return GetTriggeredEvents(ev, num);
    }
    const auto micros = timo ? *timo : 0u;

    if (HasSmallTimer()) {
        // If a small timer is set, just wait for it to expire.
        return WaitForSmallTimer(ev, num, micros);
    }

    int count = 0;

    const auto predicate = [&] {
        count = GetTriggeredEvents(ev, num);
        return count > 0;
    };

    if (micros == 0) {
        // Wait indefinitely for events
        std::unique_lock lock{m_mutex};
        m_cond.wait(lock, predicate);
    } else {
        // Wait up until the timeout value
        std::unique_lock lock{m_mutex};
        m_cond.wait_for(lock, std::chrono::microseconds(micros), predicate);
    }

    return count;
}

bool EqueueInternal::TriggerEvent(u64 ident, s16 filter, void* trigger_data) {
    bool has_found = false;
    {
        std::scoped_lock lock{m_mutex};
        for (auto& event : m_events) {
            if (event.event.ident == ident && event.event.filter == filter) {
                if (filter == OrbisKernelEvent::Filter::VideoOut) {
                    event.TriggerDisplay(trigger_data);
                } else if (filter == OrbisKernelEvent::Filter::HrTimer) {
                    event.TriggerTimer();
                } else {
                    event.Trigger(trigger_data);
                }
                has_found = true;
            }
        }
    }
    m_cond.notify_one();
    return has_found;
}

int EqueueInternal::GetTriggeredEvents(OrbisKernelEvent* ev, int num) {
    int count = 0;
    for (auto it = m_events.begin(); it != m_events.end();) {
        if (it->IsTriggered()) {
            ev[count++] = it->event;
            if (it->event.flags & OrbisKernelEvent::Flags::Clear) {
                it->Clear();
            }
            if (it->event.flags & OrbisKernelEvent::Flags::OneShot) {
                it = m_events.erase(it);
            } else {
                ++it;
            }

            if (count == num) {
                break;
            }
        } else {
            ++it;
        }
    }

    return count;
}

bool EqueueInternal::AddSmallTimer(EqueueEvent& ev, bool for_a_lock) {
    // Retrieve inputted time, this is stored in the bintime format
    OrbisKernelBintime* time = reinterpret_cast<OrbisKernelBintime*>(ev.event.data);
    OrbisKernelTimespec ts;
    ts.tv_sec = time->sec;
    ts.tv_nsec = ((1000000000 * (time->frac >> 32)) >> 32);

    // Create the small timer
    SmallTimer st;
    st.event = ev.event;
    st.added = std::chrono::steady_clock::now();
    st.interval = std::chrono::nanoseconds(ts.tv_nsec + ts.tv_sec * 1000000000);
    st.for_a_lock = for_a_lock;
    {
        std::scoped_lock lock{m_mutex};
        m_small_timers[st.event.ident] = std::move(st);
    }
    return true;
}

namespace {
// Census (TLG_HRTIMER_CENSUS=1): every wait on a small high-resolution timer (under HrTimerSpinlockThresholdNs, a yield loop), per thread: how many and
// how long. The engine's spin locks (SpinLock_Acquire 0x1d77ac0, the scene lock of Scene_SnapshotToFrameData) wait 100 us this way when contended.
// Logged every 4,096 waits (Kernel_Event warning "hr timer census").
bool HrCensusOn() {
    static const bool on = switch_one(TLG_HRTIMER_CENSUS);
    return on;
}
struct HrThreadStat {
    std::string name;
    std::atomic<u64> waits{0}, ns{0};
};
std::mutex hr_mutex;
std::deque<HrThreadStat> hr_stats;
thread_local HrThreadStat* t_hr = nullptr;
std::atomic<u64> hr_total{0};
void NoteHrWait(u64 ns) {
    if (t_hr == nullptr) {
        std::scoped_lock lock{hr_mutex};
        t_hr = &hr_stats.emplace_back();
        t_hr->name = Base::NameOfThisThread();
    }
    t_hr->waits.fetch_add(1, std::memory_order_relaxed);
    t_hr->ns.fetch_add(ns, std::memory_order_relaxed);
    if ((hr_total.fetch_add(1, std::memory_order_relaxed) & 4095) == 0) {
        std::string text;
        std::scoped_lock lock{hr_mutex};
        for (const auto& t : hr_stats) {
            text += fmt::format(" [{}: {} waits, {:.1f} ms]", t.name, t.waits.load(), static_cast<double>(t.ns.load()) / 1e6);
        }
        LOG_WARNING(Kernel_Event, "hr timer census:{}", text);
    }
}
} // namespace

int EqueueInternal::WaitForSmallTimer(OrbisKernelEvent* ev, int num, u32 micros) {
    ASSERT(num >= 1);
    if (HrCensusOn()) {
        const auto t0 = std::chrono::steady_clock::now();
        const int n = WaitForSmallTimerImpl(ev, num, micros);
        NoteHrWait(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
        return n;
    }
    return WaitForSmallTimerImpl(ev, num, micros);
}

int EqueueInternal::WaitForSmallTimerImpl(OrbisKernelEvent* ev, int num, u32 micros) {

    auto curr_clock = std::chrono::steady_clock::now();
    // tlg: the sleep between two tries for a lock of the game may end earlier (lock_retry.h)
    static thread_local std::chrono::steady_clock::time_point t_last_end{};
    static thread_local u32 t_in_row = 0;
    bool pause = false;
    {
        std::scoped_lock lock{m_mutex};
        if (m_small_timers.size() == 1 && m_small_timers.begin()->second.for_a_lock) {
            SmallTimer& st = m_small_timers.begin()->second;
            st.for_a_lock = false; // (its length is set now)
            const auto wait = LockRetry::Sleep(st.interval, curr_clock, t_last_end, t_in_row);
            if (wait != st.interval) {
                st.interval = wait;
                pause = wait <= std::chrono::microseconds{16};
            }
        }
    }
    const auto wait_end_us = (micros == 0) ? std::chrono::steady_clock::time_point::max()
                                           : curr_clock + std::chrono::microseconds{micros};
    int count = 0;
    do {
        curr_clock = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock{m_mutex};
            for (auto it = m_small_timers.begin(); it != m_small_timers.end() && count < num;) {
                const SmallTimer& st = it->second;

                if (curr_clock - st.added >= st.interval) {
                    ev[count++] = st.event;
                    it = m_small_timers.erase(it);
                } else {
                    ++it;
                }
            }

            if (count > 0) {
                t_last_end = curr_clock;
                return count;
            }
        }
        if (pause) {
            _mm_pause();
        } else {
            std::this_thread::yield();
        }
    } while (curr_clock < wait_end_us);

    return 0;
}

static s32 NextEqueueHandle() { // tlg
    static std::atomic<s32> next{0x40000};
    return next++;
}

int PS4_SYSV_ABI sceKernelCreateEqueue(OrbisKernelEqueue* eq, const char* name) {
    if (eq == nullptr) {
        LOG_ERROR(Kernel_Event, "Event queue is null!");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    if (name == nullptr) {
        LOG_ERROR(Kernel_Event, "Event queue name is null!");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    // Maximum is 32 including null terminator
    static constexpr u64 MaxEventQueueNameSize = 32;
    if (std::strlen(name) > MaxEventQueueNameSize) {
        LOG_ERROR(Kernel_Event, "Event queue name exceeds 32 bytes!");
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    LOG_INFO(Kernel_Event, "name = {}", name);

    // Reserve a file handle for the kqueue
    // tlg: equeue handles come from their own range, not the file table.
    OrbisKernelEqueue kqueue_handle = NextEqueueHandle();

    // Create the equeue
    AddQueue(kqueue_handle, new EqueueInternal(kqueue_handle, name));
    *eq = kqueue_handle;

    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelDeleteEqueue(OrbisKernelEqueue eq) {
    EqueueInternal* const queue = TakeQueue(eq);
    if (queue == nullptr) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    delete queue;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelWaitEqueue(OrbisKernelEqueue eq, OrbisKernelEvent* ev, int num, int* out,
                                     OrbisKernelUseconds* timo) {
    EqueueInternal* const queue = FindQueue(eq);
    if (queue == nullptr) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueInternal* const equeue = queue;

    LOG_TRACE(Kernel_Event, "equeue = {} num = {}", equeue->GetName(), num);

    if (ev == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    if (num < 1) {
        *out = 0;
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    {
        // tlg: freeze report (the equeue name says which: flip, GPU EOP...).
        TlgFreeze::WaitScope wait{timo ? "event queue (timed)" : "event queue",
                                  reinterpret_cast<const void*>(static_cast<std::uintptr_t>(eq)),
                                  equeue->GetName().data(),
                                  reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0))};
        *out = equeue->WaitForEvents(ev, num, timo);
    }

    if (*out == 0) {
        return ORBIS_KERNEL_ERROR_ETIMEDOUT;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelAddHRTimerEvent(OrbisKernelEqueue eq, int id, OrbisKernelTimespec* ts,
                                          void* udata) {
    EqueueInternal* const queue = FindQueue(eq);
    if (queue == nullptr) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    const auto total_ns = ts->tv_sec * 1000000000 + ts->tv_nsec;

    EqueueEvent event{};
    event.event.ident = id;
    event.event.filter = OrbisKernelEvent::Filter::HrTimer;
    event.event.flags = OrbisKernelEvent::Flags::Add | OrbisKernelEvent::Flags::OneShot;
    event.event.fflags = 0;
    // Data is stored as the address of a OrbisKernelBintime struct.
    OrbisKernelBintime time{ts->tv_sec, ts->tv_nsec * 0x44b82fa09};
    event.event.data = reinterpret_cast<u64>(&time);
    event.event.udata = udata;

    // HR timers cannot be implemented within the existing event queue architecture due to the
    // slowness of the notification mechanism. For instance, a 100us timer will lose its precision
    // as the trigger time drifts by +50-700%, depending on the host PC and workload. To address
    // this issue, we use a spinlock for small waits (which can be adjusted using
    // `HrTimerSpinlockThresholdUs`) and fall back to boost asio timers if the time to tick is
    // large. Even for large delays, we truncate a small portion to complete the wait
    // using the spinlock, prioritizing precision.
    EqueueInternal* const equeue = queue;
    if (total_ns < HrTimerSpinlockThresholdNs) {
        const bool for_a_lock = LockRetry::ForALock(std::chrono::nanoseconds{total_ns}, reinterpret_cast<u64>(__builtin_return_address(0)));
        return equeue->AddSmallTimer(event, for_a_lock) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
    }

    if (!equeue->AddEvent(event)) {
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelDeleteHRTimerEvent(OrbisKernelEqueue eq, int id) {
    EqueueInternal* const queue = FindQueue(eq);
    if (queue == nullptr) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueInternal* const equeue = queue;
    if (equeue->HasSmallTimer()) {
        return equeue->RemoveSmallTimer(id) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOENT;
    } else {
        return equeue->RemoveEvent(id, OrbisKernelEvent::Filter::HrTimer)
                   ? ORBIS_OK
                   : ORBIS_KERNEL_ERROR_ENOENT;
    }
}

u64 PS4_SYSV_ABI sceKernelGetEventData(const OrbisKernelEvent* ev) {
    return ev->data;
}

void RegisterEventQueue(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("D0OdFMjp46I", "libkernel", 1, "libkernel", sceKernelCreateEqueue);
    LIB_FUNCTION("jpFjmgAC5AE", "libkernel", 1, "libkernel", sceKernelDeleteEqueue);
    LIB_FUNCTION("fzyMKs9kim0", "libkernel", 1, "libkernel", sceKernelWaitEqueue);
    LIB_FUNCTION("R74tt43xP6k", "libkernel", 1, "libkernel", sceKernelAddHRTimerEvent);
    LIB_FUNCTION("J+LF6LwObXU", "libkernel", 1, "libkernel", sceKernelDeleteHRTimerEvent);
}

} // namespace Libraries::Kernel
