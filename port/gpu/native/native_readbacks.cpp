// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A11: see native_readbacks.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "native/native_answer_trace.h"
#include "native/native_intrin.h"
#include <xmmintrin.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include "native/native_answer_trace.h"
#include "native/native_c_path.h"
#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_log.h"
#include "native/native_test_delay.h"
#include "native/native_readbacks.h"

namespace Core::NativeReadbacks {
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
u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_READBACKS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool VerifyOn(const char* what) {
    static const std::string modes = [] { const char* e = std::getenv("TLG_VKB_RB_VERIFY"); return e != nullptr ? std::string{e} : std::string{}; }();
    return modes.find(what) != std::string::npos;
}

constexpr u64 RenderDevice = 0x0689eed8, Allocators = 0x069ac2c0, AsyncMap = 0x02473600;

extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}
void Unlock(u64 address) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(address)).compare_exchange_strong(held, 0);
}
void Call1(u64 ghidra, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ghidra))(a);
}
u64 Map(u64 buffer) {
    u64 out[2] = {}; // the engine's mapped record: data pointer, size and a zero word (16 bytes)
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64*)>(Global(AsyncMap))(buffer, out);
    return out[0];
}
/// A 32-bit counted engine object: the engine's take-and-drop of one reference around a use (a destroyed object, 0xdeadc0de, is left as it is).
void TouchRef32(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    refs.fetch_add(1);
    if (R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    } else {
        Call1(0x01cd54c0, object); // the engine's deferred delete
    }
}
/// The game's spin lock at + 0x14 of `field`: taken here when it is free, else by the game's own function (which sleeps between tries).
void LockField(u64 ghidra, u64 field) {
    u32 free = 0;
    if (!std::atomic_ref<u32>(*reinterpret_cast<u32*>(field + 0x14)).compare_exchange_strong(free, 1)) {
        Call1(ghidra, field);
    }
}
std::atomic<u64> sr_box_runs{0};
/// A box group's three locks held over a run of hits of that group (question_ways bit 128). Not longer than 32 hits: a job that adds to the group meanwhile sleeps 100 us on a taken lock.
struct BoxRun {
    u64 group = 0;
    u32 hits = 0;
    void Take(u64 next) {
        if (next == group && ++hits < 32) {
            return;
        }
        Drop();
        LockField(0x01271980, next + 0x10);
        LockField(0x01271ab0, next + 0x28);
        LockField(0x01271be0, next + 0x48);
        group = next, hits = 0;
        sr_box_runs.fetch_add(1, std::memory_order_relaxed);
    }
    void Drop() {
        if (group != 0) {
            Unlock(group + 0x24);
            Unlock(group + 0x3c);
            Unlock(group + 0x5c);
            group = 0;
        }
    }
};
/// The object `index` of a group's object list (+ 0x28 items, + 0x30 count; or + 0x18 / + 0x20 ... per family), touched as the engine does; 0 when out of range.
u64 GroupObject(u64 items_field, u64 count_field, u32 index) {
    if (index >= R<u32>(count_field)) {
        return 0;
    }
    const u64 object = R<u64>(R<u64>(items_field) + 8ull * index);
    TouchRef32(object);
    return object;
}

/// Where the engine function's writes go: the engine's memory (our run), or a record (the verify's dry run after the engine's own).
struct Sink {
    bool dry = false;
    struct Appended {
        u64 array;
        std::vector<u8> bytes;
    };
    std::vector<Appended> appended;
    std::vector<std::pair<u64, std::vector<u8>>> writes;
    /// An engine array {ptr, u32 count, u32 capacity, u32 allocator id} at `array`: one element appended, the engine's growth (step capped at `step_cap`).
    void Append(u64 array, const void* bytes, u32 size, u32 step_cap) {
        if (dry) {
            appended.push_back({array, std::vector<u8>(static_cast<const u8*>(bytes), static_cast<const u8*>(bytes) + size)});
            return;
        }
        const u32 index = R<u32>(array + 8), wanted = index + 1;
        W<u32>(array + 8, wanted);
        if (wanted > R<u32>(array + 0xc)) {
            Grow(array, Capacity(wanted, step_cap), size);
        }
        std::memcpy(reinterpret_cast<void*>(R<u64>(array) + static_cast<u64>(index) * size), bytes, size);
    }
    /// The capacity the engine gives an array that no longer holds `wanted` elements.
    static u32 Capacity(u32 wanted, u32 step_cap) {
        u32 step = (wanted >> 1) + 1;
        step = step >= step_cap ? step_cap : step;
        const u32 grown = step + wanted;
        return grown >= 0x1fffffff ? 0x1fffffff : grown;
    }
    /// The engine's allocation of an array's storage for `capacity` elements.
    static void Grow(u64 array, u32 capacity, u32 size) {
        W<u32>(array + 0xc, capacity);
        const u64 items = R<u64>(array);
        const u64 bytes_total = static_cast<u64>(capacity) * size;
        if (items == 0) {
            const u64 allocator = R<u64>(Global(Allocators) + 8ull * R<u32>(array + 0x10));
            W<u64>(array, reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Virtual(allocator, 0x20))(allocator, static_cast<u32>(bytes_total), 0x10, 1));
        } else {
            const u32 header = R<u32>(items - 0x10);
            const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(Allocators) + 8ull * (header >> 16)) : 0;
            W<u64>(array, reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32)>(Virtual(allocator, 0x28))(allocator, items, static_cast<u32>(bytes_total),
                                                                                                                   0x10, 1));
        }
    }
    void Write(u64 address, const void* bytes, u32 size) {
        if (dry) {
            writes.push_back({address, std::vector<u8>(static_cast<const u8*>(bytes), static_cast<const u8*>(bytes) + size)});
            return;
        }
        std::memcpy(reinterpret_cast<void*>(address), bytes, size);
    }
    template <class T>
    void Put(u64 address, T value) {
        Write(address, &value, sizeof(T));
    }
};

/// The engine function's stack bytes that leak into records (it copies slots it never set this call): its keep flags (rbp - 0x440) and two slots near its
/// stack guard (rbp - 0x40: the item count pointer of its previous call, rbp - 0x38). Kept per thread as the engine's stack keeps them.
struct StackMirror {
    u8 keep[0x400] = {};
    u64 slot40 = 0;
    u32 slot38 = 0;
};
thread_local StackMirror mirror;

std::atomic<u64> sr_calls{0}, sr_rays{0}, sr_rays_kept{0}, sr_boxes{0}, sr_boxes_kept{0}, sr_index{0}, sr_hits{0}, sr_items{0};

/// Records whose key (`key` offset, 32-bit) repeats keep the one with the smaller distance (+ 0xc), the engine's pairwise order.
void Dedup(u64 records, u32 count, u32 stride, u32 key, u8* keep) {
    for (u32 i = 0; i < count; ++i) {
        if (keep[i] == 0 || i + 1 >= count) {
            continue;
        }
        const u32 k = R<u32>(records + static_cast<u64>(i) * stride + key);
        const float d = R<float>(records + static_cast<u64>(i) * stride + 0xc);
        for (u32 j = i + 1; j < count; ++j) {
            if (R<u32>(records + static_cast<u64>(j) * stride + key) == k) {
                keep[d > R<float>(records + static_cast<u64>(j) * stride + 0xc) ? i : j] = 0;
            }
        }
    }
}

/// Issue 295 (see NoteRecordedTable): the families' tables as BeginRecording saw them when it made their records.
bool LegacyTableOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_READER_TABLE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// A 32-bit counted engine object (+ 8, 0xdeadc0de: not counted / destroyed): one reference taken, or given back as the engine does (the deferred delete off the
/// main thread), the same rules as BeginRecording's mesh set.
void AddRef32(u64 object) {
    if (object != 0 && R<u32>(object + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
    }
}
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    } else {
        Call1(0x01cd54c0, object); // the engine's deferred delete
    }
}
/// One family's table at one recording: its groups, each with one reference of ours (given back when the copy goes, on the guest thread that drops it last).
struct TableCopy {
    u64 recording = 0; ///< the number of the submit that carried the records (0 until submitted)
    std::vector<u64> groups;
    TableCopy() = default;
    TableCopy(const TableCopy&) = delete;
    TableCopy& operator=(const TableCopy&) = delete;
    ~TableCopy() {
        for (const u64 group : groups) {
            ReleaseRef32(group);
        }
    }
};
constexpr u32 Families = 3;
constexpr const char* FamilyNames[Families] = {"rays", "boxes", "items"};
struct TableCopies {
    std::mutex mutex;
    std::array<std::shared_ptr<TableCopy>, Families> pending, submitted;
    u64 submits = 0;
};
TableCopies& Copies() {
    static auto* const copies = new TableCopies; // never destroyed: dropping a copy calls the engine, which is gone at exit
    return *copies;
}
struct FamilyStats {
    std::atomic<u64> copies{0}, reads{0}, records{0}, no_copy{0}, older{0}, differ{0}, past_live{0}, other_live{0}, past_copy{0}, during_recording{0};
};
std::array<FamilyStats, Families> rt_stats;

/// The copies current at one reader pass, taken once after its label wait (so all three families answer for the same recording).
struct ReaderCopies {
    std::array<std::shared_ptr<TableCopy>, Families> copy;
    std::array<bool, Families> during{};
    u64 latest = 0;
};
ReaderCopies TakeCopies() {
    ReaderCopies out;
    auto& copies = Copies();
    std::scoped_lock lock{copies.mutex};
    for (u32 f = 0; f < Families; ++f) {
        out.copy[f] = copies.submitted[f];
        out.during[f] = copies.pending[f] != nullptr;
    }
    out.latest = copies.submits;
    return out;
}

/// The groups of one family's records at one read: from the copy of the recording that made them (the live table with TLG_LEGACY_READER_TABLE=1 or no copy).
/// Every record's index is also checked against the live table (counters only): `past_live` = the old resolve read past the table (the issue 295 crash),
/// `other_live` = it named another group.
class Resolver {
public:
    /// `table_locked`: the reader holds the table's lock here (boxes, items), so the live table is compared with the copy (counters `differ`, `past_live`,
    /// `other_live`); the ray family's reader takes no lock (the engine's own reader neither), so its live table is not read for counters.
    Resolver(const ReaderCopies& copies, u32 family, u64 table, bool table_locked)
        : family_(family), table_(table), copy_(copies.copy[family]), table_locked_(table_locked) {
        auto& s = rt_stats[family_];
        s.reads.fetch_add(1, std::memory_order_relaxed);
        if (copies.during[family]) {
            s.during_recording.fetch_add(1, std::memory_order_relaxed); // a read while a recording of this family is not yet submitted (not expected)
        }
        if (copy_ == nullptr) {
            if (s.no_copy.fetch_add(1, std::memory_order_relaxed) == 0 && !LegacyTableOn()) {
                TLG_LOG(CP, Info, "staging reader: {} records read before any recording noted its table (start, or our BeginRecording off): the table at the read is used",
                        FamilyNames[family_]);
            }
            return;
        }
        if (copy_->recording != copies.latest) {
            s.older.fetch_add(1, std::memory_order_relaxed); // the newest recording made none of this family's records: they are an earlier one's
        }
        if (!table_locked) {
            return;
        }
        const u32 live = R<u32>(table_ + 8);
        bool same = live == copy_->groups.size();
        for (u32 i = 0; same && i < live; ++i) {
            same = R<u64>(R<u64>(table_) + 8ull * i) == copy_->groups[i];
        }
        if (!same) {
            s.differ.fetch_add(1, std::memory_order_relaxed);
        }
    }
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;
    ~Resolver() {
        auto& s = rt_stats[family_];
        s.records.fetch_add(records_, std::memory_order_relaxed);
        s.past_live.fetch_add(past_live_, std::memory_order_relaxed);
        s.other_live.fetch_add(other_live_, std::memory_order_relaxed);
    }
    /// The group of a record whose key names table index `index`; 0 (counted, logged) when the index is past the recording's own table. Counted per pass
    /// (added up when the pass ends); the live table is compared only where the reader holds its lock.
    u64 operator()(u32 index) const {
        ++records_;
        if (copy_ == nullptr) {
            return R<u64>(R<u64>(table_) + 8ull * index); // no copy (start, or TLG_LEGACY_READER_TABLE=1): the engine's resolve, unchecked
        }
        if (table_locked_) {
            const u32 live = R<u32>(table_ + 8);
            if (index >= live) {
                if (past_live_++ == 0 && rt_stats[family_].past_live.load(std::memory_order_relaxed) < 8) {
                    TLG_LOG(CP, Info, "staging reader: a {} record names group {} of its recording's table ({} groups), the table now holds {}: resolved by "
                                      "the recording's copy (issue 295)",
                            FamilyNames[family_], index, copy_->groups.size(), live);
                }
            } else if (index < copy_->groups.size() && R<u64>(R<u64>(table_) + 8ull * index) != copy_->groups[index]) {
                ++other_live_;
            }
        }
        if (index >= copy_->groups.size()) {
            if (rt_stats[family_].past_copy.fetch_add(1, std::memory_order_relaxed) < 8) {
                TLG_LOG(CP, Error, "staging reader: a {} record names group {} of a recording whose table held {} groups: record not read (issue 295)",
                        FamilyNames[family_], index, copy_->groups.size());
            }
            return 0;
        }
        return copy_->groups[index];
    }

private:
    u32 family_;
    u64 table_;
    std::shared_ptr<TableCopy> copy_;
    bool table_locked_;
    mutable u64 records_ = 0, past_live_ = 0, other_live_ = 0;
};

std::atomic<u64> sr_bulk{0}, sr_bulk_groups{0}, sr_bulk_refused{0};
/// The box hits of one pass at once (question_ways bit 1024). The game takes a group's three locks, touches the hit's object, appends and unlocks, once a hit. Here: every group's locks
/// once, its list grown once to the capacity those appends would have ended with, the hits written straight into it, each object touched once (a take and a drop of a reference). The
/// lists' contents and counts are the same, in the same order. False (nothing done): a group with a filter of its own, which must be asked hit by hit, or more than 64 groups.
bool BoxBulk(Sink& sink, const Resolver& group_at, u64 records, u32 n, const u8* keep) {
    struct Group {
        u64 group;
        u32 hits, next;
    };
    std::array<Group, 64> groups;
    u32 count = 0, last = 0;
    thread_local std::vector<u8> of;
    of.assign(n, 0xff);
    for (u32 i = 0; i < n; ++i) {
        const u64 group = group_at(R<u32>(records + 0x90ull * i + 0x80) >> 16);
        if (group == 0) {
            continue; // past the recording's table (counted, logged)
        }
        if (count == 0 || groups[last].group != group) {
            for (last = 0; last < count && groups[last].group != group; ++last) {
            }
            if (last == count) {
                if (count == groups.size() || R<u64>(group + 0x40) != 0) {
                    sr_bulk_refused.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                groups[count++] = {group, 0, 0};
            }
        }
        ++groups[last].hits;
        of[i] = static_cast<u8>(last);
    }
    u32 kept = 0;
    for (u32 g = 0; g < count; ++g) {
        const u64 group = groups[g].group, array = group + 0x48;
        LockField(0x01271980, group + 0x10);
        LockField(0x01271ab0, group + 0x28);
        LockField(0x01271be0, array);
        kept += groups[g].hits;
        if (!sink.dry) {
            groups[g].next = R<u32>(array + 8);
            const u32 wanted = groups[g].next + groups[g].hits;
            u32 capacity = R<u32>(array + 0xc);
            const bool grows = wanted > capacity;
            while (wanted > capacity) { // (the appends that would not have fitted, one after another)
                capacity = Sink::Capacity(std::max(capacity, groups[g].next) + 1, 0x5555);
            }
            if (grows) {
                Sink::Grow(array, capacity, 0xc0);
            }
        }
    }
    std::array<u64, 256> touched{};
    for (u32 i = 0; i < n; ++i) {
        if (of[i] == 0xff) {
            continue;
        }
        Group& g = groups[of[i]];
        const u64 record = records + 0x90ull * i;
        const u32 key = R<u32>(record + 0x80), word = R<u32>(record + 0x84);
        if (const u32 at = word >> 16; at < R<u32>(g.group + 0x30)) {
            const u64 object = R<u64>(R<u64>(g.group + 0x28) + 8ull * at);
            u64& seen = touched[(object >> 4) & 0xff];
            if (seen != object) {
                TouchRef32(object);
                seen = object;
            }
        }
        u8 entry[0xc0];
        std::memcpy(entry, reinterpret_cast<const void*>(record), 0x80);
        std::memcpy(entry + 0x80, reinterpret_cast<const void*>(Global(0x024fd8a0)), 0x20); // the name template "knN knN knN"
        const u32 ids[3] = {word >> 16, key & 0xffff, word & 0xffff};
        std::memcpy(entry + 0xa0, ids, sizeof(ids));
        std::memcpy(entry + 0xac, keep, 0xc);
        std::memset(entry + 0xb8, 0, 8);
        if (sink.dry) {
            sink.Append(g.group + 0x48, entry, 0xc0, 0x5555);
        } else {
            std::memcpy(reinterpret_cast<void*>(R<u64>(g.group + 0x48) + 0xc0ull * g.next++), entry, 0xc0);
        }
    }
    for (u32 g = 0; g < count; ++g) {
        const u64 group = groups[g].group;
        if (!sink.dry) {
            W<u32>(group + 0x48 + 8, groups[g].next);
        }
        Unlock(group + 0x24);
        Unlock(group + 0x3c);
        Unlock(group + 0x5c);
    }
    sr_boxes_kept.fetch_add(kept, std::memory_order_relaxed);
    sr_bulk.fetch_add(1, std::memory_order_relaxed);
    sr_bulk_groups.fetch_add(count, std::memory_order_relaxed);
    return true;
}
thread_local Core::AnswerTrace::Read* t_read = nullptr; ///< answer trace: this pass's record
void Stamp(std::atomic<u64> Core::AnswerTrace::Read::*at) {
    if (t_read != nullptr) [[unlikely]] {
        (t_read->*at).store(Core::AnswerTrace::NowNs());
    }
}

void ReaderBody(u64 rd, u64 frame, Sink& sink, StackMirror& stack) {
    if (!sink.dry && R<u64>(rd + 0x2c0) != 0) {
        Call1(0x02473180, R<u64>(rd + 0x2c0)); // the CPU waits the async queue's label
        W<u64>(R<u64>(rd + 0x2c0), 0x11);
        Call1(0x0246e8e0, R<u64>(R<u64>(R<u64>(Global(RenderDevice)) + 0x2c8) + 0x30258)); // a new async batch
    }
    Stamp(&Core::AnswerTrace::Read::waited);
    const ReaderCopies copies = TakeCopies(); // issue 295: after the label wait, once for the three families
    u64 result = R<u64>(frame + 0x31e90);
    // block 1: the ray hits (0x70-byte records, at most 0x400) into each group's list (+ 0x58, 0x80-byte entries)
    if (R<u32>(rd + 0x2710) != 0) {
        const u64 counter = Map(R<u64>(rd + 0x26f8));
        const u64 records = Map(R<u64>(rd + 0x26f0));
        u32 n = 0;
        const u32 count = R<u32>(counter);
        if (count != 0) {
            n = count < 0x400 ? count : 0x400;
            const Resolver group_at(copies, 0, frame + 0x31e30, false);
            for (u32 i = 0; i < n; ++i) {
                const u64 record = records + 0x70ull * i;
                const u64 group = group_at(R<u16>(record + 0x6a));
                if (group == 0) {
                    stack.keep[i] = 0; // past the recording's table (counted, logged)
                    continue;
                }
                Call1(0x01583580, group + 0x10);
                Call1(0x01271ab0, group + 0x28);
                Call1(0x015836b0, group + 0x58);
                const u64 filter = R<u64>(group + 0x50);
                if (filter == 0) {
                    stack.keep[i] = 1;
                } else {
                    const u32 word = R<u32>(record + 0x6c);
                    const u64 object = GroupObject(group + 0x28, group + 0x30, word >> 16);
                    stack.keep[i] = object != 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u32)>(filter)(object, word & 0xffff) != 0 ? 1 : 0;
                }
                Unlock(group + 0x24);
                Unlock(group + 0x3c);
                Unlock(group + 0x6c);
            }
            Dedup(records, n, 0x70, 0x68, stack.keep);
            for (u32 i = 0; i < n; ++i) {
                if (stack.keep[i] == 0) {
                    continue;
                }
                const u64 record = records + 0x70ull * i;
                const u32 key = R<u32>(record + 0x68), word = R<u32>(record + 0x6c);
                const u64 group = group_at(key >> 16);
                if (group == 0) {
                    continue; // past the recording's table (counted, logged)
                }
                Call1(0x01583580, group + 0x10);
                Call1(0x01271ab0, group + 0x28);
                Call1(0x015836b0, group + 0x58);
                if (GroupObject(group + 0x28, group + 0x30, word >> 16) != 0) {
                    u8 entry[0x80];
                    std::memcpy(entry, reinterpret_cast<const void*>(record), 0x68);
                    const u32 ids[3] = {word >> 16, key & 0xffff, word & 0xffff};
                    std::memcpy(entry + 0x68, ids, sizeof(ids));
                    std::memcpy(entry + 0x74, &stack.slot40, 8);
                    std::memcpy(entry + 0x7c, &stack.slot38, 4);
                    sink.Append(group + 0x58, entry, 0x80, 0x8000);
                    sr_rays_kept.fetch_add(1, std::memory_order_relaxed);
                }
                Unlock(group + 0x24);
                Unlock(group + 0x3c);
                Unlock(group + 0x6c);
            }
            if (!sink.dry) {
                Unlock(frame + 0x31e44); // taken by BeginRecording, not here (a dry run after the engine's must not release it again)
            }
            sr_rays.fetch_add(n, std::memory_order_relaxed);
        }
        if (result != 0) {
            sink.Put<u32>(result + 0x60, n);
            sink.Put<u32>(result + 0x64, 0x100);
            sink.Put<s32>(result + 0x68, static_cast<s32>(static_cast<s64>(static_cast<float>(n) * R<float>(Global(0x024f14f0)))));
        }
        result = R<u64>(frame + 0x31e90);
    }
    Stamp(&Core::AnswerTrace::Read::rays_done);
    // block 2: the box hits (0x90-byte records, at most 0x2000) into each group's list (+ 0x48, 0xc0-byte entries)
    if (R<u32>(frame + 0x31e68) != 0) {
        const u64 table = frame + 0x31e60;
        Call1(0x01ce58e0, table);
        bool active = false;
        for (u32 g = 0; g < R<u32>(frame + 0x31e68); ++g) {
            const u64 group = R<u64>(R<u64>(table) + 8ull * static_cast<s32>(g));
            if (R<u32>(group + 0x18) != 0 && R<u32>(group + 0x30) != 0) {
                active = true;
            }
        }
        Unlock(frame + 0x31e74);
        if (active) {
            const u64 counter = Map(R<u64>(rd + 0x27a8));
            const u64 records = Map(R<u64>(rd + 0x27a0));
            u32 n = 0;
            const u32 count = R<u32>(counter);
            if (count != 0) {
                n = count < 0x2000 ? count : 0x2000;
                Call1(0x01ce58e0, table);
                const Resolver group_at(copies, 1, table, true);
                const bool runs = (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionRuns) != 0;
                BoxRun run;
                const bool bulk = (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionBulk) != 0 && BoxBulk(sink, group_at, records, n, stack.keep);
                for (u32 i = 0; !bulk && i < n; ++i) {
                    const u64 record = records + 0x90ull * i;
                    const u32 key = R<u32>(record + 0x80), word = R<u32>(record + 0x84);
                    const u64 group = group_at(key >> 16);
                    if (group == 0) {
                        continue; // past the recording's table (counted, logged)
                    }
                    if (runs) {
                        run.Take(group);
                    } else {
                        Call1(0x01271980, group + 0x10);
                        Call1(0x01271ab0, group + 0x28);
                        Call1(0x01271be0, group + 0x48);
                    }
                    const u64 object = GroupObject(group + 0x28, group + 0x30, word >> 16);
                    const u64 filter = R<u64>(group + 0x40);
                    const bool kept = filter == 0 || (object != 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u32)>(filter)(object, word & 0xffff) != 0);
                    if (kept) {
                        u8 entry[0xc0];
                        std::memcpy(entry, reinterpret_cast<const void*>(record), 0x80);
                        std::memcpy(entry + 0x80, reinterpret_cast<const void*>(Global(0x024fd8a0)), 0x20); // the name template "knN knN knN"
                        const u32 ids[3] = {word >> 16, key & 0xffff, word & 0xffff};
                        std::memcpy(entry + 0xa0, ids, sizeof(ids));
                        std::memcpy(entry + 0xac, stack.keep, 0xc);
                        std::memset(entry + 0xb8, 0, 8);
                        sink.Append(group + 0x48, entry, 0xc0, 0x5555);
                        sr_boxes_kept.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (!runs) {
                        Unlock(group + 0x24);
                        Unlock(group + 0x3c);
                        Unlock(group + 0x5c);
                    }
                }
                run.Drop();
                Unlock(frame + 0x31e74);
                sr_boxes.fetch_add(n, std::memory_order_relaxed);
            }
            if (result != 0) {
                sink.Put<u32>(result + 0x30, n);
                sink.Put<u32>(result + 0x34, 0x2000);
                sink.Put<s32>(result + 0x38, static_cast<s32>(static_cast<s64>(static_cast<float>(n) * R<float>(Global(0x024f14f4)))));
            }
        }
    }
    Stamp(&Core::AnswerTrace::Read::boxes_done);
    // block 3: the item group (FrameData + 0x31e48): the index list's records into the groups' items, the nearest hits, the item hits
    if (R<u32>(frame + 0x31e50) != 0) {
        result = R<u64>(frame + 0x31e90);
        const u64 table = frame + 0x31e48;
        const u64 items_a = Map(R<u64>(rd + 0x2840));
        const u64 hits_count = Map(R<u64>(rd + 0x2870));
        const u64 hits = Map(R<u64>(rd + 0x2868));
        const u64 items_count = Map(R<u64>(rd + 0x2890));
        stack.slot40 = items_count;
        const u64 items_c = Map(R<u64>(rd + 0x2888));
        const u64 index_count = Map(R<u64>(rd + 0x28b0));
        const u64 index_list = Map(R<u64>(rd + 0x28a8));
        std::optional<Resolver> group_at; // made under the table's lock, at its first take below
        const auto item_group = [&](u32 key) { return (*group_at)(key >> 16); };
        const auto snapshot = [](u64 group) {
            Call1(0x012819c0, group + 0x30);
            Call1(0x01271ab0, group + 0x18);
            Call1(0x01281af0, group + 0x48);
        };
        const auto release = [](u64 group) {
            Unlock(group + 0x44);
            Unlock(group + 0x2c);
            Unlock(group + 0x5c);
        };
        // (a) the listed A records (10 words): an item's three corners (w = 1)
        {
            const u32 n = R<u32>(index_count);
            std::memset(stack.keep, 0, 4);
            std::vector<u32> indices(n);
            for (u32 i = 0; i < n; ++i) {
                indices[i] = R<u32>(index_list + 4ull * i);
            }
            Call1(0x01c995b0, table);
            group_at.emplace(copies, 2, table, true);
            for (u32 i = 0; i < n; ++i) {
                const u64 record = items_a + 0x28ull * indices[i];
                const u32 key = R<u32>(record + 0x24);
                const u64 group = item_group(key);
                if (group == 0) {
                    continue; // past the recording's table (counted, logged)
                }
                snapshot(group);
                const u32 item = key & 0xffff;
                if (item < R<u32>(group + 0x38)) {
                    const u64 at = R<u64>(group + 0x30) + 0xf0ull * item;
                    float corners[12];
                    for (u32 c = 0; c < 3; ++c) {
                        std::memcpy(&corners[4 * c], reinterpret_cast<const void*>(record + 0xc * c), 0xc);
                        corners[4 * c + 3] = 1.0f;
                    }
                    sink.Write(at, corners, sizeof(corners));
                }
                release(group);
            }
            Unlock(frame + 0x31e5c);
            sr_index.fetch_add(n, std::memory_order_relaxed);
        }
        // (b) the nearest hit per item (0x30-byte records, at most 0x400): hit flag, ids, hit point on the item's segment, the record
        u32 nb = 0;
        {
            const u32 count = R<u32>(hits_count);
            if (count != 0) {
                nb = count < 0x400 ? count : 0x400;
                std::memset(stack.keep, 1, nb);
                Dedup(hits, nb, 0x30, 0x28, stack.keep);
                Call1(0x01c995b0, table);
                for (u32 i = 0; i < nb; ++i) {
                    if (stack.keep[i] == 0) {
                        continue;
                    }
                    const u64 record = hits + 0x30ull * i;
                    const u32 key = R<u32>(record + 0x28), word = R<u32>(record + 0x2c);
                    const u64 group = item_group(key);
                    if (group == 0) {
                        continue; // past the recording's table (counted, logged)
                    }
                    snapshot(group);
                    const u32 item = key & 0xffff;
                    if (item < R<u32>(group + 0x38)) {
                        const u64 at = R<u64>(group + 0x30) + 0xf0ull * item;
                        sink.Put<u32>(at + 0x60, 1);
                        sink.Put<u32>(at + 0xa8, word >> 16);
                        sink.Put<u32>(at + 0xac, word & 0xffff);
                        sink.Put<u32>(at + 0xa0, R<u32>(record + 0x20));
                        sink.Put<u32>(at + 0xa4, R<u32>(record + 0x24));
                        const float t = R<float>(record + 0xc);
                        const auto f = [at](u32 o) { return R<float>(at + o); };
                        const float point[3] = {(f(0x40) + f(0x00)) + (f(0x50) - f(0x40)) * t, (f(0x44) + f(0x04)) + (f(0x54) - f(0x44)) * t,
                                                (f(0x48) + f(0x08)) + (f(0x58) - f(0x48)) * t};
                        sink.Write(at + 0x70, point, sizeof(point));
                        sink.Put<u32>(at + 0x7c, R<u32>(at + 0xc));
                        sink.Write(at + 0x80, reinterpret_cast<const void*>(record), 0x20);
                        sr_hits.fetch_add(1, std::memory_order_relaxed);
                    }
                    release(group);
                }
                Unlock(frame + 0x31e5c);
            }
            if (result != 0) {
                sink.Put<u32>(result + 0xa4, nb);
                sink.Put<u32>(result + 0xa8, 0x100);
                sink.Put<s32>(result + 0xac, static_cast<s32>(static_cast<s64>(static_cast<float>(nb) * R<float>(Global(0x024f14f0)))));
            }
        }
        // (c) the item hits (0x90-byte records, at most 0x1000) into each group's list (+ 0x48, 0xb0-byte entries)
        {
            const u32 count = R<u32>(items_count);
            u32 nc = 0;
            if (count != 0) {
                nc = count < 0x1000 ? count : 0x1000;
                Call1(0x01c995b0, table);
                for (u32 i = 0; i < nc; ++i) {
                    const u64 record = items_c + 0x90ull * i;
                    const u32 key = R<u32>(record + 0x80), word = R<u32>(record + 0x84);
                    const u64 group = item_group(key);
                    if (group == 0) {
                        continue; // past the recording's table (counted, logged)
                    }
                    snapshot(group);
                    u8 entry[0xb0];
                    std::memcpy(entry, reinterpret_cast<const void*>(record), 0x80);
                    std::memcpy(entry + 0x80, reinterpret_cast<const void*>(Global(0x024fd8a0)), 0x20);
                    const u32 ids[3] = {key & 0xffff, word >> 16, word & 0xffff};
                    std::memcpy(entry + 0xa0, ids, sizeof(ids));
                    std::memset(entry + 0xac, 0, 4);
                    sink.Append(group + 0x48, entry, 0xb0, 0x5d17);
                    release(group);
                }
                Unlock(frame + 0x31e5c);
                sr_items.fetch_add(nc, std::memory_order_relaxed);
            }
            if (result != 0) {
                sink.Put<u32>(result + 0x94, nc);
                sink.Put<u32>(result + 0x98, 0x1000);
                sink.Put<s32>(result + 0x9c, static_cast<s32>(static_cast<s64>(static_cast<float>(nc) * R<float>(Global(0x024f14f8)))));
            }
        }
    }
}

thread_local u64 traced_rd = 0, traced_frame = 0;
std::atomic<u64> srv_runs{0}, srv_same{0}, srv_differ{0}, srv_entries{0}, srv_writes{0};
std::mutex srv_mutex;
std::string srv_first;

} // namespace

void NoteRecordedTable(u32 family, u64 table) {
    if (family >= Families || LegacyOn() || LegacyTableOn()) {
        return; // the switch gives the old resolve back whole: no copy, no reference held
    }
    auto copy = std::make_shared<TableCopy>();
    const u32 count = R<u32>(table + 8);
    copy->groups.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        const u64 group = R<u64>(R<u64>(table) + 8ull * i);
        AddRef32(group);
        copy->groups.push_back(group);
    }
    rt_stats[family].copies.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<TableCopy> old;
    {
        auto& copies = Copies();
        std::scoped_lock lock{copies.mutex};
        old = std::move(copies.pending[family]); // a second recording before the submit (not expected): the newer one made the records
        copies.pending[family] = std::move(copy);
    }
    old.reset(); // its references given back outside our lock
}

void NoteRecordingSubmitted() {
    std::array<std::shared_ptr<TableCopy>, Families> old;
    {
        auto& copies = Copies();
        std::scoped_lock lock{copies.mutex};
        ++copies.submits;
        for (u32 f = 0; f < Families; ++f) {
            if (copies.pending[f] != nullptr) {
                copies.pending[f]->recording = copies.submits;
                old[f] = std::move(copies.submitted[f]);
                copies.submitted[f] = std::move(copies.pending[f]);
            }
        }
    }
    // the replaced copies' references are given back here, outside our lock (a reader still holding one gives them back when it ends)
}

u64 PS4_SYSV_ABI StagingReader(u64 device, u64 frame, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    if (VerifyOn("sr")) {
        traced_rd = device;
        traced_frame = frame;
        return 0;
    }
    Sink sink;
    if (Core::AnswerTrace::On()) [[unlikely]] {
        t_read = &Core::AnswerTrace::reads[Core::AnswerTrace::read_count.fetch_add(1) % Core::AnswerTrace::reads.size()];
        t_read->done.store(0), t_read->waited.store(0), t_read->rays_done.store(0), t_read->boxes_done.store(0);
        t_read->collect.store(Core::AnswerTrace::collect_at.load()), t_read->enter.store(Core::AnswerTrace::NowNs());
    }
    const u64 rays0 = sr_rays.load(std::memory_order_relaxed), boxes0 = sr_boxes.load(std::memory_order_relaxed), items0 = sr_items.load(std::memory_order_relaxed);
    ReaderBody(device, frame, sink, mirror);
    if (t_read != nullptr) [[unlikely]] {
        t_read->rays.store(static_cast<u32>(sr_rays.load(std::memory_order_relaxed) - rays0));
        t_read->boxes.store(static_cast<u32>(sr_boxes.load(std::memory_order_relaxed) - boxes0));
        t_read->items.store(static_cast<u32>(sr_items.load(std::memory_order_relaxed) - items0));
        Stamp(&Core::AnswerTrace::Read::done);
        t_read = nullptr;
    }
    sr_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI StagingReaderEnd(GuestHooks::MidContext*) {
    if (traced_frame == 0) {
        return 0;
    }
    Sink sink;
    sink.dry = true;
    StackMirror stack = mirror;
    ReaderBody(traced_rd, traced_frame, sink, stack);
    traced_frame = 0;
    // the engine appended at the end of each list: its last entries per list, in our order
    bool same = true;
    std::string first;
    std::vector<std::pair<u64, u32>> taken; // list -> entries already matched from its end
    const auto tail_index = [&](u64 array) -> u32& {
        for (auto& [a, k] : taken) {
            if (a == array) {
                return k;
            }
        }
        taken.push_back({array, 0});
        return taken.back().second;
    };
    std::vector<std::pair<u64, u32>> per_list;
    for (const auto& a : sink.appended) {
        bool found = false;
        for (auto& [arr, k] : per_list) {
            if (arr == a.array) {
                ++k;
                found = true;
            }
        }
        if (!found) {
            per_list.push_back({a.array, 1});
        }
    }
    for (const auto& a : sink.appended) {
        u32 total = 0;
        for (const auto& [arr, k] : per_list) {
            if (arr == a.array) {
                total = k;
            }
        }
        u32& used = tail_index(a.array);
        const u32 count = R<u32>(a.array + 8);
        const u32 size = static_cast<u32>(a.bytes.size());
        if (count < total) {
            same = false;
            first = "list " + std::to_string(a.array) + " has " + std::to_string(count) + " < " + std::to_string(total);
            break;
        }
        const u64 at = R<u64>(a.array) + static_cast<u64>(count - total + used) * size;
        ++used;
        // the leaked stack bytes are not compared: block 1 + 0x74 .. + 0x7f, block 2 + 0xac .. + 0xbf, block 3 + 0xac .. + 0xaf
        const u32 compared = size == 0x80 ? 0x74 : 0xac;
        if (std::memcmp(a.bytes.data(), reinterpret_cast<const void*>(at), compared) != 0) {
            same = false;
            for (u32 b = 0; b < compared; ++b) {
                if (a.bytes[b] != R<u8>(at + b)) {
                    first = "entry of size " + std::to_string(size) + " differs at byte " + std::to_string(b);
                    break;
                }
            }
            break;
        }
        srv_entries.fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& [address, bytes] : sink.writes) {
        if (!same) {
            break;
        }
        if (std::memcmp(bytes.data(), reinterpret_cast<const void*>(address), bytes.size()) != 0) {
            same = false;
            first = "write of " + std::to_string(bytes.size()) + " bytes differs";
        }
        srv_writes.fetch_add(1, std::memory_order_relaxed);
    }
    srv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? srv_same : srv_differ).fetch_add(1, std::memory_order_relaxed);
    if (!same) {
        std::lock_guard lock{srv_mutex};
        if (srv_first.empty()) {
            srv_first = first;
        }
    }
    return 0;
}


namespace {
std::atomic<u64> fur_calls{0}, fur_pending{0}, fur_packed{0}, furv_runs{0}, furv_same{0}, furv_differ{0};

/// An engine buffer's CPU data: its own storage (+ 0x50) unless it has a GPU copy that is not a plain upload (+ 0x38 -> + 0x20 -> + 0x30).
u64 BufferData(u64 buffer) {
    return (R<u64>(buffer + 0x38) == 0 || R<u32>(buffer + 0x40) - 1u < 2u) ? R<u64>(buffer + 0x50) : R<u64>(R<u64>(R<u64>(buffer + 0x38) + 0x20) + 0x30);
}
u32 Truncate(float v) {
    return static_cast<u32>(_mm_cvttss_si64(_mm_set_ss(v))); // the engine's cvttss2si (64-bit, low half used)
}
/// The fur results packed for the game: each float4 into four bytes (min with the engine's limit, scaled, truncated; below 0 -> 0). The engine packs groups of
/// four in a vector loop (NaN -> 0) when its output does not overlap the input, the rest one by one (NaN -> the limit), and so do we.
void PackFur(u64 src, u64 out, u32 count) {
    u32 first_scalar = 0;
    if (count >= 4 && (count & ~3u) != 0) {
        const u64 src_end = src + 0x10ull * (count - 1) + 0xc;
        if (out + 4 > src_end || src > out + 4ull * count) {
            const u32 vector = count & ~3u;
            for (u32 i = 0; i < vector; ++i) {
                const u32 lane = i & 3;
                const float limit = R<float>(Global(0x02528580) + 4 * lane), scale = R<float>(Global(0x02528590) + 4 * lane);
                u32 packed = 0;
                for (u32 c = 0; c < 4; ++c) {
                    const float v = R<float>(src + 0x10ull * i + 4 * c);
                    const float m = v < limit ? v : limit; // vminps: the limit when either is NaN
                    if (0.0f <= v) {
                        packed |= Truncate(m * scale) << (8 * c);
                    }
                }
                W<u32>(out + 4 + 4ull * i, packed);
            }
            first_scalar = vector;
        }
    }
    const float limit = R<float>(Global(0x024f1d00)), scale = R<float>(Global(0x024f1d04));
    for (u32 i = first_scalar; i < count; ++i) {
        u32 packed = 0;
        for (u32 c = 0; c < 4; ++c) {
            const float v = R<float>(src + 0x10ull * i + 4 * c);
            const float m = v < limit ? v : limit;
            if (!(0.0f > v)) {
                packed |= Truncate(m * scale) << (8 * c);
            }
        }
        W<u32>(out + 4 + 4ull * i, packed);
    }
}

/// Returns the engine function's value: 0 when no read-back was pending, else the element count + 1.
u32 FurReadBody(u64 fur, u64 out, u32 channel, bool dry) {
    const u64 results = R<u64>(fur + (channel != 0 ? 0x470 : 0x480));
    if (results == 0) {
        return 0;
    }
    const u64 shared = R<u64>(fur + 0x38);
    if (shared == 0 || R<u32>(shared + 0x2d0) == 0) {
        return 0;
    }
    const u32 second = channel == 0 ? 1 : 0;
    if (!dry) {
        u64 mapped[2] = {}; // the engine's mapped-subresource record: data pointer, row pitch, depth pitch (16 bytes)
        using Map = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64*);
        if (reinterpret_cast<Map>(Global(0x0247f990))(R<u64>(R<u64>(Global(RenderDevice)) + 0x2d8), R<u64>(shared + 0x2a0 + 8ull * second), 0, 1, 0, 0, mapped) >= 0) {
            const u64 staging = R<u64>(shared + 0x2c0 + 8ull * second);
            const u32 stride = R<u32>(staging + 0x44);
            const u32 size = R<u32>(staging + 0x58);
            std::memcpy(reinterpret_cast<void*>(BufferData(staging)), reinterpret_cast<const void*>(mapped[0]), size - size % stride);
        }
        W<u32>(shared + 0x2d0, 0);
    }
    const u32 count = R<u32>(results + 0x48);
    if (out != 0) {
        if (!dry) {
            W<u32>(out, R<u32>(fur + 0x458));
        }
        PackFur(BufferData(results), out, count);
        fur_packed.fetch_add(count, std::memory_order_relaxed);
    }
    return count + 1;
}

thread_local u64 fur_args[3] = {};
thread_local bool fur_traced = false;
} // namespace

u64 PS4_SYSV_ABI FurReadResults(u64 fur, u64 out, u64 channel, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    if (VerifyOn("fur")) {
        fur_args[0] = fur;
        fur_args[1] = out;
        fur_args[2] = channel;
        fur_traced = true;
        return 0;
    }
    const u32 value = FurReadBody(fur, out, static_cast<u32>(channel), false);
    fur_calls.fetch_add(1, std::memory_order_relaxed);
    if (value != 0) {
        fur_pending.fetch_add(1, std::memory_order_relaxed);
    }
    return (1ull << 63) | value; // the stub returns `value` to the caller
}

u64 PS4_SYSV_ABI FurReadResultsEnd(GuestHooks::MidContext* c) {
    // the engine's common exit (0x01e65132): eax = its return value; its packed output is compared with ours packed again into scratch
    if (!fur_traced) {
        return 0;
    }
    fur_traced = false;
    const u64 out = fur_args[1];
    bool same = true;
    const u64 results = R<u64>(fur_args[0] + (fur_args[2] != 0 ? 0x470 : 0x480));
    if (out != 0 && results != 0 && static_cast<u32>(c->rax) != 0) {
        const u32 count = R<u32>(results + 0x48);
        std::vector<u8> scratch(4ull * count + 4);
        PackFur(BufferData(results), reinterpret_cast<u64>(scratch.data()), count);
        same = std::memcmp(scratch.data() + 4, reinterpret_cast<const void*>(out + 4), 4ull * count) == 0;
    }
    const u32 expected = results == 0 ? 0 : static_cast<u32>(c->rax); // the pending word is cleared by now: the value is checked by count
    if (static_cast<u32>(c->rax) != 0 && results != 0 && expected != R<u32>(results + 0x48) + 1) {
        same = false;
    }
    furv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? furv_same : furv_differ).fetch_add(1, std::memory_order_relaxed);
    return 0;
}

namespace {

// Keep submission and staging visibility on the existing Js/Vulkan path.
// These entry points own the requests and the CPU copies that follow them.
constexpr u64 Handled = 1ull << 63;
constexpr u64 ImmediateContext = 0x2d8;
constexpr u32 MapRead = 1;
constexpr u32 ReadbackSize = 0x80000;

struct MappedRead {
    const u8* data = nullptr;
    u32 row_pitch = 0;
    u32 depth_pitch = 0;
};
static_assert(sizeof(MappedRead) == 16);

struct ReadbackOutput {
    u8* data;
    u32 height;
    u32 pitch;
};

ReadbackOutput ReadOutput(u64 descriptor) {
    return {R<u8*>(descriptor), R<u32>(descriptor + 0xc), R<u32>(descriptor + 0x10)};
}

struct ComputeReadbackStats {
    std::atomic<u64> calls{0};
    std::atomic<u64> fallback{0};
    std::atomic<u64> map_failures{0};
    std::atomic<u64> invalid_output{0};
    std::atomic<u64> outputs{0};
    std::atomic<u64> bytes{0};
    std::atomic<u64> last_caller_ghidra{0};
};
ComputeReadbackStats flipped_stats, triple_stats, pair_stats, dispatch_stats;
std::atomic<u64> flipped_staging_created{0}, flipped_staging_failed{0}, triple_selector_miss{0};

bool UseComputeReplacement(ComputeReadbackStats& stats, u64 caller) {
    stats.calls.fetch_add(1, std::memory_order_relaxed);
    const u64 image = NativeDraw::ImageBase();
    if (image != 0 && caller >= image && caller - image < 0x1700000) {
        stats.last_caller_ghidra.store(caller - image + 0x1000000, std::memory_order_relaxed);
    }
    static const bool legacy = [] {
        const char* value = std::getenv("TLG_LEGACY_ENGINE_COMPUTE_READBACKS");
        return value != nullptr && value[0] == '1';
    }();
    if (LegacyOn() || legacy) {
        stats.fallback.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

u64 CurrentRenderDevice() {
    return R<u64>(Global(RenderDevice));
}

MappedRead MapComputeRead(u64 ctx, u64 resource, ComputeReadbackStats& stats) {
    using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, MappedRead*);
    MappedRead mapped{};
    if (reinterpret_cast<MapFn>(Global(0x0247f990))(ctx, resource, 0, MapRead, 0, 0, &mapped) < 0 ||
        mapped.data == nullptr) {
        stats.map_failures.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    return mapped;
}

void CopySubresource(u64 ctx, u64 dst, u64 src, u32 source_subresource = 0) {
    using CopyFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u32);
    reinterpret_cast<CopyFn>(Global(0x0247eb00))(ctx, dst, 0, src, source_subresource);
}

void RecordOutput(ComputeReadbackStats& stats, u64 size) {
    stats.outputs.fetch_add(1, std::memory_order_relaxed);
    stats.bytes.fetch_add(size, std::memory_order_relaxed);
}

// The three-buffer interface specifies bytes to copy per destination row with
// its pitch. Equal pitches can use a single copy.
void CopyPitchedOutput(const MappedRead& src, const ReadbackOutput& dst, ComputeReadbackStats& stats) {
    if (dst.height == 0 || dst.pitch == 0) {
        return;
    }
    if (dst.data == nullptr) {
        stats.invalid_output.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 bytes = u64{dst.height} * dst.pitch;
    if (src.row_pitch == dst.pitch) {
        std::memcpy(dst.data, src.data, bytes);
    } else {
        for (u32 row = 0; row < dst.height; ++row) {
            std::memcpy(dst.data + u64{row} * dst.pitch, src.data + u64{row} * src.row_pitch, dst.pitch);
        }
    }
    RecordOutput(stats, bytes);
}

void CopyLinearOutput(const MappedRead& mapped, void* dst, u64 bytes, ComputeReadbackStats& stats) {
    if (bytes == 0) {
        return;
    }
    if (dst == nullptr) {
        stats.invalid_output.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::memcpy(dst, mapped.data, bytes);
    RecordOutput(stats, bytes);
}

u64 GetFlipStaging(u64 owner, u32 width, u32 height) {
    const u64 slot = owner + 0x600;
    const u64 old = R<u64>(slot);
    if (old != 0) {
        if (R<u32>(old + 0x180) == width && R<u32>(old + 0x184) == height) {
            return old;
        }
        // Js textures carry a 64-bit reference count and destroy via slot 0x10.
        std::atomic_ref<u64> refs(*reinterpret_cast<u64*>(old + 8));
        if (refs.fetch_sub(1) == 1) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(old, 0x10))(old);
        }
        W<u64>(slot, 0);
    }
    // Texture2D: one mip, one slice, RGBA16 float, one sample, staging, CPU read/write.
    const std::array<u32, 11> desc{width, height, 1, 1, 10, 1, 0, 3, 0, 0x30000, 0};
    using CreateFn = s32(PS4_SYSV_ABI*)(u64, const u32*, u64, u64);
    const u64 js_device = R<u64>(CurrentRenderDevice() + 0x2c8);
    if (reinterpret_cast<CreateFn>(Global(0x02477370))(js_device, desc.data(), 0, slot) < 0) {
        flipped_staging_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 staging = R<u64>(slot);
    (staging != 0 ? flipped_staging_created : flipped_staging_failed).fetch_add(1, std::memory_order_relaxed);
    return staging;
}

u64 PS4_SYSV_ABI ReadbackImageFlipped(u64 owner, u64 request, u64 subresource, u64 output, u64, u64, u64 caller, u64) {
    TLG_C_PATH("a11_readback_image_flipped", "ComputeInterface readback from {:#x}", caller);
    if (!UseComputeReplacement(flipped_stats, caller)) {
        return 0;
    }
    const u64 selector = R<u64>(request + 0x60);
    if (R<u64>(selector + 0x38) == 0) {
        return Handled | 1;
    }
    using FindTarget = u64(PS4_SYSV_ABI*)(u64, u64);
    const u64 target = reinterpret_cast<FindTarget>(Global(0x01c58e50))(CurrentRenderDevice(), selector);
    if (target == 0) {
        return Handled | 1;
    }
    const u64 extent = R<u64>(target + 8);
    const u32 width = R<u32>(extent + 0x84);
    const u32 height = R<u32>(extent + 0x88);
    const u64 staging = GetFlipStaging(owner, width, height);
    if (staging == 0) {
        return Handled | 1;
    }
    const u64 ctx = R<u64>(CurrentRenderDevice() + ImmediateContext);
    const u64 src = R<u64>(R<u64>(R<u64>(target + 0x18) + 0x20) + 0x40);
    const u32 mip = (R<u32>(request + 0xa0) & 2) != 0 ? static_cast<u32>(subresource) : 0;
    CopySubresource(ctx, staging, src, mip);
    const auto mapped = MapComputeRead(ctx, staging, flipped_stats);
    if (mapped.data == nullptr || width == 0 || height == 0) {
        return Handled | 1;
    }
    const auto dst = ReadOutput(output);
    const u32 output_width = R<u32>(output + 8);
    if (dst.data == nullptr || output_width == 0) {
        flipped_stats.invalid_output.fetch_add(1, std::memory_order_relaxed);
        return Handled | 1;
    }
    const u64 row_bytes = u64{width} * (dst.pitch / output_width);
    if (row_bytes > dst.pitch || row_bytes > mapped.row_pitch) {
        flipped_stats.invalid_output.fetch_add(1, std::memory_order_relaxed);
        return Handled | 1;
    }
    if (row_bytes != 0) {
        for (u32 row = 0; row < height; ++row) {
            std::memcpy(dst.data + u64{height - 1 - row} * dst.pitch,
                        mapped.data + u64{row} * mapped.row_pitch, row_bytes);
        }
        RecordOutput(flipped_stats, row_bytes * height);
    }
    return Handled | 1;
}

u64 PS4_SYSV_ABI MapReadThreeBuffers(u64, u64 request, u64 first, u64 second, u64 third, u64, u64 caller, u64) {
    TLG_C_PATH("a11_map_read_three_buffers", "ComputeInterface readback from {:#x}", caller);
    if (!UseComputeReplacement(triple_stats, caller)) {
        return 0;
    }
    if (R<u64>(R<u64>(request + 0x60) + 0x38) != 0x1b0) {
        triple_selector_miss.fetch_add(1, std::memory_order_relaxed);
        return Handled;
    }
    const u64 device = CurrentRenderDevice();
    const u64 ctx = R<u64>(device + ImmediateContext);
    constexpr std::array<u64, 3> slots{0x3df8, 0x3e08, 0x3e00};
    const std::array<u64, 3> outputs{first, second, third};
    for (size_t i = 0; i < slots.size(); ++i) {
        const auto mapped = MapComputeRead(ctx, R<u64>(device + slots[i]), triple_stats);
        if (mapped.data != nullptr) {
            CopyPitchedOutput(mapped, ReadOutput(outputs[i]), triple_stats);
        }
    }
    return Handled | 1;
}

u64 PS4_SYSV_ABI CopyMapTwoResources(u64, u64 first, u64 second, u64, u64, u64, u64 caller, u64) {
    TLG_C_PATH("a11_copy_map_two_resources", "ComputeInterface readback from {:#x}", caller);
    if (!UseComputeReplacement(pair_stats, caller)) {
        return 0;
    }
    const u64 ctx = R<u64>(CurrentRenderDevice() + ImmediateContext);
    constexpr std::array<u64, 2> sources{0x8838, 0x8840};
    const std::array<u64, 2> outputs{first, second};
    for (size_t i = 0; i < sources.size(); ++i) {
        const u64 device = CurrentRenderDevice();
        CopySubresource(ctx, R<u64>(device + 0x8830), R<u64>(device + sources[i]));
        const auto mapped = MapComputeRead(ctx, R<u64>(CurrentRenderDevice() + 0x8830), pair_stats);
        if (mapped.data != nullptr) {
            const u64 output = outputs[i];
            const u32 bytes = R<u32>(output + 0xc) * mapped.row_pitch;
            CopyLinearOutput(mapped, R<void*>(output), bytes, pair_stats);
        }
    }
    return Handled | 1;
}

u64 PS4_SYSV_ABI DispatchAndReadback512K(u64 owner, u64 value, u64 output, u64, u64, u64, u64 caller, u64) {
    TLG_C_PATH("a11_dispatch_readback_512k", "ComputeInterface readback from {:#x}", caller);
    if (!UseComputeReplacement(dispatch_stats, caller)) {
        return 0;
    }
    const u64 device = CurrentRenderDevice();
    const u64 ctx = R<u64>(device + ImmediateContext);
    const auto dispatch = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(0x02479810));
    constexpr u64 CsUav = 0x2098, CsShader = 0x4670, CsConstant = 0x500, CsSrv = 0x1980;
    W<u64>(ctx + CsUav, R<u64>(owner + 0x618));
    W<u64>(ctx + CsShader, R<u64>(device + 0x17c8));
    dispatch(ctx, 512, 1, 1);
    W<u64>(ctx + CsUav, 0);

    const u64 constants = owner + 0x620;
    W(constants, std::array<u32, 4>{static_cast<u32>(value), 0, 0, 0});
    using UpdateFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32);
    reinterpret_cast<UpdateFn>(Virtual(ctx, 0xd0))(ctx, R<u64>(owner + 0x630), 0, 0, constants, 0, 0);
    W<u64>(ctx + CsConstant, R<u64>(owner + 0x630));
    W<u64>(ctx + CsUav, R<u64>(owner + 0x618));
    const u64 updated_device = CurrentRenderDevice();
    W(ctx + CsSrv, R<std::array<u64, 2>>(updated_device + 0x8848));
    W<u64>(ctx + CsShader, R<u64>(updated_device + 0x17b8));
    const u32 width = R<u32>(updated_device + 0x8878);
    const u32 height = R<u32>(updated_device + 0x887c);
    dispatch(ctx, (width + 15) >> 4, (height + 15) >> 4, 1);
    W<u64>(ctx + CsUav, 0);
    W<u64>(ctx + CsConstant, 0);
    W(ctx + CsSrv, std::array<u64, 2>{});

    using CopyWhole = void(PS4_SYSV_ABI*)(u64, u64, u64);
    reinterpret_cast<CopyWhole>(Global(0x0247e860))(ctx, R<u64>(owner + 0x610), R<u64>(owner + 0x608));
    const auto mapped = MapComputeRead(ctx, R<u64>(owner + 0x610), dispatch_stats);
    if (mapped.data != nullptr) {
        CopyLinearOutput(mapped, reinterpret_cast<void*>(output), ReadbackSize, dispatch_stats);
    }
    return Handled | 1;
}

nlohmann::json ComputeReport(const ComputeReadbackStats& stats) {
    return {{"calls", stats.calls.load()}, {"fallback", stats.fallback.load()},
            {"map_failures", stats.map_failures.load()}, {"invalid_output", stats.invalid_output.load()},
            {"outputs", stats.outputs.load()}, {"bytes", stats.bytes.load()},
            {"last_caller_ghidra", stats.last_caller_ghidra.load()}};
}

} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "readback_compute_flipped") {
        return reinterpret_cast<u64>(&ReadbackImageFlipped);
    }
    if (n == "readback_compute_three") {
        return reinterpret_cast<u64>(&MapReadThreeBuffers);
    }
    if (n == "readback_compute_pair") {
        return reinterpret_cast<u64>(&CopyMapTwoResources);
    }
    if (n == "readback_compute_dispatch") {
        return reinterpret_cast<u64>(&DispatchAndReadback512K);
    }
    if (n == "readback_reader") {
        return reinterpret_cast<u64>(&StagingReader);
    }
    if (n == "readback_fur") {
        return reinterpret_cast<u64>(&FurReadResults);
    }
    if (n == "readback_fur_end") {
        return reinterpret_cast<u64>(&FurReadResultsEnd);
    }
    if (n == "readback_reader_end") {
        return reinterpret_cast<u64>(&StagingReaderEnd);
    }
    return 0;
}

static nlohmann::json ReaderTablesReport() {
    nlohmann::json j = {{"legacy", LegacyTableOn()}};
    for (u32 f = 0; f < Families; ++f) {
        const auto& s = rt_stats[f];
        j[FamilyNames[f]] = {{"copies", s.copies.load()},       {"reads", s.reads.load()},         {"records", s.records.load()},
                             {"no_copy", s.no_copy.load()},     {"older", s.older.load()},         {"differ", s.differ.load()},
                             {"past_live", s.past_live.load()}, {"other_live", s.other_live.load()}, {"past_copy", s.past_copy.load()},
                             {"during_recording", s.during_recording.load()}};
    }
    return j;
}

nlohmann::json Report() {
    std::lock_guard lock{srv_mutex};
    return {{"enabled", !LegacyOn()},
            {"compute", {{"flipped", ComputeReport(flipped_stats)}, {"three", ComputeReport(triple_stats)},
                         {"pair", ComputeReport(pair_stats)}, {"dispatch_512k", ComputeReport(dispatch_stats)},
                         {"staging_created", flipped_staging_created.load()}, {"staging_failed", flipped_staging_failed.load()},
                         {"selector_miss", triple_selector_miss.load()}}},
            {"reader", {{"calls", sr_calls.load()}, {"rays", sr_rays.load()}, {"rays_kept", sr_rays_kept.load()}, {"boxes", sr_boxes.load()},
                        {"boxes_kept", sr_boxes_kept.load()}, {"box_runs", sr_box_runs.load()}, {"bulk_passes", sr_bulk.load()}, {"bulk_groups", sr_bulk_groups.load()}, {"bulk_refused", sr_bulk_refused.load()}, {"index", sr_index.load()}, {"hits", sr_hits.load()}, {"items", sr_items.load()}}},
            {"reader_tables", ReaderTablesReport()},
            {"fur", {{"calls", fur_calls.load()}, {"pending", fur_pending.load()}, {"packed", fur_packed.load()}}},
            {"fur_verify", {{"runs", furv_runs.load()}, {"same", furv_same.load()}, {"differ", furv_differ.load()}}},
            {"reader_verify", {{"runs", srv_runs.load()}, {"same", srv_same.load()}, {"differ", srv_differ.load()}, {"entries", srv_entries.load()},
                               {"writes", srv_writes.load()}, {"first", srv_first}}}};
}

} // namespace Core::NativeReadbacks
