// SPDX-License-Identifier: GPL-2.0-or-later
// See native_sound.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include <atomic>
#include <chrono>
#include <cstring>
#include <string_view>
#include <thread>
#include <nlohmann/json.hpp>

#include "arico/binding/native_guest.h"
#include "arico/binding/game_addresses.h"
#include "base/log.h"
#include "arico/binding/sound_threads.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/game_image.h"
#include "arico/systems/native_sound.h"

namespace Core::NativeSound {
using namespace Core::Binding;
namespace {

using NativeGuest::CallA;
using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::W;

std::atomic<u64> out_rounds{0}, out_errors{0}, out_ports{0}, stream_jobs{0}, stream_kinds[3]{}, loader_jobs{0}, loader_retries{0}, loader_failed{0};

bool Quit(u64 thread) {
    return R<u8>(thread + offsetof(SoundThread, quit_wanted)) != 0;
}
void WaitFlag(u64 flag) {
    CallA(At::WaitEventFlag, flag, u64{1}, u64{0x11}, u64{0}, u64{0}); // bit 0, wait-or + clear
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
    const u64 node = job + offsetof(BankJob, link);
    if (const u64 next = R<u64>(node); next != node) {
        W<u64>(next + offsetof(LoaderListLink, previous), R<u64>(job + offsetof(BankJob, link.previous)));
        W<u64>(R<u64>(job + offsetof(BankJob, link.previous)), next);
        W<u64>(job + offsetof(BankJob, link.previous), node);
        W<u64>(node, node);
    }
}

} // namespace

u64 PS4_SYSV_ABI OutputThread(u64 thread, u64, u64, u64, u64, u64, u64, u64) {
    const u32 ports = R<u8>(Global(At::PortCount));
    // the main port: the first of kind 0
    u32 main = 0;
    while (main < ports && R<u32>(Global(At::PortKinds) + sizeof(OutputPort) * main) != 0) {
        ++main;
    }
    s32 main_handle = -1;
    if (main < ports) {
        main_handle = R<s32>(Global(At::PortStates) + sizeof(OutputPortState) * main + offsetof(OutputPortState, handle));
    } else {
        LOG_ERROR(Core, "[sndx] Unknown audio out output ID ({})", 0);
        TLG_C_PATH("a17c_unknown_output", "unknown audio output start");
    }
    const s32 pad_handle = R<u8>(Global(At::PadOpened)) != 0 ? R<s32>(Global(At::PadHandle)) : -1;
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
            CallA(At::GetPortState, u64(u32(main_handle)), reinterpret_cast<u64>(main_state));
            W<u8>(Global(At::PadStateByte), pad_state[2]); // the engine reads this byte from the other state record
        }
        if (pad_handle >= 0) {
            CallA(At::GetPortState, u64(u32(pad_handle)), reinterpret_cast<u64>(pad_state));
            W<u8>(Global(At::PadButtonDown), R<u16>(reinterpret_cast<u64>(pad_state)) != 0 ? 1 : 0);
        }
        const u32 n = R<u8>(Global(At::PortCount));
        const u64 buffers = Global(At::MixMemory) + u64{half} * MixHalfBytes;
        for (u32 i = 0; i < n; ++i) {
            W<u64>(Global(At::PortKinds) + sizeof(OutputPort) * i + offsetof(OutputPort, buffer), buffers + MixPortBytes * i);
        }
        CallA(At::Mixer, Global(At::PortKinds), u64{n}); // (ports, port count)
        u32 count = 0;
        for (u32 i = 0; i < n && count < 16; ++i) {
            u32 ready = 2;
            if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::PortStates) + sizeof(OutputPortState) * i)).compare_exchange_strong(ready, 3)) {
                params[count].handle = R<s32>(Global(At::PortStates) + sizeof(OutputPortState) * i + offsetof(OutputPortState, handle));
                params[count].data = buffers + MixPortBytes * i;
                ++count;
            }
        }
        out_ports.fetch_add(count, std::memory_order_relaxed);
        const s32 r = static_cast<s32>(CallA(At::AudioOutOutputs, reinterpret_cast<u64>(params), u64{count}));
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
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::PortStates) + sizeof(OutputPortState) * i)).compare_exchange_strong(out, 2);
        }
        half ^= 1;
        quiet = next_quiet;
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI StreamThread(u64 thread, u64, u64, u64, u64, u64, u64, u64) {
    while (!Quit(thread)) {
        WaitFlag(R<u64>(R<u64>(Global(At::Scheduler)) + offsetof(StreamScheduler, wake_flag)));
        for (u64 s = R<u64>(Global(At::Scheduler)); R<u32>(s + offsetof(StreamScheduler, waiting_requests)) != 0; s = R<u64>(Global(At::Scheduler))) {
            // the queue: 0x28-byte entries from + 0x100, read index + 0x110, size + 0x108, waiting count + 0x114
            const u64 entry = R<u64>(s + offsetof(StreamScheduler, requests)) + sizeof(StreamRequest) * R<u32>(s + offsetof(StreamScheduler, next_request));
            const u32 kind = R<u32>(entry + offsetof(StreamRequest, kind));
            const u64 job = R<u64>(entry);
            stream_jobs.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17c_stream_job", "stream job kind {}", kind);
            if (kind < 3) {
                stream_kinds[kind].fetch_add(1, std::memory_order_relaxed);
            }
            if (kind == 2) {
                if (const u64 read = R<u64>(s + offsetof(StreamScheduler, read_file)); read != 0) {
                    const u32 file = static_cast<u32>(CallA(At::StreamFile, R<u64>(job + offsetof(StreamJob, file))));
                    W<u32>(job + offsetof(StreamJob, result), static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64)>(read)(
                                           file, R<u64>(job + offsetof(StreamJob, user_data)), R<u64>(job + offsetof(StreamJob, opened_file)), R<u64>(entry + offsetof(StreamRequest, read_arguments[0])), R<u64>(entry + offsetof(StreamRequest, read_arguments[1])), R<u64>(entry + offsetof(StreamRequest, read_arguments[2])))));
                } else {
                    W<u32>(job + offsetof(StreamJob, result), 0xffffffbfu);
                }
            } else if (kind == 1) {
                if (const u64 close = R<u64>(s + offsetof(StreamScheduler, close_file)); close != 0) {
                    const u32 file = static_cast<u32>(CallA(At::StreamFile, R<u64>(job + offsetof(StreamJob, file))));
                    reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(close)(file, R<u64>(job + offsetof(StreamJob, user_data)), R<u64>(job + offsetof(StreamJob, opened_file)));
                }
                CallA(At::StreamJobDone, job);
            } else if (kind == 0) {
                if (const u64 open = R<u64>(s + offsetof(StreamScheduler, open_file)); open != 0) {
                    const u32 file = static_cast<u32>(CallA(At::StreamFile, R<u64>(job + offsetof(StreamJob, file))));
                    W<u32>(job + offsetof(StreamJob, result), static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(open)(file, R<u64>(job + offsetof(StreamJob, user_data)), job + offsetof(StreamJob, opened_file))));
                } else {
                    W<u32>(job + offsetof(StreamJob, result), 0);
                }
            }
            const u64 s2 = R<u64>(Global(At::Scheduler));
            W<u32>(s2 + offsetof(StreamScheduler, next_request), (R<u32>(s2 + offsetof(StreamScheduler, next_request)) + 1) % R<u32>(s2 + offsetof(StreamScheduler, request_capacity)));
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(s2 + offsetof(StreamScheduler, waiting_requests))).fetch_sub(1);
        }
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI LoaderThread(u64 thread, u64, u64, u64, u64, u64, u64, u64) {
    const u64 loader = R<u64>(thread + offsetof(SoundThread, owner));
    const u64 lock = loader + offsetof(BankLoader, lock);
    while (!Quit(thread)) {
        WaitFlag(R<u64>(loader + offsetof(BankLoader, wake_flag)));
        for (;;) {
            // the next waiting job (the waiting list's first, loader + 0x20 -> + 0x10), out of its list and marked loading
            JobLock(lock);
            const u64 job = R<u64>(R<u64>(loader + offsetof(BankLoader, waiting_jobs)) + offsetof(LoaderListLink, item));
            if (job != 0) {
                Unlink(job);
                W<u32>(job + offsetof(BankJob, state), 2);
            }
            JobUnlock(lock);
            if (job == 0) {
                break;
            }
            loader_jobs.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17c_bank_loader_job", "bank loader job {:#x}", job);
            const u32 kind = R<u32>(job);
            const u64 path = R<u64>(job + offsetof(BankJob, path));
            alignas(16) u64 handle[2] = {}, info_out[2] = {};
            s32 result = static_cast<s32>(CallA(At::BankOpen, path, reinterpret_cast<u64>(handle)));
            if (result >= 0) {
                result = static_cast<s32>(CallA(At::BankInfo, handle[0], u64{kind}, path, reinterpret_cast<u64>(info_out)));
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
                    alignas(16) LoadInfo li{handle[0], path, R<u64>(job + offsetof(BankJob, user_data)), info_out[0], kind, 0, Global(At::BankReadCallback), 0xffffffffu, 0,
                                            reinterpret_cast<u64>(base)};
                    alignas(16) u32 needed[4] = {};
                    result = static_cast<s32>(CallA(At::BankLoad, reinterpret_cast<u64>(&li), R<u64>(job + offsetof(BankJob, bank_memory)), R<u64>(loader + offsetof(BankLoader, bank_memory_size)), job + offsetof(BankJob, bank),
                                                    job + offsetof(BankJob, bank_extra), reinterpret_cast<u64>(needed)));
                    if (result == -0x11 && (R<u8>(job + offsetof(BankJob, options)) & 1) != 0) {
                        // too big for the bank memory: a block of its own, then again
                        loader_retries.fetch_add(1, std::memory_order_relaxed);
                        const u64 block = CallA(At::BankBlock, u64{needed[0]}, u64{0});
                        W<u64>(job + offsetof(BankJob, own_block), block);
                        if (block != 0) {
                            result = static_cast<s32>(CallA(At::BankLoad, reinterpret_cast<u64>(&li), block, u64{needed[0]}, job + offsetof(BankJob, bank), job + offsetof(BankJob, bank_extra), u64{0}));
                        }
                    }
                    CallA(At::BankClose, li.handle, li.info, u64{li.kind}, li.path);
                }
            }
            if (result < 0) {
                loader_failed.fetch_add(1, std::memory_order_relaxed);
            }
            // done: onto the done list (loader + 0x30), its result and state 3
            JobLock(lock);
            Unlink(job);
            const u64 head = loader + offsetof(BankLoader, done_jobs), node = job + offsetof(BankJob, link);
            const u64 first = R<u64>(head);
            W<u64>(node, first);
            W<u64>(job + offsetof(BankJob, link.previous), head);
            W<u64>(first + offsetof(LoaderListLink, previous), node);
            W<u64>(head, node);
            W<s32>(job + offsetof(BankJob, result), result);
            W<u32>(job + offsetof(BankJob, state), 3);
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
    return {{"enabled", true},
            {"out", {{"rounds", out_rounds.load()}, {"ports_output", out_ports.load()}, {"errors", out_errors.load()}}},
            {"stream", {{"jobs", stream_jobs.load()}, {"open", stream_kinds[0].load()}, {"close", stream_kinds[1].load()}, {"read", stream_kinds[2].load()}}},
            {"loader", {{"jobs", loader_jobs.load()}, {"retries", loader_retries.load()}, {"failed", loader_failed.load()}}},
            {"task", TaskReport()}};
}

} // namespace Core::NativeSound
