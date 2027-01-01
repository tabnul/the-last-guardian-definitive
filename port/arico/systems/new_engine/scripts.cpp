// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "scripts".
//
// All scripts of the game share one state and one lock, so they can only get faster, not run side by side. Much of their time goes into reading
// a value of a game object (`ai.suspend`). The game's way for each read: a call as if to a script function, the metatable fetched, its functions searched, the name's text looked up in the
// game's list of all names (with a lock and a count up and down), then the object's class and its parents searched for that name.
//   reading    0x01e9cd90 (what the machine calls for `object.name` when the object is no table): the place of a name in a class is remembered, and a plain number handed over at once
//   writing    0x01f5fff0 (the game's function for `object.name = x`): the same memory
//   the clock  the machine reads the processor's clock at every small call, only for a statistics page nobody opens (0x01edd700): 228 places, left out
// The memory: (class, the script's string) -> the class's own entry. The classes' lists are made at the start of the game and stay. A string of the scripts may be thrown away and its address used
// for another one: the entry keeps the string's own check sum and length too. Everything unusual goes the game's way.

#include "arico/systems/new_engine/scripts.h"

#include <array>
#include <atomic>
#include <bit>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/binding/animation.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/game_variables.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/script.h"
#include "arico/binding/script_clock_reads.h"

namespace Core::NewEngine::Scripts {
namespace {
using namespace Core::NativeGuest;

namespace At = Core::Binding::At;
using Core::Binding::ClassRecord, Core::Binding::CountedObject, Core::Binding::GameApp, Core::Binding::NamedMember, Core::Binding::NameEntry, Core::Binding::ScriptCallRecord,
    Core::Binding::ScriptEntry, Core::Binding::ScriptGameFunction, Core::Binding::ScriptGlobals, Core::Binding::ScriptManager, Core::Binding::ScriptObjectBox, Core::Binding::ScriptString,
    Core::Binding::ScriptTable, Core::Binding::ScriptValue, Core::Binding::ScriptVm;
enum Type : u32 { Nil = 0, Number = 3, String = 4, Object = 7, GameFunction = 10 };

/// A value of the scripts as the machine passes it: type (low four bits), value
struct Value {
    u64 type = Nil;
    u64 value = 0;
};
struct Count { ///< written by the one thread that holds the scripts' lock: no locked add
    std::atomic<u64> n{0};
    void operator++() {
        n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
};
Count c_numbers, c_pushed, c_functions, c_unknown, c_game, c_writes, c_found, c_checked, c_different, c_meanwhile;
std::atomic<bool> on{false}, check{false};
std::atomic<u32> clocks_out{0};
std::array<std::atomic<u64>, 8> last_different{};

/// What a class knows under a name. `seal` binds the four together: a half-written entry never fits
struct Known {
    u64 of = 0, name = 0, entry = 0, seal = 0;
};
std::array<Known, 4096> known{};
u64 Seal(u64 of, u64 name, u64 entry, u64 sum) {
    return (std::rotl(of, 17) ^ name) * 0x9e3779b97f4a7c15ull + std::rotl(entry, 31) + sum;
}

/// The script table `table` searched for the string `key`: the address of its value, 0 = not in it
u64 Search(u64 table, u64 key) {
    const u64 first = R<u64>(table + offsetof(ScriptTable, entries));
    if (first == 0) {
        return 0;
    }
    u64 at = first + ((((key >> 8) ^ (key >> 5) ^ key) & R<u32>(table + offsetof(ScriptTable, mask))) * sizeof(ScriptEntry));
    do {
        if (R<u64>(at + offsetof(ScriptEntry, key.value)) == key && (R<u32>(at) & 0xf) == String) {
            return at + offsetof(ScriptEntry, value);
        }
        at = R<u64>(first + static_cast<u64>((static_cast<s64>(at - first) >> 2) ^ -8)); // (the links lie below the table, backwards)
    } while (at != 0);
    return 0;
}
/// The entry of a name in a class or the nearest parent that has it, the game's way; 0 = none knows it
u64 SearchClass(u64 of, u64 string) {
    c_found.operator++();
    const u64 text = string + offsetof(ScriptString, text);
    const u32 name = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::NameId))(text, R<u32>(string + offsetof(ScriptString, check_sum)), R<u16>(string + offsetof(ScriptString, length_and_mark)), 0);
    u64 found = 0;
    for (u64 c = of; c != 0 && found == 0; c = R<u64>(c + offsetof(ClassRecord, parent))) {
        if (const u32 n = R<u32>(c + offsetof(ClassRecord, member_bucket_count)); n != 0) {
            for (u64 e = R<u64>(R<u64>(c + offsetof(ClassRecord, member_buckets)) + 8ull * (name % n)); e != 0; e = R<u64>(e + offsetof(NamedMember, next))) {
                if (R<u32>(e + offsetof(NamedMember, name)) == name) {
                    found = e;
                    break;
                }
            }
        }
    }
    if (name != 0 && std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameReferences) + sizeof(NameEntry) * name)).fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u32)>(Global(At::NameFree))(name);
    }
    return found;
}
u64 EntryOf(u64 of, u64 string) {
    const u64 sum = R<u32>(string + offsetof(ScriptString, check_sum)) | (static_cast<u64>(R<u16>(string + offsetof(ScriptString, length_and_mark))) << 32);
    if (of == 0 || R<u16>(string + offsetof(ScriptString, length_and_mark)) > 31) { // (the check sum covers 31 letters)
        return of != 0 ? SearchClass(of, string) : 0;
    }
    Known& k = known[((of >> 6) ^ (of >> 13) ^ (string >> 4) ^ (string >> 11)) & (known.size() - 1)];
    if (const Known now = k; now.of == of && now.name == string && now.seal == Seal(of, string, now.entry, sum)) {
        return now.entry;
    }
    const u64 entry = SearchClass(of, string);
    k = {of, string, entry, Seal(of, string, entry, sum)};
    return entry;
}

using ReadFn = Value(PS4_SYSV_ABI*)(u64, u32, u64, u32, u64, u64, u32);
ReadFn game_read = nullptr;
using CallFn = u64(PS4_SYSV_ABI*)(u64);
CallFn game_write = nullptr;

void Originals() {
    if (game_read == nullptr) {
        game_write = reinterpret_cast<CallFn>(GuestHooks::OriginalEntry("ScriptWriteField"));
        game_read = reinterpret_cast<ReadFn>(GuestHooks::OriginalEntry("ScriptReadField"));
    }
}

/// `object.name` for an object of the game; false: not for us
bool Read(u64 state, u32 type, u64 box, u64 name, u64 place, Value& out) {
    const u64 meta = R<u64>(box + offsetof(ScriptObjectBox, metatable));
    if (meta == 0 || (meta & 1) != 0) {
        return false;
    }
    const u64 way = Search(meta, R<u64>(R<u64>(state + offsetof(ScriptVm, globals_record)) + offsetof(ScriptGlobals, index_name.value))); // "__index"
    if (way == 0 || (R<u32>(way) & 0xf) != GameFunction || R<u64>(R<u64>(way + offsetof(ScriptValue, value)) + offsetof(ScriptGameFunction, function)) != Global(At::ScriptObjectIndex) || R<u8>(name + offsetof(ScriptString, text)) == '_') {
        return false;
    }
    const u64 object = R<u64>(box + offsetof(ScriptObjectBox, object));
    if (object == 0) {
        ++c_unknown;
        out = {};
        return true;
    }
    if (const u64 f = Search(meta, name); f != 0 && (R<u32>(f) & 0xf) == GameFunction) {
        ++c_functions;
        out = {R<u32>(f), R<u64>(f + offsetof(ScriptValue, value))};
        return true;
    }
    const u64 entry = EntryOf(R<u64>(object + offsetof(CountedObject, class_record)), name);
    if (entry == 0 || (R<u8>(entry + offsetof(NamedMember, member.flags) + 1) & 2) != 0) { // (bit 1: hidden from the scripts)
        ++c_unknown;
        out = {};
        return true;
    }
    const u32 kind = R<u32>(entry + offsetof(NamedMember, member.type)), marks = R<u32>(entry + offsetof(NamedMember, member.flags));
    if ((marks & 0x10000) == 0) { // (not a list)
        const u64 at = object + R<u32>(entry + offsetof(NamedMember, member.offset));
        if (kind == 4) {
            ++c_numbers;
            out = {Number, R<u32>(at)};
            return true;
        }
        if (kind == 2 || kind == 3 || (kind <= 1 && R<u64>(entry + offsetof(NamedMember, member.extra)) == 0)) {
            ++c_numbers;
            out = {Number, std::bit_cast<u32>(static_cast<float>(R<s32>(at)))};
            return true;
        }
    }
    // Everything else the game's own function puts on the stack, in a call record as it expects one: {our caller's base, 0, 0, results wanted, place}
    const u64 top = R<u64>(state + offsetof(ScriptVm, stack_top)), record = R<u64>(state + offsetof(ScriptVm, running_call)) + sizeof(ScriptCallRecord);
    if (record == R<u64>(state + offsetof(ScriptVm, calls_end)) || top + 3 * sizeof(ScriptValue) + 20 * sizeof(ScriptValue) > R<u64>(state + offsetof(ScriptVm, stack_end))) {
        return false; // (the game's way makes room)
    }
    ++c_pushed;
    const u64 base = R<u64>(state + offsetof(ScriptVm, stack_base));
    W<u64>(record + offsetof(ScriptCallRecord, base), base), W<u64>(record + offsetof(ScriptCallRecord, command), place);
    W<u32>(record + offsetof(ScriptCallRecord, tail_calls), 0), W<u32>(record + offsetof(ScriptCallRecord, results_wanted), 1);
    W<u32>(top, R<u32>(way)), W<u64>(top + offsetof(ScriptValue, value), R<u64>(way + offsetof(ScriptValue, value)));
    W<u32>(top + sizeof(ScriptValue), type), W<u64>(top + sizeof(ScriptValue) + offsetof(ScriptValue, value), box);
    W<u32>(top + 2 * sizeof(ScriptValue), String), W<u64>(top + 2 * sizeof(ScriptValue) + offsetof(ScriptValue, value), name);
    W<u64>(state + offsetof(ScriptVm, running_call), record), W<u64>(state + offsetof(ScriptVm, stack_base), top + sizeof(ScriptValue)),
        W<u64>(state + offsetof(ScriptVm, stack_top), top + 3 * sizeof(ScriptValue));
    struct {
        u64 state, object, property;
        u32 index, pad;
    } to{state, object, entry + offsetof(NamedMember, member), 0xffffffffu, 0}; // (index -1: the whole value)
    reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, void*)>(Global(At::ScriptPushProperty))(entry + offsetof(NamedMember, member), object, &to);
    const u64 end = R<u64>(state + offsetof(ScriptVm, stack_top));
    out = {R<u32>(end - sizeof(ScriptValue)), R<u64>(end - sizeof(ScriptValue) + offsetof(ScriptValue, value))};
    const u64 moved = R<u64>(state + offsetof(ScriptVm, stack_base)) - (top + sizeof(ScriptValue)); // (the stack may have been given more room elsewhere meanwhile)
    W<u64>(state + offsetof(ScriptVm, running_call), record - sizeof(ScriptCallRecord)), W<u64>(state + offsetof(ScriptVm, stack_base), base + moved),
        W<u64>(state + offsetof(ScriptVm, stack_top), top + moved);
    return true;
}
bool Same(const Value& ours, const Value& theirs) {
    const u32 a = ours.type & 0xf, b = theirs.type & 0xf;
    return a == b && (a == Nil || (a == Object ? R<u64>(ours.value + offsetof(ScriptObjectBox, object)) == R<u64>(theirs.value + offsetof(ScriptObjectBox, object)) : a == Number || a == 1 ? static_cast<u32>(ours.value) == static_cast<u32>(theirs.value) : a == 5 || ours.value == theirs.value));
}
/// `again`: ours, read once more behind the game's: a field another task writes at this moment may differ between the first two
template <class Again>
void Compare(u64 name, const Value& ours, const Value& theirs, Again&& again) {
    ++c_checked;
    const u32 a = ours.type & 0xf, b = theirs.type & 0xf;
    if (!Same(ours, theirs)) {
        if (Same(again(), theirs)) {
            ++c_meanwhile;
            return;
        }
        ++c_different;
        for (u32 i = 0; i < last_different.size(); ++i) {
            last_different[i].store(i < 4 ? R<u64>(name + offsetof(ScriptString, text) + 8 * i) : i == 4 ? a : i == 5 ? b : i == 6 ? ours.value : theirs.value, std::memory_order_relaxed);
        }
    }
}
/// 0x01e9cd90: the machine asks for `object.name`, the object being no table (or a table without that name)
Value PS4_SYSV_ABI ReadField(u64 state, u32 type, u64 box, u32 name_type, u64 name, u64 place, u32 hops) {
    Originals();
    if (on.load(std::memory_order_relaxed) && (type & 0xf) == Object && (name_type & 0xf) == String) {
        Value v;
        if (Read(state, type, box, name, place, v)) {
            if (check.load(std::memory_order_relaxed)) {
                const Value theirs = game_read(state, type, box, name_type, name, place, hops);
                Compare(name, v, theirs, [&] {
                    Value once_more;
                    return Read(state, type, box, name, place, once_more) ? once_more : Value{};
                });
            }
            return v;
        }
        ++c_game;
    }
    return game_read(state, type, box, name_type, name, place, hops);
}
/// 0x01f5fff0(state): `object.name = x`; on the stack the object, the name, the value
u64 PS4_SYSV_ABI WriteField(u64 state) {
    Originals();
    const u64 base = R<u64>(state + offsetof(ScriptVm, stack_base)), values = (R<u64>(state + offsetof(ScriptVm, stack_top)) - base) >> 4;
    if (!on.load(std::memory_order_relaxed) || values < 2 || (R<u32>(base) & 0xf) != Object || (R<u32>(base + sizeof(ScriptValue)) & 0xf) != String) {
        return game_write(state);
    }
    ++c_writes;
    const u64 object = R<u64>(R<u64>(base + offsetof(ScriptValue, value)) + offsetof(ScriptObjectBox, object));
    if (object == 0) {
        return 0;
    }
    const u64 entry = EntryOf(R<u64>(object + offsetof(CountedObject, class_record)), R<u64>(base + sizeof(ScriptValue) + offsetof(ScriptValue, value)));
    if (check.load(std::memory_order_relaxed)) {
        ++c_checked;
        if (SearchClass(R<u64>(object + offsetof(CountedObject, class_record)), R<u64>(base + sizeof(ScriptValue) + offsetof(ScriptValue, value))) != entry) {
            ++c_different;
        }
    }
    if (entry != 0 && (R<u32>(entry + offsetof(NamedMember, member.flags)) & 0x10200) == 0) { // (not hidden, not a list)
        struct {
            u64 state, property;
            s32 value;
            u32 zero = 0, none = 0xffffffffu, pad = 0;
        } from{state, entry + offsetof(NamedMember, member), 2 - static_cast<s32>(values)};
        reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, void*, u64)>(Global(At::ScriptWriteProperty))(entry + offsetof(NamedMember, member), object, &from, 1);
    }
    return 0;
}

/// Two bytes of the game's code; other threads may run beside them on the same page, so it stays runnable throughout
bool WriteCode(u64 at, u16 bytes) {
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(at), 2, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    W<u16>(at, bytes);
    VirtualProtect(reinterpret_cast<void*>(at), 2, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), 2);
#else
    void* const page = reinterpret_cast<void*>(at & ~u64{0xfff});
    const u64 size = ((at + 1) & ~u64{0xfff}) - (at & ~u64{0xfff}) + 0x1000;
    if (mprotect(page, size, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    W<u16>(at, bytes);
    mprotect(page, size, PROT_READ | PROT_EXEC);
#endif
    return true;
}
/// The clock reads of the statistics replaced by an empty instruction of the same length (what is written then is whatever the register held), or put back. Under the scripts' lock: nobody runs there
void SetClocks(bool out) {
    const u64 app = R<u64>(Global(Binding::At::App)), manager = app != 0 ? R<u64>(app + offsetof(GameApp, script_manager)) : 0;
    if (manager == 0 || (clocks_out.load() != 0) == out) {
        return;
    }
    const u64 self = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(Binding::At::ThreadSelf))();
    if (R<u64>(manager + offsetof(ScriptManager, lock_owner)) == self) {
        return; // (inside a script: next time)
    }
    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(Binding::At::MutexLock))(manager + offsetof(ScriptManager, mutex));
    constexpr u16 Clock = 0x310f, Empty = 0x9066;
    u32 n = 0;
    for (const u32 place : At::ScriptStatisticClockReads) {
        const u64 at = Global(place);
        n += R<u16>(at) == (out ? Clock : Empty) && WriteCode(at, out ? Empty : Clock);
    }
    clocks_out.store(out ? n : 0);
    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(Binding::At::MutexUnlock))(manager + offsetof(ScriptManager, mutex));
    LOG_WARNING(Core, "new engine, scripts: {} of {} clock reads {}", n, std::size(At::ScriptStatisticClockReads), out ? "left out" : "put back");
}
} // namespace

void Switch(bool wanted) {
    Originals();
    if (game_read == nullptr || game_write == nullptr) {
        return;
    }
    SetClocks(wanted);
    on.store(wanted, std::memory_order_release);
}
void SetCheck(bool wanted) {
    check.store(wanted);
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    return n == "new_engine_script_read" ? reinterpret_cast<u64>(&ReadField) : n == "new_engine_script_write" ? reinterpret_cast<u64>(&WriteField) : 0;
}
nlohmann::json Report() {
    const auto n = [](const Count& c) { return c.n.load(std::memory_order_relaxed); };
    nlohmann::json j{{"on", on.load()}, {"clock_reads_left_out", clocks_out.load()}, {"reads", {{"numbers", n(c_numbers)}, {"pushed_by_the_game", n(c_pushed)}, {"functions", n(c_functions)}, {"unknown", n(c_unknown)}, {"the_games_way", n(c_game)}}},
                     {"writes", n(c_writes)}, {"searched_in_the_class", n(c_found)}, {"checked", n(c_checked)}, {"different", n(c_different)}, {"changed_between_two_reads", n(c_meanwhile)}};
    if (n(c_different) != 0) {
        std::string text;
        for (u32 i = 0; i < 32; ++i) {
            const char c = static_cast<char>(last_different[i / 8].load() >> (i % 8 * 8));
            if (c == 0) {
                break;
            }
            text += c < 32 || c > 126 ? '?' : c;
        }
        j["last_different"] = {text, last_different[4].load(), last_different[5].load(), last_different[6].load(), last_different[7].load()};
    }
    return j;
}

} // namespace Core::NewEngine::Scripts
