// SPDX-License-Identifier: GPL-2.0-or-later
// See materials.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "native/new_engine/materials.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <vector>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_vkb_objects.h"

namespace Core::NewEngine::Materials {
using namespace Core::NativeGuest;
namespace {

std::atomic<bool> check{false};
std::atomic<u64> c_passes{0}, c_objects{0}, c_same{0}, c_changed{0}, c_first{0}, c_moved{0}, c_old{0}, c_settled{0}, c_open{0}, c_checked{0}, c_different{0};

inline void Fetch(u64 address) { // (a wrong address does nothing)
    _mm_prefetch(reinterpret_cast<const char*>(address), _MM_HINT_T0);
}

// ---- the constants
constexpr u32 Words = 40;           ///< a constant buffer of a material: 0xa0 bytes
constexpr u32 Sets = 1024, Ways = 4; ///< kept materials, by their address
struct Kept {
    u64 object{};           ///< the material's buffer object (+ 0x38) at the last write
    u32 index{}, second{};  ///< which of its three buffers (+ 0x440); it has a second part
    u64 block{};            ///< the memory that buffer was given
    u32 left{};             ///< the picture that used this entry's place in the steady memory last; `steady`: it is used now
    bool steady{};
    u32 frame{};            ///< the picture at the last look (the block's age is only known as long as it is looked at)
    alignas(32) std::array<std::array<u32, Words>, 2> words{};
};
/// The game's writer (0x01eeb610) fills memory it finds through the buffer object: here through one of ours, so that it writes into `words`
struct Stand {
    alignas(64) std::array<u8, 0x500> object{};
    std::array<std::array<u8, 0x40>, 2> buffers{};
    alignas(32) std::array<std::array<u32, Words>, 2> words{};
    bool ready{};
};
struct Table { // (one thread at a time: the task's)
    alignas(64) std::array<std::array<u64, Ways>, Sets> keys{}; ///< the material of each entry
    std::array<std::array<Kept, Ways>, Sets> kept{};
    Stand stand{};
};
Table& T() {
    static const auto table = std::make_unique<Table>();
    return *table;
}
u32 SetOf(u64 material) {
    return static_cast<u32>((material >> 4) ^ (material >> 12)) & (Sets - 1);
}
u64 Writer() {
    static const u64 original = GuestHooks::OriginalEntry("LightWrites"); // (past our hook on it, which gives the buffer new memory)
    return original;
}
/// The material's constants as the game would write them now. True: it has a second part
bool WorkOut(u64 material, Stand& s) {
    const u64 object = reinterpret_cast<u64>(s.object.data());
    if (!s.ready) {
        s.ready = true;
        for (u32 k = 0; k < 2; ++k) {
            W<u64>(object + (k == 0 ? 0xc0 : 0x2d0), reinterpret_cast<u64>(s.buffers[k].data()));
            W<u64>(reinterpret_cast<u64>(s.buffers[k].data()) + 0x30, reinterpret_cast<u64>(s.words[k].data()));
        }
    }
    W<u32>(object + 0x440, 2); // (the writer goes on to the next of three: 0)
    W<u32>(object + 0x444, 0); // (set when there is a second part)
    W<u32>(object + 0x448, 0); // (the texture views are not asked for)
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Writer())(object, material);
    return R<u32>(object + 0x444) != 0;
}

// ---- the frame ring (JsDevice_AllocFrameGarlic 0x02476350): + 0 its size, + 4 where the next block goes, + 0x18 its memory
u64 ring_memory = 0, ring_size = 0, ring_at = 0; ///< at the start of the pass (one thread: the task's)
/// The game's picture counter (written by 0x01c57908's loop). Age() knows the age only within one round of the ring: a material not looked at for more pictures than this (not published,
/// not live, the part switched off, a pause without this task) is written again whatever its age seems to be
constexpr u64 PictureCounter = 0x0691f090;
constexpr u32 LookGap = 4;
u32 picture = 0; ///< at the start of the pass
/// The block was given out so many bytes ago; ~0: it is not in the ring
u64 Age(u64 block) {
    if (ring_size == 0 || block < ring_memory || block >= ring_memory + ring_size) {
        return ~0ull;
    }
    const u64 at = block - ring_memory;
    return ring_at >= at ? ring_at - at : ring_at + ring_size - at;
}
/// A block is written again long before the ring comes round to it: after an eighth to a third of the ring, not all in the same step
bool Old(u64 material, u64 block) {
    const u64 limit = ring_size / 8 + ((material >> 5) & 15) * (ring_size / 80);
    return Age(block) > limit;
}

/// Memory that stays (SteadyConstants): a place for each entry of the table, 256 bytes a part. What does not change goes there once and is never written again; the place of something that
/// did change is free again when no picture on its way can read it any more
constexpr u32 StillRead = 16; ///< pictures
u64 steady_memory = 0;        ///< at the start of the pass; 0: none
u64 PlaceOf(u32 set, u32 way, u32 part) {
    return steady_memory + ((u64{set} * Ways + way) * 2 + part) * 0x100;
}
static_assert(u64{Sets} * Ways * 2 * 0x100 == 2ull << 20);

/// The buffer (first or second part) the object's index names, and the memory its descriptor points at
u64 BufferAt(u64 object, u32 part, u32 index) {
    return R<u64>(object + (part == 0 ? 0xc0 : 0x2d0) + u64{index} * 0xb0);
}
u64 BlockOf(u64 buffer) {
    return static_cast<u64>(R<u32>(buffer + 0x60)) | static_cast<u64>(R<u32>(buffer + 0x64) & 0xfffu) << 32;
}

/// MaterialDefinition_RefreshIfDirty (0x01d5ddf0) would find nothing to do and answer 0
bool Settled(u64 material) {
    if (R<u32>(material + 0x16c) == 0xffffffffu || R<u32>(material + 0x20) != 0 || R<u32>(material + 0x168) == 0) {
        return false;
    }
    const u64 second = R<u64>(material + 0x40);
    if (second == 0) {
        return true;
    }
    const u64 inner = R<u64>(second + 0x58);
    return R<u32>(second + 0x20) == 0 && (inner == 0 || R<u32>(inner + 0x20) == 0);
}

// ---- the walk
/// The registry's recursive lock: + 0x90 mutex, + 0x98 owner, + 0xa0 depth
class Hold {
public:
    explicit Hold(u64 registry_) : registry{registry_} {
        const u64 self = CallA(PthreadSelf);
        if (R<u64>(registry + 0x98) != self) {
            CallA(MutexLock, registry + 0x90);
            W<u64>(registry + 0x98, self);
        }
        W<s32>(registry + 0xa0, R<s32>(registry + 0xa0) + 1);
    }
    ~Hold() {
        const s32 depth = R<s32>(registry + 0xa0) - 1;
        W<s32>(registry + 0xa0, depth);
        if (depth == 0) {
            W<u64>(registry + 0x98, 0);
            CallA(MutexUnlock, registry + 0x90);
        }
    }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;

private:
    u64 registry;
};

} // namespace

void Each(u64 registry, void (*call)(u64, const float*), const float* step) {
    if (registry == 0) {
        return;
    }
    thread_local std::vector<u64> objects;
    objects.clear();
    const Hold hold{registry};
    // the chains of the table: + 0x60 the heads, + 0x68 their number; a link: + 8 the object, + 0x10 the next one
    const u64 heads = R<u64>(registry + 0x60);
    const u32 count = R<u32>(registry + 0x68);
    for (u32 i = 0; i < count; ++i) {
        if (i + 8 < count) {
            Fetch(R<u64>(heads + 8ull * (i + 8)));
        }
        for (u64 link = R<u64>(heads + 8ull * i); link != 0; link = R<u64>(link + 0x10)) {
            objects.push_back(R<u64>(link + 8));
        }
    }
    const size_t n = objects.size();
    const u64 table = Global(NameTableAt) + 0x18; // (by the number at + 0xc: the published object of that number)
    const bool sees_all = (R<u8>(GuestTcb() - 0x38) & 1) == 1;
    for (size_t i = 0; i < n; ++i) {
        if (i + 20 < n) {
            Fetch(objects[i + 20]);
        }
        if (i + 12 < n) {
            const u64 next = objects[i + 12];
            Fetch(table + 0x20ull * R<u32>(next + 0xc));
            for (u64 line = 0x40; line < 0x200; line += 0x40) {
                Fetch(next + line);
            }
            Fetch(reinterpret_cast<u64>(&T().keys[SetOf(next)]));
        }
        if (i + 6 < n) {
            const u64 next = objects[i + 6];
            Fetch(R<u64>(next + 0x38) + 0x440);
            Fetch(R<u64>(next + 0x40) + 0x20);
        }
        const u64 object = objects[i];
        const u64 published = R<u64>(table + 0x20ull * R<u32>(object + 0xc));
        if (published == 0 || ((R<u8>(published + 0x16) & 4) == 0 && !sees_all)) {
            continue;
        }
        if (R<u32>(object + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
        }
        call(object, step);
        Release(object);
    }
    c_objects.fetch_add(n, std::memory_order_relaxed);
}

void Begin() {
    c_passes.fetch_add(1, std::memory_order_relaxed);
    picture = R<u32>(Global(PictureCounter));
    const u64 system = R<u64>(Global(0x06b03558));
    const u64 allocator = system != 0 ? R<u64>(system + 0x10238) : 0;
    ring_size = allocator != 0 ? R<u32>(allocator) : 0;
    ring_at = allocator != 0 ? R<u32>(allocator + 4) : 0;
    ring_memory = allocator != 0 ? R<u64>(allocator + 0x18) : 0;
    u64 bytes = 0;
    if (!Vkb::SteadyConstants(steady_memory, bytes)) {
        steady_memory = 0;
    }
}

bool Unchanged(u64 material) {
    const u64 object = R<u64>(material + 0x38);
    if (Writer() == 0 || object == 0 || !Settled(material) || R<u32>(object + 0x448) != 0) {
        c_open.fetch_add(1, std::memory_order_relaxed); // (changed, new, or its texture views have to be made: the whole of the game's way)
        return false;
    }
    Table& table = T();
    const auto& words = table.stand.words;
    const bool second = WorkOut(material, table.stand);
    const u32 set = SetOf(material);
    for (u32 way = 0; way < Ways; ++way) {
        if (table.keys[set][way] != material) {
            continue;
        }
        Kept& k = table.kept[set][way];
        if (k.object != object || k.index != R<u32>(object + 0x440) || (k.second != 0) != second) {
            c_moved.fetch_add(1, std::memory_order_relaxed); // (written by somebody else since: another part of the game makes these buffers too)
            return false;
        }
        if (std::memcmp(k.words[0].data(), words[0].data(), sizeof(k.words[0])) != 0 ||
            (second && std::memcmp(k.words[1].data(), words[1].data(), sizeof(k.words[1])) != 0)) {
            c_changed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (picture - k.frame > LookGap) {
            c_old.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (!k.steady && Old(material, k.block)) {
            if (steady_memory == 0 || picture - k.left <= StillRead) {
                c_old.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            // it has not changed since its block was given out: into the memory that stays, the buffer renamed as the game's UpdateSubresource does it
            const u64 system = R<u64>(Global(0x06b03558));
            for (u32 part = 0; part < (second ? 2u : 1u); ++part) {
                const u64 buffer = BufferAt(object, part, k.index), place = PlaceOf(set, way, part);
                std::memcpy(reinterpret_cast<void*>(place), words[part].data(), sizeof(words[part]));
                W<u32>(buffer + 0x60, static_cast<u32>(place));
                W<u32>(buffer + 0x64, (static_cast<u32>(place >> 32) & 0xfffu) | 0x100000u);
                W<u64>(buffer + 0x160, std::atomic_ref<u64>(*reinterpret_cast<u64*>(system + 0x302a0)).fetch_add(1));
            }
            k.block = PlaceOf(set, way, 0), k.steady = true;
            c_settled.fetch_add(1, std::memory_order_relaxed);
        }
        k.frame = picture;
        c_same.fetch_add(1, std::memory_order_relaxed);
        if (check.load(std::memory_order_relaxed)) [[unlikely]] {
            for (u32 part = 0; part < (second ? 2u : 1u); ++part) {
                const u64 buffer = BufferAt(object, part, k.index);
                c_checked.fetch_add(1, std::memory_order_relaxed);
                if (std::memcmp(reinterpret_cast<const void*>(BlockOf(buffer)), words[part].data(), sizeof(words[part])) != 0 &&
                    c_different.fetch_add(1, std::memory_order_relaxed) < 16) {
                    LOG_ERROR(Core, "materials: {:#x} part {} left alone, but its buffer's memory {:#x} holds something else ({} bytes old of {})", material, part, BlockOf(buffer),
                              Age(BlockOf(buffer)), ring_size);
                }
            }
        }
        return true;
    }
    c_first.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void Written(u64 material) {
    const u32 set = SetOf(material);
    Table& table = T();
    u32 way = Ways;
    for (u32 w = 0; w < Ways && way == Ways; ++w) {
        way = table.keys[set][w] == material ? w : Ways;
    }
    for (u32 w = 0; w < Ways && way == Ways; ++w) {
        way = table.keys[set][w] == 0 ? w : Ways;
    }
    if (way == Ways) {
        way = static_cast<u32>(material >> 7) % Ways;
    }
    table.keys[set][way] = 0;
    if (Kept& k = table.kept[set][way]; k.steady) { // (whoever had this place: pictures on their way still read it)
        k.steady = false, k.left = picture;
    }
    const u64 object = R<u64>(material + 0x38);
    if (Writer() == 0 || object == 0 || R<u32>(object + 0x448) != 0) {
        return;
    }
    const u64 other = R<u64>(material + 0x40);
    const bool second = other != 0 && R<u64>(other + 0x58) != 0;
    Kept& k = table.kept[set][way];
    k.object = object, k.index = R<u32>(object + 0x440), k.second = second ? 1 : 0;
    if (k.index > 2) {
        return;
    }
    const u64 buffer = BufferAt(object, 0, k.index);
    if (buffer == 0) {
        return;
    }
    k.block = BlockOf(buffer);
    k.frame = picture;
    // what the game wrote just now, from its own memory (buffer + 0x30): that is what the card gets, whatever changed since
    for (u32 part = 0; part < (second ? 2u : 1u); ++part) {
        const u64 at = part == 0 ? buffer : BufferAt(object, 1, k.index);
        const u64 memory = at != 0 ? R<u64>(at + 0x30) : 0;
        if (memory == 0) {
            return;
        }
        std::memcpy(k.words[part].data(), reinterpret_cast<const void*>(memory), sizeof(k.words[part]));
    }
    table.keys[set][way] = material;
}

void SetCheck(bool on) {
    check.store(on, std::memory_order_relaxed);
}

nlohmann::json Report() {
    return {{"passes", c_passes.load()}, {"objects", c_objects.load()}, {"left_alone", c_same.load()},
            {"written", {{"changed", c_changed.load()}, {"first_time", c_first.load()}, {"written_elsewhere", c_moved.load()}, {"memory_getting_old", c_old.load()}, {"moved_to_steady_memory", c_settled.load()},
                         {"new_or_marked", c_open.load()}}},
            {"checked", c_checked.load()}, {"different", c_different.load()}, {"ring_bytes", ring_size}};
}

} // namespace Core::NewEngine::Materials
