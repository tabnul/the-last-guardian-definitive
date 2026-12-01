// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17c: see native_sound.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_c_path.h"
#include "native/native_draw.h"
#include "native/native_sound.h"

namespace Core::NativeSound {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_SOUND"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// Debug: TLG_SOUND_OFF holds names ("out", "stream", "loader") the engine keeps.
bool Off(const char* part) {
    static const char* e = std::getenv("TLG_SOUND_OFF");
    return e != nullptr && std::strstr(e, part) != nullptr;
}
template <class... A>
u64 CallA(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}

constexpr u64 WaitEventFlag = 0x024bf008, GetPortState = 0x024be838, AudioOutOutputs = 0x024be878, Mixer = 0x011b04f0, StreamFile = 0x011d8c80,
              StreamJobDone = 0x011e0c50, BankOpen = 0x011dfd90, BankInfo = 0x011dfde0, BankLoad = 0x011f7d20, BankBlock = 0x011e0fe0,
              BankClose = 0x011dfe70, BankReadCallback = 0x011fa130;
constexpr u64 PortCount = 0x06805fe4, PortKinds = 0x06806080, PortStates = 0x06805fec, MixMemory = 0x06806200, Scheduler = 0x067f1df8;

std::atomic<u64> out_rounds{0}, out_errors{0}, out_ports{0}, stream_jobs{0}, stream_kinds[3]{}, loader_jobs{0}, loader_retries{0}, loader_failed{0};

bool Quit(u64 thread) {
    return R<u8>(thread + 0x40) != 0;
}
void WaitFlag(u64 flag) {
    CallA(WaitEventFlag, flag, u64{1}, u64{0x11}, u64{0}, u64{0}); // bit 0, wait-or + clear
}

/// The loader's job lock: 0 -> 1; after 16 tries the waits grow (99, 199, 500, 1000 us).
void JobLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    for (u32 tries = 0;; ++tries) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        const u32 us = tries >= 0x81 ? 1000 : tries >= 0x41 ? 500 : tries >= 0x21 ? 199 : tries >= 0x11 ? 99 : 0;
        if (us != 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(us));
        }
    }
}
void JobUnlock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    for (;;) {
        u32 held = 1;
        if (lock.compare_exchange_strong(held, 0)) {
            return;
        }
    }
}
/// A job's list link (+ 0x28 next, + 0x30 previous) taken out of its list, left pointing at itself.
void Unlink(u64 job) {
    const u64 node = job + 0x28;
    if (const u64 next = R<u64>(node); next != node) {
        W<u64>(next + 8, R<u64>(job + 0x30));
        W<u64>(R<u64>(job + 0x30), next);
        W<u64>(job + 0x30, node);
        W<u64>(node, node);
    }
}

} // namespace

u64 PS4_SYSV_ABI OutputThread(u64 thread, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn() || Off("out")) {
        return 0;
    }
    const u32 ports = R<u8>(Global(PortCount));
    // the main port: the first of kind 0
    u32 main = 0;
    while (main < ports && R<u32>(Global(PortKinds) + 0x20ull * main) != 0) {
        ++main;
    }
    s32 main_handle = -1;
    if (main < ports) {
        main_handle = R<s32>(Global(PortStates) + 12ull * main + 8);
    } else {
        LOG_ERROR(Core, "[sndx] Unknown audio out output ID ({})", 0);
        TLG_C_PATH("a17c_unknown_output", "unknown audio output start");
    }
    const s32 pad_handle = R<u8>(Global(0x06805fe8)) != 0 ? R<s32>(Global(0x06806078)) : -1;
    alignas(16) u8 main_state[0x20] = {};
    alignas(16) u8 pad_state[0x20] = {};
    struct OutputParam {
        s32 handle;
        u32 pad;
        u64 data;
    };
    alignas(16) OutputParam params[16] = {};
    u32 half = 0, quiet = 0;
    while (!Quit(thread)) {
        out_rounds.fetch_add(1, std::memory_order_relaxed);
        if (main_handle >= 0) {
            CallA(GetPortState, u64(u32(main_handle)), reinterpret_cast<u64>(main_state));
            W<u8>(Global(0x06805fe1), pad_state[2]); // the engine reads this byte from the other state record
        }
        if (pad_handle >= 0) {
            CallA(GetPortState, u64(u32(pad_handle)), reinterpret_cast<u64>(pad_state));
            W<u8>(Global(0x06805fe5), R<u16>(reinterpret_cast<u64>(pad_state)) != 0 ? 1 : 0);
        }
        const u32 n = R<u8>(Global(PortCount));
        const u64 buffers = Global(MixMemory) + (u64{half} << 13);
        for (u32 i = 0; i < n; ++i) {
            W<u64>(Global(PortKinds) + 0x20ull * i + 0x18, buffers + 0x4000ull * i);
        }
        CallA(Mixer, Global(PortKinds), u64{n}); // (ports, port count)
        u32 count = 0;
        for (u32 i = 0; i < n && count < 16; ++i) {
            u32 ready = 2;
            if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(PortStates) + 12ull * i)).compare_exchange_strong(ready, 3)) {
                params[count].handle = R<s32>(Global(PortStates) + 12ull * i + 8);
                params[count].data = buffers + 0x4000ull * i;
                ++count;
            }
        }
        out_ports.fetch_add(count, std::memory_order_relaxed);
        const s32 r = static_cast<s32>(CallA(AudioOutOutputs, reinterpret_cast<u64>(params), u64{count}));
        u32 next_quiet = 0;
        if (r < 0) {
            out_errors.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17c_output_error", "audio out error {}", r);
            if (quiet == 0) {
                LOG_ERROR(Core, "[sndx] Error: sceAudioOutOutputs() {:x},{}", static_cast<u32>(r), count);
                next_quiet = 1000;
            } else {
                next_quiet = quiet - 1;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(99));
        }
        for (u32 i = 0; i < n; ++i) {
            u32 out = 3;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(PortStates) + 12ull * i)).compare_exchange_strong(out, 2);
        }
        half ^= 1;
        quiet = next_quiet;
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI StreamThread(u64 thread, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn() || Off("stream")) {
        return 0;
    }
    while (!Quit(thread)) {
        WaitFlag(R<u64>(R<u64>(Global(Scheduler)) + 0x98));
        for (u64 s = R<u64>(Global(Scheduler)); R<u32>(s + 0x114) != 0; s = R<u64>(Global(Scheduler))) {
            // the queue: 0x28-byte entries from + 0x100, read index + 0x110, size + 0x108, waiting count + 0x114
            const u64 entry = R<u64>(s + 0x100) + 0x28ull * R<u32>(s + 0x110);
            const u32 kind = R<u32>(entry + 8);
            const u64 job = R<u64>(entry);
            stream_jobs.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17c_stream_job", "stream job kind {}", kind);
            if (kind < 3) {
                stream_kinds[kind].fetch_add(1, std::memory_order_relaxed);
            }
            if (kind == 2) {
                if (const u64 read = R<u64>(s + 0x178); read != 0) {
                    const u32 file = static_cast<u32>(CallA(StreamFile, R<u64>(job + 0x20)));
                    W<u32>(job + 0x18, static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64)>(read)(
                                           file, R<u64>(job + 0x28), R<u64>(job + 0x30), R<u64>(entry + 0x10), R<u64>(entry + 0x18), R<u64>(entry + 0x20))));
                } else {
                    W<u32>(job + 0x18, 0xffffffbfu);
                }
            } else if (kind == 1) {
                if (const u64 close = R<u64>(s + 0x170); close != 0) {
                    const u32 file = static_cast<u32>(CallA(StreamFile, R<u64>(job + 0x20)));
                    reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(close)(file, R<u64>(job + 0x28), R<u64>(job + 0x30));
                }
                CallA(StreamJobDone, job);
            } else if (kind == 0) {
                if (const u64 open = R<u64>(s + 0x168); open != 0) {
                    const u32 file = static_cast<u32>(CallA(StreamFile, R<u64>(job + 0x20)));
                    W<u32>(job + 0x18, static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(open)(file, R<u64>(job + 0x28), job + 0x30)));
                } else {
                    W<u32>(job + 0x18, 0);
                }
            }
            const u64 s2 = R<u64>(Global(Scheduler));
            W<u32>(s2 + 0x110, (R<u32>(s2 + 0x110) + 1) % R<u32>(s2 + 0x108));
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(s2 + 0x114)).fetch_sub(1);
        }
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI LoaderThread(u64 thread, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn() || Off("loader")) {
        return 0;
    }
    const u64 loader = R<u64>(thread + 0x38);
    const u64 lock = loader + 0x48;
    while (!Quit(thread)) {
        WaitFlag(R<u64>(loader + 0xc0));
        for (;;) {
            // the next waiting job (the waiting list's first, loader + 0x20 -> + 0x10), out of its list and marked loading
            JobLock(lock);
            const u64 job = R<u64>(R<u64>(loader + 0x20) + 0x10);
            if (job != 0) {
                Unlink(job);
                W<u32>(job + 0x40, 2);
            }
            JobUnlock(lock);
            if (job == 0) {
                break;
            }
            loader_jobs.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17c_bank_loader_job", "bank loader job {:#x}", job);
            const u32 kind = R<u32>(job);
            const u64 path = R<u64>(job + 8);
            alignas(16) u64 handle[2] = {}, info_out[2] = {};
            s32 result = static_cast<s32>(CallA(BankOpen, path, reinterpret_cast<u64>(handle)));
            if (result >= 0) {
                result = static_cast<s32>(CallA(BankInfo, handle[0], u64{kind}, path, reinterpret_cast<u64>(info_out)));
                if (result >= 0) {
                    const char* base = reinterpret_cast<const char*>(path);
                    for (const char* c = base; *c != 0; ++c) {
                        if (*c == '/' || *c == '\\') {
                            base = c + 1;
                        }
                    }
                    struct LoadInfo {
                        u64 handle;
                        u64 path;
                        u64 user;
                        u64 info;
                        u32 kind;
                        u32 pad;
                        u64 read;
                        u32 minus_one;
                        u32 pad2;
                        u64 base_name;
                    };
                    alignas(16) LoadInfo li{handle[0], path, R<u64>(job + 0x10), info_out[0], kind, 0, Global(BankReadCallback), 0xffffffffu, 0,
                                            reinterpret_cast<u64>(base)};
                    alignas(16) u32 needed[4] = {};
                    result = static_cast<s32>(CallA(BankLoad, reinterpret_cast<u64>(&li), R<u64>(job + 0x18), R<u64>(loader + 0x68), job + 0x48,
                                                    job + 0x50, reinterpret_cast<u64>(needed)));
                    if (result == -0x11 && (R<u8>(job + 0x54) & 1) != 0) {
                        // too big for the bank memory: a block of its own, then again
                        loader_retries.fetch_add(1, std::memory_order_relaxed);
                        const u64 block = CallA(BankBlock, u64{needed[0]}, u64{0});
                        W<u64>(job + 0x20, block);
                        if (block != 0) {
                            result = static_cast<s32>(CallA(BankLoad, reinterpret_cast<u64>(&li), block, u64{needed[0]}, job + 0x48, job + 0x50, u64{0}));
                        }
                    }
                    CallA(BankClose, li.handle, li.info, u64{li.kind}, li.path);
                }
            }
            if (result < 0) {
                loader_failed.fetch_add(1, std::memory_order_relaxed);
            }
            // done: onto the done list (loader + 0x30), its result and state 3
            JobLock(lock);
            Unlink(job);
            const u64 head = loader + 0x30, node = job + 0x28;
            const u64 first = R<u64>(head);
            W<u64>(node, first);
            W<u64>(job + 0x30, head);
            W<u64>(first + 8, node);
            W<u64>(head, node);
            W<s32>(job + 0x44, result);
            W<u32>(job + 0x40, 3);
            JobUnlock(lock);
        }
    }
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "sound_out_thread") {
        return reinterpret_cast<u64>(&OutputThread);
    }
    if (n == "sound_stream_thread") {
        return reinterpret_cast<u64>(&StreamThread);
    }
    if (n == "sound_debug_tick") {
        return reinterpret_cast<u64>(&SoundDebugTick);
    }
    if (n == "sound_tick_sub") {
        return reinterpret_cast<u64>(&SoundTickSub);
    }
    if (n == "sound_task") {
        return reinterpret_cast<u64>(&SoundTask);
    }
    if (n == "sound_mgr_pre") {
        return reinterpret_cast<u64>(&SoundManagerPre);
    }
    if (n == "sound_mgr_tick") {
        return reinterpret_cast<u64>(&SoundManagerTick);
    }
    if (n == "sound_loader_thread") {
        return reinterpret_cast<u64>(&LoaderThread);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"out", {{"rounds", out_rounds.load()}, {"ports_output", out_ports.load()}, {"errors", out_errors.load()}}},
            {"stream", {{"jobs", stream_jobs.load()}, {"open", stream_kinds[0].load()}, {"close", stream_kinds[1].load()}, {"read", stream_kinds[2].load()}}},
            {"loader", {{"jobs", loader_jobs.load()}, {"retries", loader_retries.load()}, {"failed", loader_failed.load()}}},
            {"task", TaskReport()}};
}

} // namespace Core::NativeSound
