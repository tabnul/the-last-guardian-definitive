// SPDX-License-Identifier: GPL-2.0-or-later
// See native_readbacks.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include "arico/binding/counted_object.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/mesh_tests.h"
#include "arico/binding/query_mesh.h"
#include "arico/binding/readbacks.h"
#include "arico/binding/render_device.h"
#include "arico/binding/render_texture.h"
#include "arico/diag/switch_reader.h"
#include "platform/native_intrin.h"
#include "arico/diag/native_answer_trace.h"
#include <xmmintrin.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include "arico/diag/native_c_path.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/shader_vector.h"
#include "arico/diag/native_log.h"
#include "arico/device/native_readbacks.h"
#include "arico/diag/native_test_delay.h"

namespace Core::NativeReadbacks {
using namespace Core::Binding;
namespace {

using NativeGuest::Global;
using NativeGuest::GuestTcb;
using NativeGuest::R;
using NativeGuest::Vcall;
using NativeGuest::W;
bool VerifyOn(const char* what) {
    static const std::string modes = std::string(Core::Diag::Text("TLG_VKB_RB_VERIFY", ""));
    return modes.find(what) != std::string::npos;
}

void Unlock(u64 address) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(address)).compare_exchange_strong(held, 0);
}
void Call1(u64 address, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(address))(a);
}
u64 Map(u64 buffer) {
    u64 out[2] = {}; // the engine's mapped record: data pointer, size and a zero word (16 bytes)
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64*)>(Global(At::AsyncMap))(buffer, out);
    return out[0];
}
/// A 32-bit counted engine object: the engine's take-and-drop of one reference around a use (a destroyed object, 0xdeadc0de, is left as it is).
void TouchRef32(u64 object) {
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    refs.fetch_add(1);
    if (R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (Core::NativeGuest::ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        Call1(At::DeferredDelete, object); // the engine's deferred delete
    }
}
/// The spin lock of the game's array `field`: taken here when it is free, else by the game's own function (which sleeps between tries).
void LockField(u64 function, u64 field) {
    u32 free = 0;
    if (!std::atomic_ref<u32>(*reinterpret_cast<u32*>(field + offsetof(GameArray, lock))).compare_exchange_strong(free, 1)) {
        Call1(function, field);
    }
}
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
        const u32 index = R<u32>(array + offsetof(GameArray, count)), wanted = index + 1;
        W<u32>(array + offsetof(GameArray, count), wanted);
        if (wanted > R<u32>(array + offsetof(GameArray, capacity))) {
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
        W<u32>(array + offsetof(GameArray, capacity), capacity);
        const u64 items = R<u64>(array);
        const u64 bytes_total = static_cast<u64>(capacity) * size;
        if (items == 0) {
            const u64 allocator = NativeGuest::AllocatorAt(R<u32>(array + offsetof(GameArray, allocator)));
            W<u64>(array, reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, static_cast<u32>(bytes_total), 0x10, 1));
        } else {
            const u64 allocator = NativeGuest::AllocatorOf(items);
            W<u64>(array, reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, items, static_cast<u32>(bytes_total),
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
        const float d = R<float>(records + static_cast<u64>(i) * stride + offsetof(RayHit, distance));
        for (u32 j = i + 1; j < count; ++j) {
            if (R<u32>(records + static_cast<u64>(j) * stride + key) == k) {
                keep[d > R<float>(records + static_cast<u64>(j) * stride + offsetof(RayHit, distance)) ? i : j] = 0;
            }
        }
    }
}

/// A 32-bit counted engine object (+ 8, 0xdeadc0de: not counted / destroyed): one reference taken, or given back as the engine does (the deferred delete off the
/// main thread), the same rules as BeginRecording's mesh set.
void AddRef32(u64 object) {
    if (object != 0 && R<u32>(object + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references))).fetch_add(1);
    }
}
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (Core::NativeGuest::ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        Call1(At::DeferredDelete, object); // the engine's deferred delete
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

/// The groups of one family's records at one read: from the copy of the recording that made them (the live table when there is no copy).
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
            if (s.no_copy.fetch_add(1, std::memory_order_relaxed) == 0) {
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
        const u32 live = R<u32>(table_ + offsetof(GameArray, count));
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
            return R<u64>(R<u64>(table_) + 8ull * index); // no copy (start): the engine's resolve, unchecked
        }
        if (table_locked_) {
            const u32 live = R<u32>(table_ + offsetof(GameArray, count));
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
/// The box hits of one pass at once. The game takes a group's three locks, touches the hit's object, appends and unlocks, once a hit. Here: every group's locks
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
        const u64 group = group_at(R<u32>(records + sizeof(BoxHit) * i + offsetof(BoxHit, test_index)) >> 16);
        if (group == 0) {
            continue; // past the recording's table (counted, logged)
        }
        if (count == 0 || groups[last].group != group) {
            for (last = 0; last < count && groups[last].group != group; ++last) {
            }
            if (last == count) {
                if (count == groups.size() || R<u64>(group + offsetof(BoxTestGroup, filter)) != 0) {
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
        const u64 group = groups[g].group, array = group + offsetof(BoxTestGroup, results);
        LockField(At::BoxEntryFirstCallback, group + offsetof(BoxTestGroup, boxes));
        LockField(At::SharedEntryCallback, group + offsetof(BoxTestGroup, meshes));
        LockField(At::BoxEntryLastCallback, array);
        kept += groups[g].hits;
        if (!sink.dry) {
            groups[g].next = R<u32>(array + offsetof(GameArray, count));
            const u32 wanted = groups[g].next + groups[g].hits;
            u32 capacity = R<u32>(array + offsetof(GameArray, capacity));
            const bool grows = wanted > capacity;
            while (wanted > capacity) { // (the appends that would not have fitted, one after another)
                capacity = Sink::Capacity(std::max(capacity, groups[g].next) + 1, 0x5555);
            }
            if (grows) {
                Sink::Grow(array, capacity, sizeof(BoxTestResult));
            }
        }
    }
    std::array<u64, 256> touched{};
    for (u32 i = 0; i < n; ++i) {
        if (of[i] == 0xff) {
            continue;
        }
        Group& g = groups[of[i]];
        const u64 record = records + sizeof(BoxHit) * i;
        const u32 key = R<u32>(record + offsetof(BoxHit, test_index)), word = R<u32>(record + offsetof(BoxHit, mesh_word));
        if (const u32 at = word >> 16; at < R<u32>(g.group + offsetof(BoxTestGroup, meshes.count))) {
            const u64 object = R<u64>(R<u64>(g.group + offsetof(BoxTestGroup, meshes)) + 8ull * at);
            u64& seen = touched[(object >> 4) & 0xff];
            if (seen != object) {
                TouchRef32(object);
                seen = object;
            }
        }
        u8 entry[sizeof(BoxTestResult)];
        std::memcpy(entry, reinterpret_cast<const void*>(record), offsetof(BoxTestResult, name));
        std::memcpy(entry + offsetof(BoxTestResult, name), reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_2)), sizeof(BoxTestResult::name)); // the name template "knN knN knN"
        const u32 ids[3] = {word >> 16, key & 0xffff, word & 0xffff};
        std::memcpy(entry + offsetof(BoxTestResult, ids), ids, sizeof(ids));
        std::memcpy(entry + offsetof(BoxTestResult, leftover), keep, sizeof(BoxTestResult::leftover));
        std::memset(entry + offsetof(BoxTestResult, cleared), 0, 8);
        if (sink.dry) {
            sink.Append(g.group + offsetof(BoxTestGroup, results), entry, sizeof(BoxTestResult), 0x5555);
        } else {
            std::memcpy(reinterpret_cast<void*>(R<u64>(g.group + offsetof(BoxTestGroup, results)) + sizeof(BoxTestResult) * g.next++), entry, sizeof(BoxTestResult));
        }
    }
    for (u32 g = 0; g < count; ++g) {
        const u64 group = groups[g].group;
        if (!sink.dry) {
            W<u32>(group + offsetof(BoxTestGroup, results.count), groups[g].next);
        }
        Unlock(group + offsetof(BoxTestGroup, boxes.lock));
        Unlock(group + offsetof(BoxTestGroup, meshes.lock));
        Unlock(group + offsetof(BoxTestGroup, results.lock));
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
    if (!sink.dry && R<u64>(rd + offsetof(Binding::RenderDevice, frame_label)) != 0) {
        Call1(At::WaitForAsyncLabel, R<u64>(rd + offsetof(Binding::RenderDevice, frame_label))); // the CPU waits the async queue's label
        W<u64>(R<u64>(rd + offsetof(Binding::RenderDevice, frame_label)), 0x11);
        Call1(At::StartAsyncBatch, R<u64>(R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, graphics_device)) + offsetof(GraphicsDevice, async_context))); // a new async batch
    }
    Stamp(&Core::AnswerTrace::Read::waited);
    const ReaderCopies copies = TakeCopies(); // issue 295: after the label wait, once for the three families
    u64 result = R<u64>(frame + offsetof(FrameData, test_results));
    // block 1: the ray hits (0x70-byte records, at most 0x400) into each group's list (+ 0x58, 0x80-byte entries)
    if (R<u32>(rd + offsetof(Binding::RenderDevice, ray_tests.dispatched)) != 0) {
        const u64 counter = Map(R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.hit_count_readback)));
        const u64 records = Map(R<u64>(rd + offsetof(Binding::RenderDevice, ray_tests.hit_readback)));
        u32 n = 0;
        const u32 count = R<u32>(counter);
        if (count != 0) {
            n = count < 0x400 ? count : 0x400;
            const Resolver group_at(copies, 0, frame + offsetof(FrameData, ray_test_groups), false);
            for (u32 i = 0; i < n; ++i) {
                const u64 record = records + sizeof(RayHit) * i;
                const u64 group = group_at(R<u16>(record + offsetof(RayHit, group_index)));
                if (group == 0) {
                    stack.keep[i] = 0; // past the recording's table (counted, logged)
                    continue;
                }
                Call1(At::RayEntryFirstCallback, group + offsetof(RayTestGroup, rays));
                Call1(At::SharedEntryCallback, group + offsetof(RayTestGroup, meshes));
                Call1(At::RayEntryLastCallback, group + offsetof(RayTestGroup, results));
                const u64 filter = R<u64>(group + offsetof(RayTestGroup, filter));
                if (filter == 0) {
                    stack.keep[i] = 1;
                } else {
                    const u32 word = R<u32>(record + offsetof(RayHit, mesh_word));
                    const u64 object = GroupObject(group + offsetof(RayTestGroup, meshes), group + offsetof(RayTestGroup, meshes.count), word >> 16);
                    stack.keep[i] = object != 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u32)>(filter)(object, word & 0xffff) != 0 ? 1 : 0;
                }
                Unlock(group + offsetof(RayTestGroup, rays.lock));
                Unlock(group + offsetof(RayTestGroup, meshes.lock));
                Unlock(group + offsetof(RayTestGroup, results.lock));
            }
            Dedup(records, n, sizeof(RayHit), offsetof(RayHit, test_index), stack.keep);
            for (u32 i = 0; i < n; ++i) {
                if (stack.keep[i] == 0) {
                    continue;
                }
                const u64 record = records + sizeof(RayHit) * i;
                const u32 key = R<u32>(record + offsetof(RayHit, test_index)), word = R<u32>(record + offsetof(RayHit, mesh_word));
                const u64 group = group_at(key >> 16);
                if (group == 0) {
                    continue; // past the recording's table (counted, logged)
                }
                Call1(At::RayEntryFirstCallback, group + offsetof(RayTestGroup, rays));
                Call1(At::SharedEntryCallback, group + offsetof(RayTestGroup, meshes));
                Call1(At::RayEntryLastCallback, group + offsetof(RayTestGroup, results));
                if (GroupObject(group + offsetof(RayTestGroup, meshes), group + offsetof(RayTestGroup, meshes.count), word >> 16) != 0) {
                    u8 entry[sizeof(RayTestResult)];
                    std::memcpy(entry, reinterpret_cast<const void*>(record), offsetof(RayTestResult, ids));
                    const u32 ids[3] = {word >> 16, key & 0xffff, word & 0xffff};
                    std::memcpy(entry + offsetof(RayTestResult, ids), ids, sizeof(ids));
                    std::memcpy(entry + offsetof(RayTestResult, leftover), &stack.slot40, 8);
                    std::memcpy(entry + offsetof(RayTestResult, leftover[8]), &stack.slot38, 4);
                    sink.Append(group + offsetof(RayTestGroup, results), entry, sizeof(RayTestResult), 0x8000);
                    sr_rays_kept.fetch_add(1, std::memory_order_relaxed);
                }
                Unlock(group + offsetof(RayTestGroup, rays.lock));
                Unlock(group + offsetof(RayTestGroup, meshes.lock));
                Unlock(group + offsetof(RayTestGroup, results.lock));
            }
            if (!sink.dry) {
                Unlock(frame + offsetof(FrameData, ray_test_groups.lock)); // taken by BeginRecording, not here (a dry run after the engine's must not release it again)
            }
            sr_rays.fetch_add(n, std::memory_order_relaxed);
        }
        if (result != 0) {
            sink.Put<u32>(result + offsetof(TestResults, ray_hit_count), n);
            sink.Put<u32>(result + offsetof(TestResults, ray_hit_limit), 0x100);
            sink.Put<s32>(result + offsetof(TestResults, ray_hit_share), static_cast<s32>(static_cast<s64>(static_cast<float>(n) * R<float>(Global(At::Number0_390625)))));
        }
        result = R<u64>(frame + offsetof(FrameData, test_results));
    }
    Stamp(&Core::AnswerTrace::Read::rays_done);
    // block 2: the box hits (0x90-byte records, at most 0x2000) into each group's list (+ 0x48, 0xc0-byte entries)
    if (R<u32>(frame + offsetof(FrameData, box_test_groups.count)) != 0) {
        const u64 table = frame + offsetof(FrameData, box_test_groups);
        Call1(At::FreeBoxTestGroup, table);
        bool active = false;
        for (u32 g = 0; g < R<u32>(frame + offsetof(FrameData, box_test_groups.count)); ++g) {
            const u64 group = R<u64>(R<u64>(table) + 8ull * static_cast<s32>(g));
            if (R<u32>(group + offsetof(BoxTestGroup, boxes.count)) != 0 && R<u32>(group + offsetof(BoxTestGroup, meshes.count)) != 0) {
                active = true;
            }
        }
        Unlock(frame + offsetof(FrameData, box_test_groups.lock));
        if (active) {
            const u64 counter = Map(R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.hit_count_readback)));
            const u64 records = Map(R<u64>(rd + offsetof(Binding::RenderDevice, box_tests.hit_readback)));
            u32 n = 0;
            const u32 count = R<u32>(counter);
            if (count != 0) {
                n = count < 0x2000 ? count : 0x2000;
                Call1(At::FreeBoxTestGroup, table);
                const Resolver group_at(copies, 1, table, true);
                const bool bulk = BoxBulk(sink, group_at, records, n, stack.keep);
                for (u32 i = 0; !bulk && i < n; ++i) { // (hit by hit, as the game: a group with a filter of its own)
                    const u64 record = records + sizeof(BoxHit) * i;
                    const u32 key = R<u32>(record + offsetof(BoxHit, test_index)), word = R<u32>(record + offsetof(BoxHit, mesh_word));
                    const u64 group = group_at(key >> 16);
                    if (group == 0) {
                        continue; // past the recording's table (counted, logged)
                    }
                    Call1(At::BoxEntryFirstCallback, group + offsetof(BoxTestGroup, boxes));
                    Call1(At::SharedEntryCallback, group + offsetof(BoxTestGroup, meshes));
                    Call1(At::BoxEntryLastCallback, group + offsetof(BoxTestGroup, results));
                    const u64 object = GroupObject(group + offsetof(BoxTestGroup, meshes), group + offsetof(BoxTestGroup, meshes.count), word >> 16);
                    const u64 filter = R<u64>(group + offsetof(BoxTestGroup, filter));
                    const bool kept = filter == 0 || (object != 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u32)>(filter)(object, word & 0xffff) != 0);
                    if (kept) {
                        u8 entry[sizeof(BoxTestResult)];
                        std::memcpy(entry, reinterpret_cast<const void*>(record), offsetof(BoxTestResult, name));
                        std::memcpy(entry + offsetof(BoxTestResult, name), reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_2)), sizeof(BoxTestResult::name)); // the name template "knN knN knN"
                        const u32 ids[3] = {word >> 16, key & 0xffff, word & 0xffff};
                        std::memcpy(entry + offsetof(BoxTestResult, ids), ids, sizeof(ids));
                        std::memcpy(entry + offsetof(BoxTestResult, leftover), stack.keep, sizeof(BoxTestResult::leftover));
                        std::memset(entry + offsetof(BoxTestResult, cleared), 0, 8);
                        sink.Append(group + offsetof(BoxTestGroup, results), entry, sizeof(BoxTestResult), 0x5555);
                        sr_boxes_kept.fetch_add(1, std::memory_order_relaxed);
                    }
                    Unlock(group + offsetof(BoxTestGroup, boxes.lock));
                    Unlock(group + offsetof(BoxTestGroup, meshes.lock));
                    Unlock(group + offsetof(BoxTestGroup, results.lock));
                }
                Unlock(frame + offsetof(FrameData, box_test_groups.lock));
                sr_boxes.fetch_add(n, std::memory_order_relaxed);
            }
            if (result != 0) {
                sink.Put<u32>(result + offsetof(TestResults, box_hit_count), n);
                sink.Put<u32>(result + offsetof(TestResults, box_hit_limit), 0x2000);
                sink.Put<s32>(result + offsetof(TestResults, box_hit_share), static_cast<s32>(static_cast<s64>(static_cast<float>(n) * R<float>(Global(At::Number0_012207)))));
            }
        }
    }
    Stamp(&Core::AnswerTrace::Read::boxes_done);
    // block 3: the item group (FrameData + 0x31e48): the index list's records into the groups' items, the nearest hits, the item hits
    if (R<u32>(frame + offsetof(FrameData, item_test_groups.count)) != 0) {
        result = R<u64>(frame + offsetof(FrameData, test_results));
        const u64 table = frame + offsetof(FrameData, item_test_groups);
        const u64 items_a = Map(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.first_pass_readback)));
        const u64 hits_count = Map(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[0].count_readback)));
        const u64 hits = Map(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[0].readback)));
        const u64 items_count = Map(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[1].count_readback)));
        stack.slot40 = items_count;
        const u64 items_c = Map(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[1].readback)));
        const u64 index_count = Map(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[2].count_readback)));
        const u64 index_list = Map(R<u64>(rd + offsetof(Binding::RenderDevice, item_tests.outputs[2].readback)));
        std::optional<Resolver> group_at; // made under the table's lock, at its first take below
        const auto item_group = [&](u32 key) { return (*group_at)(key >> 16); };
        const auto snapshot = [](u64 group) {
            Call1(At::FreeItemTestItems, group + offsetof(ItemTestGroup, items));
            Call1(At::SharedEntryCallback, group + offsetof(ItemTestGroup, meshes));
            Call1(At::FreeItemTestResults, group + offsetof(ItemTestGroup, results));
        };
        const auto release = [](u64 group) {
            Unlock(group + offsetof(ItemTestGroup, items.lock));
            Unlock(group + offsetof(ItemTestGroup, meshes.lock));
            Unlock(group + offsetof(ItemTestGroup, results.lock));
        };
        // (a) the listed A records (10 words): an item's three corners (w = 1)
        {
            const u32 n = R<u32>(index_count);
            std::memset(stack.keep, 0, 4);
            std::vector<u32> indices(n);
            for (u32 i = 0; i < n; ++i) {
                indices[i] = R<u32>(index_list + 4ull * i);
            }
            Call1(At::FreeItemTestGroup, table);
            group_at.emplace(copies, 2, table, true);
            for (u32 i = 0; i < n; ++i) {
                const u64 record = items_a + sizeof(MovedItem) * indices[i];
                const u32 key = R<u32>(record + offsetof(MovedItem, test_index));
                const u64 group = item_group(key);
                if (group == 0) {
                    continue; // past the recording's table (counted, logged)
                }
                snapshot(group);
                const u32 item = key & 0xffff;
                if (item < R<u32>(group + offsetof(ItemTestGroup, items.count))) {
                    const u64 at = R<u64>(group + offsetof(ItemTestGroup, items.data)) + sizeof(TestItem) * item;
                    float corners[12];
                    for (u32 c = 0; c < 3; ++c) {
                        std::memcpy(&corners[4 * c], reinterpret_cast<const void*>(record + sizeof(float) * 3 * c), sizeof(float) * 3);
                        corners[4 * c + 3] = 1.0f;
                    }
                    sink.Write(at, corners, sizeof(corners));
                }
                release(group);
            }
            Unlock(frame + offsetof(FrameData, item_test_groups.lock));
            sr_index.fetch_add(n, std::memory_order_relaxed);
        }
        // (b) the nearest hit per item (0x30-byte records, at most 0x400): hit flag, ids, hit point on the item's segment, the record
        u32 nb = 0;
        {
            const u32 count = R<u32>(hits_count);
            if (count != 0) {
                nb = count < 0x400 ? count : 0x400;
                std::memset(stack.keep, 1, nb);
                Dedup(hits, nb, sizeof(NearestHit), offsetof(NearestHit, test_index), stack.keep);
                Call1(At::FreeItemTestGroup, table);
                for (u32 i = 0; i < nb; ++i) {
                    if (stack.keep[i] == 0) {
                        continue;
                    }
                    const u64 record = hits + sizeof(NearestHit) * i;
                    const u32 key = R<u32>(record + offsetof(NearestHit, test_index)), word = R<u32>(record + offsetof(NearestHit, mesh_word));
                    const u64 group = item_group(key);
                    if (group == 0) {
                        continue; // past the recording's table (counted, logged)
                    }
                    snapshot(group);
                    const u32 item = key & 0xffff;
                    if (item < R<u32>(group + offsetof(ItemTestGroup, items.count))) {
                        const u64 at = R<u64>(group + offsetof(ItemTestGroup, items.data)) + sizeof(TestItem) * item;
                        sink.Put<u32>(at + offsetof(TestItem, has_hit), 1);
                        sink.Put<u32>(at + offsetof(TestItem, hit_mesh_index), word >> 16);
                        sink.Put<u32>(at + offsetof(TestItem, hit_mesh_part), word & 0xffff);
                        sink.Put<u32>(at + offsetof(TestItem, hit_words), R<u32>(record + offsetof(NearestHit, words[0])));
                        sink.Put<u32>(at + offsetof(TestItem, hit_words[1]), R<u32>(record + offsetof(NearestHit, words[1])));
                        const float t = R<float>(record + offsetof(NearestHit, distance));
                        const auto f = [at](u32 o) { return R<float>(at + o); };
                        const float point[3] = {(f(offsetof(TestItem, segment_start[0])) + f(offsetof(TestItem, corners[0]))) + (f(offsetof(TestItem, segment_end[0])) - f(offsetof(TestItem, segment_start[0]))) * t, (f(offsetof(TestItem, segment_start[1])) + f(offsetof(TestItem, corners[1]))) + (f(offsetof(TestItem, segment_end[1])) - f(offsetof(TestItem, segment_start[1]))) * t,
                                                (f(offsetof(TestItem, segment_start[2])) + f(offsetof(TestItem, corners[2]))) + (f(offsetof(TestItem, segment_end[2])) - f(offsetof(TestItem, segment_start[2]))) * t};
                        sink.Write(at + offsetof(TestItem, hit_point), point, sizeof(point));
                        sink.Put<u32>(at + offsetof(TestItem, hit_point[3]), R<u32>(at + offsetof(TestItem, corners[3])));
                        sink.Write(at + offsetof(TestItem, hit_record), reinterpret_cast<const void*>(record), sizeof(TestItem::hit_record));
                        sr_hits.fetch_add(1, std::memory_order_relaxed);
                    }
                    release(group);
                }
                Unlock(frame + offsetof(FrameData, item_test_groups.lock));
            }
            if (result != 0) {
                sink.Put<u32>(result + offsetof(TestResults, second_pass_hit_count), nb);
                sink.Put<u32>(result + offsetof(TestResults, second_pass_hit_limit), 0x100);
                sink.Put<s32>(result + offsetof(TestResults, second_pass_hit_share), static_cast<s32>(static_cast<s64>(static_cast<float>(nb) * R<float>(Global(At::Number0_390625)))));
            }
        }
        // (c) the item hits (0x90-byte records, at most 0x1000) into each group's list (+ 0x48, 0xb0-byte entries)
        {
            const u32 count = R<u32>(items_count);
            u32 nc = 0;
            if (count != 0) {
                nc = count < 0x1000 ? count : 0x1000;
                Call1(At::FreeItemTestGroup, table);
                for (u32 i = 0; i < nc; ++i) {
                    const u64 record = items_c + sizeof(BoxHit) * i;
                    const u32 key = R<u32>(record + offsetof(BoxHit, test_index)), word = R<u32>(record + offsetof(BoxHit, mesh_word));
                    const u64 group = item_group(key);
                    if (group == 0) {
                        continue; // past the recording's table (counted, logged)
                    }
                    snapshot(group);
                    u8 entry[sizeof(ItemTestResult)];
                    std::memcpy(entry, reinterpret_cast<const void*>(record), offsetof(ItemTestResult, name));
                    std::memcpy(entry + offsetof(ItemTestResult, name), reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_2)), sizeof(ItemTestResult::name));
                    const u32 ids[3] = {key & 0xffff, word >> 16, word & 0xffff};
                    std::memcpy(entry + offsetof(ItemTestResult, ids), ids, sizeof(ids));
                    std::memset(entry + offsetof(ItemTestResult, cleared), 0, 4);
                    sink.Append(group + offsetof(ItemTestGroup, results), entry, sizeof(ItemTestResult), 0x5d17);
                    release(group);
                }
                Unlock(frame + offsetof(FrameData, item_test_groups.lock));
                sr_items.fetch_add(nc, std::memory_order_relaxed);
            }
            if (result != 0) {
                sink.Put<u32>(result + offsetof(TestResults, third_pass_hit_count), nc);
                sink.Put<u32>(result + offsetof(TestResults, third_pass_hit_limit), 0x1000);
                sink.Put<s32>(result + offsetof(TestResults, third_pass_hit_share), static_cast<s32>(static_cast<s64>(static_cast<float>(nc) * R<float>(Global(At::Number0_0244141)))));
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
    if (family >= Families) {
        return;
    }
    auto copy = std::make_shared<TableCopy>();
    const u32 count = R<u32>(table + offsetof(GameArray, count));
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
        const u32 count = R<u32>(a.array + offsetof(GameArray, count));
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
    return (R<u64>(buffer + offsetof(GpuBufferObject, buffer)) == 0 || R<u32>(buffer + offsetof(GpuBufferObject, kind)) - 1u < 2u) ? R<u64>(buffer + offsetof(GpuBufferObject, memory)) : R<u64>(R<u64>(R<u64>(buffer + offsetof(GpuBufferObject, buffer)) + offsetof(MappedBufferHolder, buffer)) + offsetof(MappedBuffer, data));
}
u32 Truncate(float v) {
    return static_cast<u32>(_mm_cvttss_si64(_mm_set_ss(v))); // the engine's cvttss2si (64-bit, low half used)
}
/// The fur results packed for the game: each float4 into four bytes (min with the engine's limit, scaled, truncated; below 0 -> 0). The engine packs groups of
/// four in a vector loop (NaN -> 0) when its output does not overlap the input, the rest one by one (NaN -> the limit), and so do we.
void PackFur(u64 src, u64 out, u32 count) {
    u32 first_scalar = 0;
    if (count >= 4 && (count & ~3u) != 0) {
        const u64 src_end = ItemAt<float>(src, 4ull * count - 1);
        if (ItemAt<u32>(out, 1) > src_end || src > out + 4ull * count) {
            const u32 vector = count & ~3u;
            for (u32 i = 0; i < vector; ++i) {
                const u32 lane = i & 3;
                const float limit = R<float>(Global(At::Number1_32) + 4 * lane), scale = R<float>(Global(At::Number255_7) + 4 * lane);
                u32 packed = 0;
                for (u32 c = 0; c < 4; ++c) {
                    const float v = R<float>(src + sizeof(Float4) * i + 4 * c);
                    const float m = v < limit ? v : limit; // vminps: the limit when either is NaN
                    if (0.0f <= v) {
                        packed |= Truncate(m * scale) << (8 * c);
                    }
                }
                W<u32>(out + sizeof(u32) * (u64{i} + 1), packed);
            }
            first_scalar = vector;
        }
    }
    const float limit = R<float>(Global(At::Number1_28)), scale = R<float>(Global(At::Number255_6));
    for (u32 i = first_scalar; i < count; ++i) {
        u32 packed = 0;
        for (u32 c = 0; c < 4; ++c) {
            const float v = R<float>(src + sizeof(Float4) * i + 4 * c);
            const float m = v < limit ? v : limit;
            if (!(0.0f > v)) {
                packed |= Truncate(m * scale) << (8 * c);
            }
        }
        W<u32>(out + sizeof(u32) * (u64{i} + 1), packed);
    }
}

/// Returns the engine function's value: 0 when no read-back was pending, else the element count + 1.
u32 FurReadBody(u64 fur, u64 out, u32 channel, bool dry) {
    const u64 results = R<u64>(fur + (channel != 0 ? offsetof(FurSimulation, results) : offsetof(FurSimulation, second_results)));
    if (results == 0) {
        return 0;
    }
    const u64 shared = R<u64>(fur + offsetof(FurSimulation, readback));
    if (shared == 0 || R<u32>(shared + offsetof(FurReadback, pending)) == 0) {
        return 0;
    }
    const u32 second = channel == 0 ? 1 : 0;
    if (!dry) {
        u64 mapped[2] = {}; // the engine's mapped-subresource record: data pointer, row pitch, depth pitch (16 bytes)
        using Map = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64*);
        if (reinterpret_cast<Map>(Global(At::DeviceContextMap))(R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, context)), R<u64>(shared + offsetof(FurReadback, gpu_copies[0]) + 8ull * second), 0, 1, 0, 0, mapped) >= 0) {
            const u64 staging = R<u64>(shared + offsetof(FurReadback, results[0]) + 8ull * second);
            const u32 stride = R<u32>(staging + offsetof(GpuBufferObject, stride));
            const u32 size = R<u32>(staging + offsetof(GpuBufferObject, memory_size));
            std::memcpy(reinterpret_cast<void*>(BufferData(staging)), reinterpret_cast<const void*>(mapped[0]), size - size % stride);
        }
        W<u32>(shared + offsetof(FurReadback, pending), 0);
    }
    const u32 count = R<u32>(results + offsetof(GpuBufferObject, used_count));
    if (out != 0) {
        if (!dry) {
            W<u32>(out, R<u32>(fur + offsetof(FurSimulation, result_word)));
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
    // the engine's common exit: eax = its return value; its packed output is compared with ours packed again into scratch
    if (!fur_traced) {
        return 0;
    }
    fur_traced = false;
    const u64 out = fur_args[1];
    bool same = true;
    const u64 results = R<u64>(fur_args[0] + (fur_args[2] != 0 ? offsetof(FurSimulation, results) : offsetof(FurSimulation, second_results)));
    if (out != 0 && results != 0 && static_cast<u32>(c->rax) != 0) {
        const u32 count = R<u32>(results + offsetof(GpuBufferObject, used_count));
        std::vector<u8> scratch(4ull * count + 4);
        PackFur(BufferData(results), reinterpret_cast<u64>(scratch.data()), count);
        same = std::memcmp(scratch.data() + 4, reinterpret_cast<const void*>(ItemAt<u32>(out, 1)), 4ull * count) == 0;
    }
    const u32 expected = results == 0 ? 0 : static_cast<u32>(c->rax); // the pending word is cleared by now: the value is checked by count
    if (static_cast<u32>(c->rax) != 0 && results != 0 && expected != R<u32>(results + offsetof(GpuBufferObject, used_count)) + 1) {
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
constexpr u64 ImmediateContext = offsetof(Binding::RenderDevice, context);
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
    return {R<u8*>(descriptor), R<u32>(descriptor + offsetof(ReadbackDestination, height)), R<u32>(descriptor + offsetof(ReadbackDestination, pitch))};
}

struct ComputeReadbackStats {
    std::atomic<u64> calls{0};
    std::atomic<u64> map_failures{0};
    std::atomic<u64> invalid_output{0};
    std::atomic<u64> outputs{0};
    std::atomic<u64> bytes{0};
    std::atomic<u64> last_caller{0};
};
ComputeReadbackStats flipped_stats, triple_stats, pair_stats, dispatch_stats;
std::atomic<u64> flipped_staging_created{0}, flipped_staging_failed{0}, triple_selector_miss{0};

void NoteComputeCall(ComputeReadbackStats& stats, u64 caller) {
    stats.calls.fetch_add(1, std::memory_order_relaxed);
    if (Binding::IsGameCode(caller)) {
        stats.last_caller.store(Binding::GameAddressOf(caller), std::memory_order_relaxed);
    }
}

u64 CurrentRenderDevice() {
    return R<u64>(Global(At::RenderDevice));
}

MappedRead MapComputeRead(u64 ctx, u64 resource, ComputeReadbackStats& stats) {
    using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, MappedRead*);
    MappedRead mapped{};
    if (reinterpret_cast<MapFn>(Global(At::DeviceContextMap))(ctx, resource, 0, MapRead, 0, 0, &mapped) < 0 ||
        mapped.data == nullptr) {
        stats.map_failures.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    return mapped;
}

void CopySubresource(u64 ctx, u64 dst, u64 src, u32 source_subresource = 0) {
    using CopyFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u32);
    reinterpret_cast<CopyFn>(Global(At::CopySubresourceCall))(ctx, dst, 0, src, source_subresource);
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
    const u64 slot = owner + offsetof(ComputeInterface, flip_staging);
    const u64 old = R<u64>(slot);
    if (old != 0) {
        if (R<u32>(old + offsetof(GraphicsTexture, width)) == width && R<u32>(old + offsetof(GraphicsTexture, height)) == height) {
            return old;
        }
        // Js textures carry a 64-bit reference count and destroy via slot 0x10.
        std::atomic_ref<u64> refs(*reinterpret_cast<u64*>(old + offsetof(GraphicsTexture, references)));
        if (refs.fetch_sub(1) == 1) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(old, offsetof(ObjectFunctions, destroy)))(old);
        }
        W<u64>(slot, 0);
    }
    // Texture2D: one mip, one slice, RGBA16 float, one sample, staging, CPU read/write.
    const std::array<u32, 11> desc{width, height, 1, 1, 10, 1, 0, 3, 0, 0x30000, 0};
    using CreateFn = s32(PS4_SYSV_ABI*)(u64, const u32*, u64, u64);
    const u64 js_device = R<u64>(CurrentRenderDevice() + offsetof(Binding::RenderDevice, graphics_device));
    if (reinterpret_cast<CreateFn>(Global(At::CreateTexture2D))(js_device, desc.data(), 0, slot) < 0) {
        flipped_staging_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 staging = R<u64>(slot);
    (staging != 0 ? flipped_staging_created : flipped_staging_failed).fetch_add(1, std::memory_order_relaxed);
    return staging;
}

u64 PS4_SYSV_ABI ReadbackImageFlipped(u64 owner, u64 request, u64 subresource, u64 output, u64, u64, u64 caller, u64) {
    TLG_C_PATH("a11_readback_image_flipped", "ComputeInterface readback from {:#x}", caller);
    NoteComputeCall(flipped_stats, caller);
    const u64 selector = R<u64>(request + offsetof(ReadbackRequest, selector));
    if (R<u64>(selector + offsetof(TargetSelector, target_key)) == 0) {
        return Handled | 1;
    }
    using FindTarget = u64(PS4_SYSV_ABI*)(u64, u64);
    const u64 target = reinterpret_cast<FindTarget>(Global(At::DefaultEnvTexture))(CurrentRenderDevice(), selector);
    if (target == 0) {
        return Handled | 1;
    }
    const u64 extent = R<u64>(target + offsetof(SelectedTarget, size));
    const u32 width = R<u32>(extent + offsetof(TargetSet, width));
    const u32 height = R<u32>(extent + offsetof(TargetSet, height));
    const u64 staging = GetFlipStaging(owner, width, height);
    if (staging == 0) {
        return Handled | 1;
    }
    const u64 ctx = R<u64>(CurrentRenderDevice() + ImmediateContext);
    const u64 src = R<u64>(R<u64>(R<u64>(target + offsetof(SelectedTarget, textures)) + offsetof(TargetSet, textures[0])) + offsetof(RenderTexture, texture));
    const u32 mip = (R<u32>(request + offsetof(ReadbackRequest, flags)) & 2) != 0 ? static_cast<u32>(subresource) : 0;
    CopySubresource(ctx, staging, src, mip);
    const auto mapped = MapComputeRead(ctx, staging, flipped_stats);
    if (mapped.data == nullptr || width == 0 || height == 0) {
        return Handled | 1;
    }
    const auto dst = ReadOutput(output);
    const u32 output_width = R<u32>(output + offsetof(ReadbackDestination, width));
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
    NoteComputeCall(triple_stats, caller);
    if (R<u64>(R<u64>(request + offsetof(ReadbackRequest, selector)) + offsetof(TargetSelector, target_key)) != 0x1b0) {
        triple_selector_miss.fetch_add(1, std::memory_order_relaxed);
        return Handled;
    }
    const u64 device = CurrentRenderDevice();
    const u64 ctx = R<u64>(device + ImmediateContext);
    constexpr std::array<u64, 3> slots{offsetof(Binding::RenderDevice, three_readbacks[0]), offsetof(Binding::RenderDevice, three_readbacks[2]), offsetof(Binding::RenderDevice, three_readbacks[1])};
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
    NoteComputeCall(pair_stats, caller);
    const u64 ctx = R<u64>(CurrentRenderDevice() + ImmediateContext);
    constexpr std::array<u64, 2> sources{offsetof(Binding::RenderDevice, pair_sources[0]), offsetof(Binding::RenderDevice, pair_sources[1])};
    const std::array<u64, 2> outputs{first, second};
    for (size_t i = 0; i < sources.size(); ++i) {
        const u64 device = CurrentRenderDevice();
        CopySubresource(ctx, R<u64>(device + offsetof(Binding::RenderDevice, pair_readback)), R<u64>(device + sources[i]));
        const auto mapped = MapComputeRead(ctx, R<u64>(CurrentRenderDevice() + offsetof(Binding::RenderDevice, pair_readback)), pair_stats);
        if (mapped.data != nullptr) {
            const u64 output = outputs[i];
            const u32 bytes = R<u32>(output + offsetof(ReadbackDestination, height)) * mapped.row_pitch;
            CopyLinearOutput(mapped, R<void*>(output), bytes, pair_stats);
        }
    }
    return Handled | 1;
}

u64 PS4_SYSV_ABI DispatchAndReadback512K(u64 owner, u64 value, u64 output, u64, u64, u64, u64 caller, u64) {
    TLG_C_PATH("a11_dispatch_readback_512k", "ComputeInterface readback from {:#x}", caller);
    NoteComputeCall(dispatch_stats, caller);
    const u64 device = CurrentRenderDevice();
    const u64 ctx = R<u64>(device + ImmediateContext);
    const auto dispatch = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(At::DispatchWithFence));
    constexpr u64 CsUav = offsetof(GraphicsContext, compute_write_views), CsShader = offsetof(GraphicsContext, compute_shader), CsConstant = offsetof(GraphicsContext, compute_constant_buffers), CsSrv = offsetof(GraphicsContext, compute_shader_views);
    W<u64>(ctx + CsUav, R<u64>(owner + offsetof(ComputeInterface, dispatch_write_view)));
    W<u64>(ctx + CsShader, R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[124].shader)));
    dispatch(ctx, 512, 1, 1);
    W<u64>(ctx + CsUav, 0);

    const u64 constants = owner + offsetof(ComputeInterface, dispatch_constants);
    W(constants, std::array<u32, 4>{static_cast<u32>(value), 0, 0, 0});
    using UpdateFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32);
    reinterpret_cast<UpdateFn>(Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, R<u64>(owner + offsetof(ComputeInterface, dispatch_constant_buffer)), 0, 0, constants, 0, 0);
    W<u64>(ctx + CsConstant, R<u64>(owner + offsetof(ComputeInterface, dispatch_constant_buffer)));
    W<u64>(ctx + CsUav, R<u64>(owner + offsetof(ComputeInterface, dispatch_write_view)));
    const u64 updated_device = CurrentRenderDevice();
    W(ctx + CsSrv, R<std::array<u64, 2>>(updated_device + offsetof(Binding::RenderDevice, dispatch_inputs)));
    W<u64>(ctx + CsShader, R<u64>(updated_device + offsetof(Binding::RenderDevice, compute_shaders[123].shader)));
    const u32 width = R<u32>(updated_device + offsetof(Binding::RenderDevice, dispatch_width));
    const u32 height = R<u32>(updated_device + offsetof(Binding::RenderDevice, dispatch_height));
    dispatch(ctx, (width + 15) >> 4, (height + 15) >> 4, 1);
    W<u64>(ctx + CsUav, 0);
    W<u64>(ctx + CsConstant, 0);
    W(ctx + CsSrv, std::array<u64, 2>{});

    using CopyWhole = void(PS4_SYSV_ABI*)(u64, u64, u64);
    reinterpret_cast<CopyWhole>(Global(At::CopyWholeResourceCall))(ctx, R<u64>(owner + offsetof(ComputeInterface, dispatch_readback)), R<u64>(owner + offsetof(ComputeInterface, dispatch_result)));
    const auto mapped = MapComputeRead(ctx, R<u64>(owner + offsetof(ComputeInterface, dispatch_readback)), dispatch_stats);
    if (mapped.data != nullptr) {
        CopyLinearOutput(mapped, reinterpret_cast<void*>(output), ReadbackSize, dispatch_stats);
    }
    return Handled | 1;
}

nlohmann::json ComputeReport(const ComputeReadbackStats& stats) {
    return {{"calls", stats.calls.load()}, {"fallback", 0},
            {"map_failures", stats.map_failures.load()}, {"invalid_output", stats.invalid_output.load()},
            {"outputs", stats.outputs.load()}, {"bytes", stats.bytes.load()},
            {"last_caller", stats.last_caller.load()}};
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
    nlohmann::json j = {{"legacy", false}};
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
    return {{"enabled", true},
            {"compute", {{"flipped", ComputeReport(flipped_stats)}, {"three", ComputeReport(triple_stats)},
                         {"pair", ComputeReport(pair_stats)}, {"dispatch_512k", ComputeReport(dispatch_stats)},
                         {"staging_created", flipped_staging_created.load()}, {"staging_failed", flipped_staging_failed.load()},
                         {"selector_miss", triple_selector_miss.load()}}},
            {"reader", {{"calls", sr_calls.load()}, {"rays", sr_rays.load()}, {"rays_kept", sr_rays_kept.load()}, {"boxes", sr_boxes.load()},
                        {"boxes_kept", sr_boxes_kept.load()}, {"bulk_passes", sr_bulk.load()}, {"bulk_groups", sr_bulk_groups.load()}, {"bulk_refused", sr_bulk_refused.load()}, {"index", sr_index.load()}, {"hits", sr_hits.load()}, {"items", sr_items.load()}}},
            {"reader_tables", ReaderTablesReport()},
            {"fur", {{"calls", fur_calls.load()}, {"pending", fur_pending.load()}, {"packed", fur_packed.load()}}},
            {"fur_verify", {{"runs", furv_runs.load()}, {"same", furv_same.load()}, {"differ", furv_differ.load()}}},
            {"reader_verify", {{"runs", srv_runs.load()}, {"same", srv_same.load()}, {"differ", srv_differ.load()}, {"entries", srv_entries.load()},
                               {"writes", srv_writes.load()}, {"first", srv_first}}}};
}

} // namespace Core::NativeReadbacks
