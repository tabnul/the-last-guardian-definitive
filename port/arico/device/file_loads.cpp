// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's file reads: counted, and a texture read into memory without an address goes to a buffer of ours.

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include "arico/binding/game_addresses.h"
#include "arico/device/contents.h"
#include "arico/diag/switch_reader.h"
#include "base/log.h"
#include "arico/binding/loader_places.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/diag/native_timeline.h"
#include "arico/diag/native_c_path.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/binding/game_image.h"
#include "arico/device/file_loads.h"

namespace Core::NativeDraw {

namespace At = Binding::At;

/// The tint bug: the engine streams level data straight into resource memory through its file layer (a class over libSceFios2; read on 2026-11-16):
///   read (fs, fh, buf, len)            synchronous read: `sceFiosFHReadSync(0, fh, buf, len)`, the bytes are there when it returns
///   read later (fs, fh, offset, buf, len)    asynchronous read: `sceFiosFHPread(attr, fh, buf, len, offset)`, attr = {the completion callback below, context fs,
///                                               user tag (+0x1c) fh}; Fios copies the bytes in later on its own thread
///   done (fs, op, event, error)        the completion callback (event 1: done; it deletes the op)
/// A texture copied before its read finished keeps the old bytes (the probe volumes of the lighting pass: magenta / green / red ambient light). When a read ends,
/// every texture over its range gets its contents again (Core::Vkb::MemoryLoaded): one event per read, no memory tracking.
namespace FileLoads {
namespace {

struct Pending {
    u32 fh;
    u64 buf, len, ns;
};
std::vector<Pending> pending;
std::atomic<u64> c_sync{0}, c_async{0}, c_done{0}, c_done_single{0}, c_done_scanned{0}, c_done_unmatched{0}, c_done_error{0}, c_dropped{0};
std::atomic<s32> scan_offset{-1}; ///< where the op keeps its buffer, relative to its attributes (found at run time, logged once)
std::atomic<u64> c_gnf_payload_reads{0};
/// A18 step 3: an async read into address-less memory goes to a host buffer (keyed by its pointer, the buffer the read was given); its completion hands the
/// bytes to the backend for the address-less range (under `mutex`)
struct Redirect {
    u64 phantom;
    std::unique_ptr<std::vector<u8>> host;
};
std::mutex mutex;
std::unordered_map<u64, Redirect> redirects;
void Loaded(u64 buf, u64 len, bool gnf_payload = false) {
    Core::Device::Hook::LoadMemory(buf, len, gnf_payload);
    static std::atomic<u32> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) % 32 == 0) { // /stats key file_loads
        Core::DebugServer::Publish("file_loads", nlohmann::json{{"sync_reads", c_sync.load()}, {"async_reads", c_async.load()}, {"async_done", c_done.load()},
                                                                {"done_single", c_done_single.load()}, {"done_scanned", c_done_scanned.load()},
                                                                {"done_unmatched", c_done_unmatched.load()}, {"done_with_error", c_done_error.load()},
                                                                {"pending_dropped", c_dropped.load()},
                                                                {"buffer_at_attr_offset", scan_offset.load()},
                                                                {"gnf_payload_reads", c_gnf_payload_reads.load()}});
    }
}

} // namespace
} // namespace FileLoads

/// A18 step 2: call hook at the game's texture creation from a file (device, file header, ..., out, flags r8): from the file loader's call (return AfterFileTextureAllocation) with
/// flags without the UAV bit (0x80), the creation runs marked as a file texture (the 2D initialization then decides).
u64 PS4_SYSV_ABI A18FileTexture(u64 a0, u64 a1, u64 a2, u64 a3, u64 flags, u64 a5, u64 ret) {
    if (Core::A18::NoGuestOn()) {
        Core::A18::CountStage(0);
    }
    if (!Core::A18::NoGuestOn() || ret != Binding::InGame(At::AfterFileTextureAllocation) || (flags & 0x80) != 0) {
        return 0;
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("A18FileTexture");
    if (original == 0) {
        return 0;
    }
    Core::A18::CountStage(1);
    Core::A18::SetFileTexture(true);
    const u64 result = reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, flags, a5);
    Core::A18::SetFileTexture(false);
    return (1ull << 63) | (result & 0x7fffffffffffffffull);
}
/// A18 step 2: mid hook, the argument setup of the loader's payload read (file vtable + 0x18: file r12, rbx, the texture's memory rdx,
/// bytes ecx; the size is kept at [rbp - 0x298] for the check after): for an address-less texture the file is read into a host buffer, our image gets its
/// contents from it, and the registers and the size slot are as after the call (rax the read's result), continuing at AfterTextureFilePayloadRead.
u64 PS4_SYSV_ABI A18PayloadRead(Core::GuestHooks::MidContext* c) {
    if (!Core::A18::IsPhantom(c->rdx)) {
        return 0;
    }
    const u64 bytes = c->rcx & 0xffffffffull;
    c->rdi = c->r12;
    c->rsi = c->rbx;
    c->rcx = bytes;
    *reinterpret_cast<u64*>(c->rbp - Binding::TextureFileBytesBelowFrame) = bytes;
    std::vector<u8> host(static_cast<size_t>(bytes));
    const u64 read = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(NativeGuest::Vcall(c->rdi, offsetof(Binding::FileReaderFunctions, read)))(c->rdi, c->rsi, reinterpret_cast<u64>(host.data()), bytes);
    c->rax = read;
    const bool whole = read == bytes;
    Core::A18::CountPayload(read, whole);
    if (!whole) {
        TLG_RARE("a18_payload_short", "a texture file gave {} of {} bytes", read, bytes);
    }
    if (read != 0 && read <= bytes) { // a short file: what it has, the rest zero (as the engine's zero filled memory would hold)
        Core::Device::Hook::LoadMemory(c->rdx, bytes, true, host.data());
    }
    return Binding::InGame(At::AfterTextureFilePayloadRead);
}

u64 PS4_SYSV_ABI FileReadSync(u64 fs, u64 fh, u64 buf, u64 len, u64 a4, u64 a5, u64 ret) {
    const u64 original = Core::GuestHooks::OriginalEntry("FileReadSync");
    if (original == 0) {
        return 0;
    }
    if (Core::A18::IsPhantom(buf) && len != 0) { // A18 step 3: a read into address-less memory goes to a host buffer, its bytes to the backend
        std::vector<u8> host(static_cast<size_t>(len));
        const u64 got = reinterpret_cast<GuestFunction6>(original)(fs, fh, reinterpret_cast<u64>(host.data()), len, a4, a5);
        FileLoads::c_sync.fetch_add(1, std::memory_order_relaxed);
        Core::A18::CountRedirectedRead(false, got);
        if (got != 0 && got <= len) {
            Core::Device::Hook::LoadMemory(buf, got, false, host.data());
        }
        return 0x8000000000000000ull | (got & 0x7fffffffffffffffull);
    }
    const u64 result = reinterpret_cast<GuestFunction6>(original)(fs, fh, buf, len, a4, a5);
    FileLoads::c_sync.fetch_add(1, std::memory_order_relaxed);
    if (buf != 0 && result != 0) {
        // This return site is after the GNF texel read, rather than the header read.
        const bool gnf = result == len && ret == Binding::InGame(At::AfterTextureFilePayloadRead);
        if (gnf) {
            FileLoads::c_gnf_payload_reads.fetch_add(1, std::memory_order_relaxed);
        }
        static const bool stage_gnf = Core::Diag::On("TLG_VKB_A18_GNF_STAGING", false, Core::Diag::Off::NotOne);
        FileLoads::Loaded(buf, std::min(result, len), gnf && stage_gnf);
    }
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

u64 PS4_SYSV_ABI FileReadAsync(u64 fs, u64 fh, u64 offset, u64 buf, u64 len, u64 a5, u64 ret) {
    (void)fs, (void)offset, (void)a5, (void)ret;
    if (buf == 0 || len == 0) {
        return 0; // the original runs
    }
    if (Core::A18::IsPhantom(buf)) { // A18 step 3: the read goes to a host buffer, handed to the backend at its completion
        static const u64 original = Core::GuestHooks::OriginalEntry("FileReadAsync");
        if (original != 0) {
            auto host = std::make_unique<std::vector<u8>>(static_cast<size_t>(len));
            const u64 host_ptr = reinterpret_cast<u64>(host->data());
            {
                std::scoped_lock lock{FileLoads::mutex};
                FileLoads::redirects[host_ptr] = {buf, std::move(host)};
                FileLoads::pending.push_back({static_cast<u32>(fh), host_ptr, len, Core::FrameTimeline::Now()});
            }
            FileLoads::c_async.fetch_add(1, std::memory_order_relaxed);
            Core::A18::CountRedirectedRead(true, len);
            const u64 result = reinterpret_cast<GuestFunction6>(original)(fs, fh, offset, host_ptr, len, a5);
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    FileLoads::c_async.fetch_add(1, std::memory_order_relaxed);
    const u64 now = Core::FrameTimeline::Now();
    std::scoped_lock lock{FileLoads::mutex};
    auto& p = FileLoads::pending;
    // a read that never reported back (an error path) leaves after 30 s
    std::erase_if(p, [&](const FileLoads::Pending& e) {
        const bool old = now - e.ns > 30'000'000'000ull;
        if (old) {
            FileLoads::c_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        return old;
    });
    p.push_back({static_cast<u32>(fh), buf, len, now});
    return 0; // recorded before the read starts: its completion can come before the original returns
}

u64 PS4_SYSV_ABI FileReadDone(u64 fs, u64 op, u64 event, u64 error, u64 a4, u64 a5, u64 ret) {
    (void)fs, (void)a4, (void)a5, (void)ret;
    if (static_cast<u32>(event) != 1) {
        return 0; // the original runs
    }
    struct FileAttributes {
        u8 unused_000[0x1c];
        u32 handle;
    };
    static_assert(offsetof(FileAttributes, handle) == 0x1c);
    using GetAttr = u64(PS4_SYSV_ABI*)(u64);
    static const GetAttr get_attr = reinterpret_cast<GetAttr>(Binding::InGame(At::FileRequestAttributes));
    const u64 attr = get_attr(static_cast<u32>(op));
    if (attr == 0) {
        return 0;
    }
    const u32 fh = Rd<u32>(attr, offsetof(FileAttributes, handle));
    FileLoads::c_done.fetch_add(1, std::memory_order_relaxed);
    if (static_cast<s32>(error) != 0) {
        FileLoads::c_done_error.fetch_add(1, std::memory_order_relaxed);
    }
    std::vector<std::pair<u64, u64>> ranges;
    {
        std::scoped_lock lock{FileLoads::mutex};
        auto& p = FileLoads::pending;
        std::vector<size_t> same;
        for (size_t i = 0; i < p.size(); ++i) {
            if (p[i].fh == fh) {
                same.push_back(i);
            }
        }
        size_t hit = ~size_t{0};
        if (same.size() == 1) {
            hit = same[0];
            FileLoads::c_done_single.fetch_add(1, std::memory_order_relaxed);
        } else if (same.size() > 1) {
            // several reads in flight on this file: the op keeps its buffer pointer next to its attributes; find which pending buffer it is
            const s32 known = FileLoads::scan_offset.load(std::memory_order_relaxed);
            for (s32 off = known >= 0 ? known : 0; off < 0x200 && hit == ~size_t{0}; off += 8) {
                const u64 v = Rd<u64>(attr, static_cast<u64>(off));
                for (const size_t i : same) {
                    if (p[i].buf == v) {
                        hit = i;
                        if (known < 0) {
                            FileLoads::scan_offset.store(off, std::memory_order_relaxed);
                            LOG_INFO(Core, "a Fios op keeps its read buffer at its attributes + {:#x}", off);
                        }
                        break;
                    }
                }
                if (known >= 0) {
                    break;
                }
            }
            if (hit != ~size_t{0}) {
                FileLoads::c_done_scanned.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (hit != ~size_t{0}) {
            ranges.push_back({p[hit].buf, p[hit].len});
            p.erase(p.begin() + static_cast<std::ptrdiff_t>(hit));
        } else {
            // not identified: every read in flight on the file counts as loaded (an extra upload at most); they stay pending for their own completion
            FileLoads::c_done_unmatched.fetch_add(1, std::memory_order_relaxed);
            for (const size_t i : same) {
                ranges.push_back({p[i].buf, p[i].len});
            }
        }
    }
    // A18 step 3: a range that is a redirected read's host buffer: its bytes go to the address-less range it was meant for (the host buffer is freed when the
    // read itself is the one that finished, i.e. its pending entry is gone)
    std::vector<std::pair<u64, std::unique_ptr<std::vector<u8>>>> done_hosts;
    std::vector<std::pair<u64, u64>> plain;
    {
        std::scoped_lock lock{FileLoads::mutex};
        for (const auto& [buf, len] : ranges) {
            const auto it = FileLoads::redirects.find(buf);
            if (it == FileLoads::redirects.end()) {
                plain.push_back({buf, len});
                continue;
            }
            const bool still_pending = std::any_of(FileLoads::pending.begin(), FileLoads::pending.end(), [&](const FileLoads::Pending& e) { return e.buf == buf; });
            if (still_pending) {
                continue; // (an unmatched completion of another read on the file: this one's bytes are not known to be there yet)
            }
            done_hosts.push_back({it->second.phantom, std::move(it->second.host)});
            FileLoads::redirects.erase(it);
        }
    }
    if (static_cast<s32>(error) != 0) {
        return 0; // review B2: a failed read brought no data (the engine marks its file state failed): nothing is uploaded; the pending entry is gone
    }
    for (const auto& [phantom, host] : done_hosts) {
        Core::Device::Hook::LoadMemory(phantom, host->size(), false, host->data());
    }
    for (const auto& [buf, len] : plain) {
        FileLoads::Loaded(buf, len);
    }
    return 0; // the original runs (it deletes the op)
}

u64 FindFileHandler(const std::string& name) {
    if (name == "a18_file_texture") { // A18 step 2 (native_a18_phantom.cpp)
        return reinterpret_cast<u64>(&A18FileTexture);
    }
    if (name == "a18_payload_read") {
        return reinterpret_cast<u64>(&A18PayloadRead);
    }
    if (name == "file_read_sync") {
        return reinterpret_cast<u64>(&FileReadSync);
    }
    if (name == "file_read_async") {
        return reinterpret_cast<u64>(&FileReadAsync);
    }
    if (name == "file_read_done") {
        return reinterpret_cast<u64>(&FileReadDone);
    }
    return 0;
}

} // namespace Core::NativeDraw
