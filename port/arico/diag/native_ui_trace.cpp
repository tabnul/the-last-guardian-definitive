// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/diag/switch_reader.h"
#include "arico/diag/native_ui_trace.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

#include <filesystem>
#include <fstream>

#include <fmt/format.h>

#include "base/folders.h"

#include "platform/native_content.h"
#include "arico/diag/native_debug_server.h"

namespace Core::UiTrace {

namespace {

struct Read {
    std::string kind;
    u64 address{};
    u64 size{};
    u64 hash{};
    std::string hex;
    std::string floats;
};

struct Draw {
    u64 seq{};
    u64 ps{};
    u64 vs{};
    u64 color0{};
    u32 count{};
    u32 instances{};
    u32 caller{};
    std::vector<Read> reads;
    u32 reads_total{};
};

struct Frame {
    u32 frame{};
    std::vector<Draw> draws;
};

/// A change between two consecutive frames of traced draws (the title menu is static, so a change is what the owner sees as a glitch). The colour block (160 bytes: the blinking text) is left out of the comparison.
struct Change {
    Frame before;
    Frame after;
};

/// A GPU write into the memory of an image that a traced draw sampled.
struct Write {
    const char* by{};
    u64 address{};
    u64 size{};
    u64 seq{};
    u64 caller{};
    u32 frame{};
    u64 number{}; ///< running number: the order of the writes
};
/// A memory copy of at least 64 KB (the text pictures are made by copies of 128 KB).
struct Copy {
    u64 dst{};
    u64 src{};
    u64 size{};
    u64 seq{};
    u64 caller{};
    u32 frame{};
    u64 number{};
    u64 src_hash{}; ///< hash of the source memory when the raster thread took the copy (0: unreadable)
    u64 src_upload_hash{}; ///< hash of the memory the last image upload at the source address read (0: never uploaded)
    u32 src_upload_frame{};
    std::string path;
    u32 src_nonzero_chunks{};
    std::vector<std::array<u64, 5>> srcw; ///< who wrote the source range when this copy ran: {copy number, frame, 1 = copy, overlap start, overlap size} (time correct chain)
    int queued{0}; ///< readbacks queued for this copy (diagnostics: a result that never arrives)
};

/// Hash of a guest range in 64 byte chunks (HashChunksGuarded) folded into one value; nonzero chunk count in `nonzero`.
u64 RangeHash(u64 address, u64 size, u32* nonzero) {
    const u64 chunks = size / 64;
    std::vector<u32> hashes(chunks);
    if (chunks == 0 || !Core::NativeContent::HashChunksGuarded(address, chunks, 64, hashes.data())) {
        return 0;
    }
    static u32 zero_hash = 0;
    static bool zero_known = false;
    if (!zero_known) {
        std::vector<u8> z(64, 0);
        Core::NativeContent::HashChunksGuarded(reinterpret_cast<u64>(z.data()), 1, 64, &zero_hash);
        zero_known = true;
    }
    u64 h = 1469598103934665603ull;
    u32 nz = 0;
    for (const u32 v : hashes) {
        h = (h ^ v) * 1099511628211ull;
        nz += v != zero_hash ? 1 : 0;
    }
    if (nonzero != nullptr) {
        *nonzero = nz;
    }
    return h;
}
std::deque<Copy> copies;
std::deque<Write> writes;
u64 write_number = 0;

/// Provenance (2026-11-07): who made the memory of every range the GPU wrote last: [lo, hi) -> writer. Ranges never overlap. A copy names its source, so the chain image <- copy <- source <- ... can be followed.
struct Prov {
    u64 hi{};
    const char* by{};
    u64 src{}; ///< for a copy: the source address (0 otherwise)
    u32 frame{};
    u64 seq{};
    u64 caller{};
    u64 number{};
};
std::map<u64, Prov> prov;
struct CopyResult {
    u32 nonzero_chunks{};
    u64 hash{};
    s64 src_nonzero_chunks{-1}; ///< the source image just before an image copy (-1 unknown)
    u64 src_hash{};
};
std::map<u64, CopyResult> copy_results; ///< by copy number
struct Shot {
    u32 frame{};
    u32 last_asked{};
    u64 size{};
    std::string file;
    std::string info;
};
std::map<u64, Shot> shots;

std::string SrcwJson(const Copy& c) {
    std::string out = "[";
    for (size_t i = 0; i < c.srcw.size(); ++i) {
        const auto& w = c.srcw[i];
        out += fmt::format("{}[{},{},{},\"{:x}\",{}]", i ? "," : "", w[0], w[1], w[2], w[3], w[4]);
    }
    return out + "]";
}

std::atomic<bool> armed{false};
std::mutex mutex;
std::vector<u32> ps_filter;
std::deque<Frame> frames;
std::deque<Change> changes;
u64 changes_total = 0;

std::string FrameJson(const Frame& fr) {
    std::string out = fmt::format("{{\"frame\":{},\"draws\":[", fr.frame);
    for (size_t d = 0; d < fr.draws.size(); ++d) {
        const Draw& dr = fr.draws[d];
        out += fmt::format("{}{{\"seq\":{},\"ps\":\"{:x}\",\"vs\":\"{:x}\",\"rt0\":\"{:x}\",\"count\":{},\"instances\":{},\"caller\":\"{:x}\",\"reads_total\":{},\"reads\":[", d ? "," : "", dr.seq, dr.ps, dr.vs,
                           dr.color0, dr.count, dr.instances, dr.caller, dr.reads_total);
        for (size_t i = 0; i < dr.reads.size(); ++i) {
            const Read& r = dr.reads[i];
            out += fmt::format("{}{{\"kind\":\"{}\",\"address\":\"{:x}\",\"size\":{},\"hash\":\"{:016x}\",\"hex\":\"{}\",\"floats\":\"{}\"}}", i ? "," : "", r.kind, r.address, r.size, r.hash, r.hex, r.floats);
        }
        out += "]}";
    }
    out += "]}";
    return out;
}

std::vector<u32> ParseList(const std::string& text) {
    std::vector<u32> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find(',', pos);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string item = text.substr(pos, end - pos);
        if (!item.empty()) {
            out.push_back(static_cast<u32>(std::strtoull(item.c_str(), nullptr, 16)));
        }
        pos = end + 1;
    }
    return out;
}

void EnsureInit() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::scoped_lock lock{mutex};
        ps_filter = ParseList(std::string{Core::Diag::Text("TLG_UI_TRACE_PS", "bb4d66bf")});
        if (Core::Diag::On("TLG_UI_TRACE", false, Core::Diag::Off::NotOne)) {
            armed.store(true);
        }
    });
}

} // namespace

bool Armed() {
    EnsureInit();
    return armed.load(std::memory_order_relaxed);
}

void Arm(bool on, const std::string& ps_list) {
    EnsureInit();
    std::scoped_lock lock{mutex};
    if (!ps_list.empty()) {
        ps_filter = ParseList(ps_list);
    }
    armed.store(on);
    if (!on) {
        frames.clear();
    }
}

u64 harvest_pending = 0, harvest_oldest = 0, harvest_current = 0, harvest_side = 0;
bool harvest_side_prev_free = false;
bool harvest_oldest_free = false;

std::string Json() {
    EnsureInit();
    std::scoped_lock lock{mutex};
    std::string out = fmt::format("{{\"armed\":{},\"ps_filter\":[", armed.load() ? "true" : "false");
    for (size_t i = 0; i < ps_filter.size(); ++i) {
        out += fmt::format("{}\"{:x}\"", i ? "," : "", ps_filter[i]);
    }
    out += fmt::format("],\"changes_total\":{},\"changes\":[", changes_total);
    for (size_t c = 0; c < changes.size(); ++c) {
        out += fmt::format("{}{{\"before\":{},\"after\":{}}}", c ? "," : "", FrameJson(changes[c].before), FrameJson(changes[c].after));
    }
    out += fmt::format("],\"harvest\":{{\"pending\":{},\"oldest_tick\":{},\"oldest_free\":{},\"current_tick\":{},\"side_tick\":{},\"side_prev_free\":{}}},\"gpu_writes_total\":{},\"gpu_copies\":[", harvest_pending, harvest_oldest, harvest_oldest_free, harvest_current, harvest_side, harvest_side_prev_free, write_number);
    for (size_t i = 0; i < copies.size(); ++i) {
        const Copy& c = copies[i];
        out += fmt::format("{}{{\"n\":{},\"frame\":{},\"dst\":\"{:x}\",\"src\":\"{:x}\",\"size\":{},\"seq\":{},\"caller\":\"{:x}\",\"src_hash_then\":\"{:x}\",\"src_hash_now\":\"{:x}\",\"src_nonzero_chunks\":{},\"result_nz\":{},\"result_hash\":\"{:x}\",\"src_img_nz\":{},\"src_img_hash\":\"{:x}\",\"src_upload_hash\":\"{:x}\",\"src_upload_frame\":{},\"queued\":{},\"srcw\":{},\"path\":\"{}\"}}", i ? "," : "", c.number, c.frame, c.dst, c.src, c.size, c.seq, c.caller, c.src_hash, RangeHash(c.src, c.size, nullptr), c.src_nonzero_chunks,
                           copy_results.contains(c.number) ? static_cast<s64>(copy_results[c.number].nonzero_chunks) : -1, copy_results.contains(c.number) ? copy_results[c.number].hash : 0ull,
                           copy_results.contains(c.number) ? copy_results[c.number].src_nonzero_chunks : -1, copy_results.contains(c.number) ? copy_results[c.number].src_hash : 0ull, c.src_upload_hash, c.src_upload_frame, c.queued, SrcwJson(c), c.path);
    }
    out += "],\"gpu_writes\":[";
    std::vector<Write> sorted(writes.begin(), writes.end());
    std::ranges::sort(sorted, {}, &Write::number);
    for (size_t i = 0; i < sorted.size(); ++i) {
        const Write& w = sorted[i];
        out += fmt::format("{}{{\"n\":{},\"frame\":{},\"by\":\"{}\",\"address\":\"{:x}\",\"size\":{},\"seq\":{},\"caller\":\"{:x}\"}}", i ? "," : "", w.number, w.frame, w.by, w.address, w.size, w.seq, w.caller);
    }
    out += "],\"shots\":[";
    {
        bool first_shot = true;
        for (const auto& [address, sh] : shots) {
            if (sh.file.empty()) {
                continue;
            }
            out += fmt::format("{}{{\"address\":\"{:x}\",\"frame\":{},\"size\":{},\"file\":\"ui_shots/{}\",\"info\":\"{}\"}}", first_shot ? "" : ",", address, sh.frame, sh.size, sh.file, sh.info);
            first_shot = false;
        }
    }
    out += "],\"provenance\":[";
    if (!frames.empty()) {
        bool first = true;
        for (size_t d = 0; d < frames.back().draws.size(); ++d) {
            for (const Read& r : frames.back().draws[d].reads) {
                if (r.kind.rfind("image", 0) != 0) {
                    continue;
                }
                out += fmt::format("{}{{\"draw\":{},\"image\":\"{:x}\",\"size\":{},\"chain\":[", first ? "" : ",", d, r.address, r.size);
                first = false;
                u64 lo = r.address, size = r.size;
                bool firstc = true;
                for (int level = 0; level < 40 && size != 0; ++level) {
                    u64 next_src = 0;
                    auto it = prov.upper_bound(lo);
                    if (it != prov.begin()) {
                        --it;
                    }
                    for (; it != prov.end() && it->first < lo + size; ++it) {
                        if (it->second.hi <= lo) {
                            continue;
                        }
                        const u64 a = std::max(it->first, lo);
                        const u64 b = std::min(it->second.hi, lo + size);
                        out += fmt::format("{}{{\"level\":{},\"range\":\"{:x}+{}\",\"by\":\"{}\",\"src\":\"{:x}\",\"frame\":{},\"seq\":{},\"caller\":\"{:x}\",\"n\":{}}}", firstc ? "" : ",", level, a, b - a, it->second.by,
                                           it->second.src != 0 ? it->second.src + (a - it->first) : 0, it->second.frame, it->second.seq, it->second.caller, it->second.number);
                        firstc = false;
                        if (it->second.src != 0 && next_src == 0) {
                            next_src = it->second.src + (a - it->first);
                            size = b - a;
                        }
                    }
                    if (next_src == 0) {
                        break;
                    }
                    lo = next_src;
                }
                out += "]}";
            }
        }
    }
    out += "],\"frames\":[";
    for (size_t f = 0; f < frames.size(); ++f) {
        out += (f ? "," : "") + FrameJson(frames[f]);
    }
    out += "]}";
    return out;
}

} // namespace Core::UiTrace
