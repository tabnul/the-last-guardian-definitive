// SPDX-License-Identifier: GPL-2.0-or-later
// See native_ctx_trace.h.

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

#include "native/native_ctx_trace.h"

namespace Core::NativeCtxTrace {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}

constexpr u32 Slots = 160;

struct Entry {
    u32 slot = 0;
    std::array<u64, 7> args{};
    u64 ret = 0;
    std::vector<u64> data;
    bool operator==(const Entry& o) const {
        return slot == o.slot && args == o.args && data == o.data;
    }
};

struct State {
    u64 ctx = 0, original = 0;
    bool forward = true;
    std::vector<Entry> engine, ours;
    std::array<std::vector<u64>, Slots> returns;
    std::array<size_t, Slots> next{};
};
thread_local State* state = nullptr;
/// The swapped context's own table, for calls from other threads while a record is open (they are forwarded, not recorded).
std::atomic<u64> swapped_original{0};
thread_local std::vector<u8> map_scratch;

/// How many arguments (after the context) each slot takes, and which of them point at data: arrays (first, count, pointer) or constant bytes.
u32 ArgCount(u32 slot) {
    switch (slot) {
    case 0xa0:
    case 0xa8:
    case 0xc0:
        return 0;
    case 0xc8:
        return 2;
    case 0x28:
    case 0x30:
    case 0x38:
    case 0x40:
    case 0x50:
    case 0x58:
    case 0xb8:
        return 3;
    case 0x48:
        return 4;
    case 0x98:
    case 0xd0:
        return 6;
    default:
        return 5;
    }
}

/// The 64-bit (pointer) arguments of the known slots; every other argument of a known slot is 32-bit (its register's upper half is undefined).
bool Wide(u32 slot, u32 arg) {
    switch (slot) {
    case 0x38: // CSSetShader(shader, ...)
    case 0x98: // Map(buffer, ...)
    case 0xc8: // Unmap(buffer, ...)
        return arg == 0;
    case 0xd0: // UpdateSubresource(buffer, sub, box, source, ...)
        return arg == 0 || arg == 2 || arg == 3;
    case 0x28:
    case 0x30:
    case 0x40:
    case 0x48:
        return arg >= 2;
    case 0x50:
    case 0x58:
    case 0xa0:
    case 0xa8:
    case 0xb8:
    case 0xc0:
        return false;
    default:
        return true;
    }
}

void Capture(Entry& e) {
    const u32 count = ArgCount(e.slot);
    for (u32 k = 0; k < e.args.size(); ++k) {
        if (k >= count) {
            e.args[k] = 0;
        } else if (!Wide(e.slot, k)) {
            e.args[k] &= 0xffffffffull;
        }
    }
    switch (e.slot) {
    case 0x28:
    case 0x30:
    case 0x40:
    case 0x48: // (first, count, pointer[, initial counts])
        if (e.args[2] != 0) {
            for (u64 k = 0; k < e.args[1] && k < 128; ++k) {
                e.data.push_back(R<u64>(e.args[2] + 8 * k));
            }
        }
        e.args[2] = e.args[2] != 0;
        if (e.slot == 0x48) {
            if (e.args[3] != 0) {
                for (u64 k = 0; k < e.args[1] && k < 128; ++k) {
                    e.data.push_back(R<u32>(e.args[3] + 4 * k));
                }
            }
            e.args[3] = e.args[3] != 0;
        }
        break;
    case 0xd0: // UpdateSubresource(buffer, sub, box, source, row pitch, depth pitch): the first 0x100 bytes of the source
        for (u64 k = 0; k < 0x20; ++k) {
            e.data.push_back(R<u64>(e.args[3] + 8 * k));
        }
        e.args[3] = 0;
        break;
    case 0x98: // Map(buffer, sub, type, flags, size, out)
        e.args[5] = 0;
        break;
    default:
        break;
    }
}

template <u32 K, bool Forward>
u64 PS4_SYSV_ABI Thunk(u64 self, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g) {
    if (state == nullptr) {
        using Call = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64);
        return reinterpret_cast<Call>(R<u64>(swapped_original.load() + 8 * K))(self, a, b, c, d, e, f, g);
    }
    State& s = *state;
    Entry entry;
    entry.slot = K * 8;
    entry.args = {a, b, c, d, e, f, g};
    Capture(entry);
    if constexpr (Forward) {
        using Call = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64);
        const u64 ret = reinterpret_cast<Call>(R<u64>(s.original + 8 * K))(self, a, b, c, d, e, f, g);
        entry.ret = ret;
        s.returns[K].push_back(ret);
        s.engine.push_back(std::move(entry));
        return ret;
    } else {
        u64 ret = 0;
        if (s.next[K] < s.returns[K].size()) {
            ret = s.returns[K][s.next[K]++];
        }
        if (K * 8 == 0x98 && f != 0) {
            map_scratch.assign(static_cast<size_t>(e) + 0x100, 0); // a dry Map writes into scratch memory
            const u64 address = reinterpret_cast<u64>(map_scratch.data());
            std::memcpy(reinterpret_cast<void*>(f), &address, 8);
        }
        entry.ret = ret;
        s.ours.push_back(std::move(entry));
        return ret;
    }
}

template <bool Forward, size_t... I>
std::array<u64, Slots> MakeThunks(std::index_sequence<I...>) {
    return {reinterpret_cast<u64>(&Thunk<static_cast<u32>(I), Forward>)...};
}
const std::array<u64, Slots>& ForwardTable() {
    static const auto t = MakeThunks<true>(std::make_index_sequence<Slots>{});
    return t;
}
const std::array<u64, Slots>& DryTable() {
    static const auto t = MakeThunks<false>(std::make_index_sequence<Slots>{});
    return t;
}

struct Result {
    u64 runs = 0, same = 0, differ = 0, count_differ = 0;
    std::string first;
};
std::mutex results_mutex;
std::map<std::string, Result> results;

void Swap(u64 ctx, const std::array<u64, Slots>& table) {
    const u64 address = reinterpret_cast<u64>(table.data());
    std::memcpy(reinterpret_cast<void*>(ctx), &address, 8);
}

std::string Describe(const Entry& e) {
    std::string out;
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "slot %#x args", e.slot);
    out = buffer;
    for (u32 k = 0; k < ArgCount(e.slot); ++k) {
        std::snprintf(buffer, sizeof(buffer), " %#llx", static_cast<unsigned long long>(e.args[k]));
        out += buffer;
    }
    out += " data " + std::to_string(e.data.size());
    if (!e.data.empty()) {
        std::snprintf(buffer, sizeof(buffer), " [0] %#llx", static_cast<unsigned long long>(e.data[0]));
        out += buffer;
    }
    return out;
}

} // namespace

bool Active() {
    return state != nullptr;
}

void BeginEngine(u64 ctx) {
    if (state != nullptr) {
        return;
    }
    state = new State;
    state->ctx = ctx;
    state->original = R<u64>(ctx);
    swapped_original.store(state->original);
    Swap(ctx, ForwardTable());
}

bool Finish(const char* name, const std::function<void()>& ours) {
    if (state == nullptr) {
        return false;
    }
    State& s = *state;
    s.forward = false;
    Swap(s.ctx, DryTable());
    ours();
    std::memcpy(reinterpret_cast<void*>(s.ctx), &s.original, 8);
    std::lock_guard lock{results_mutex};
    Result& r = results[name];
    ++r.runs;
    bool same = s.engine.size() == s.ours.size();
    if (!same) {
        ++r.count_differ;
    }
    const size_t n = std::min(s.engine.size(), s.ours.size());
    for (size_t k = 0; k < n; ++k) {
        if (!(s.engine[k] == s.ours[k])) {
            same = false;
            if (r.first.empty()) {
                r.first = "call " + std::to_string(k) + ": engine " + Describe(s.engine[k]) + " / ours " + Describe(s.ours[k]);
            }
            break;
        }
    }
    if (!same && r.first.empty()) {
        r.first = "calls: engine " + std::to_string(s.engine.size()) + " / ours " + std::to_string(s.ours.size());
    }
    ++(same ? r.same : r.differ);
    delete state;
    state = nullptr;
    return true;
}

nlohmann::json Report() {
    nlohmann::json out = nlohmann::json::object();
    std::lock_guard lock{results_mutex};
    for (const auto& [name, r] : results) {
        out[name] = {{"runs", r.runs}, {"same", r.same}, {"differ", r.differ}, {"count_differ", r.count_differ}, {"first", r.first}};
    }
    return out;
}

} // namespace Core::NativeCtxTrace
