// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Machine" (1048576): our own loop for the game's scripts. Written from the machine code of 0x024a8e80.
//
// The game's loop reads its place, the function's registers and constants from its stack frame again for every command, writes them back, and jumps from one spot for all commands. The loop here does not.
//
// How it takes over exactly:
//   - ours are only the usual ways of the usual commands (a field that is there, two numbers, a script function with a fixed list of arguments ...);
//   - everything else, each command for itself, is done by the game's own code: a copy of its loop (30 KB) whose head does not fetch the next command but comes back here. So errors, the machine's
//     rewriting of its commands, garbage steps, varargs, metamethods in functions are the game's;
//   - what lies in memory between two commands is what the game's loop would have left there; only its statistics of the clock (ScriptGlobals::profile_level and the fields behind it, a page nobody opens) are not kept;
//   - who may ask which command runs (an error's text, a function of the game) finds it: it is written down before every call out of here.
// What is not a plain run of commands:
//   - a debugger or the profiler (ScriptGlobals::debug_hook, profiler): looked at when the loop is entered; then the game's loop runs, as with the part off. One attached in the middle of a script is
//     noticed at the next call into the machine. The game's other two loops (0x024b07f0, 0x024b6a10, for hooks) are not touched.
//   - a coroutine has a state of its own, and going on with it enters the loop again. When it rests, the function of the game that says so returns a negative number: the loop leaves with it, as
//     the game's does; its place is in its call record, not in our frame, so either loop can go on with it.
//   - an error inside a function of the game (or in the copy) jumps to whoever wants to catch it and never comes back: our frame is just dropped. It holds nothing to give back (no lock, no memory).
//
// Not on a processor without BMI1 (Intel before 2013): there src/isa_rewrite.c has put jumps in the place of the loop's BEXTR instructions. A copy would take them along with distances that
// are wrong for it, and they come back into the game's loop, not into the copy. The part stays off then and the game's loop runs; the rest of the new engine does not mind.
//
// A command: bits 0-7 A, 8-16 C (bit 16: a constant), 17-24 B (bit 25, the lowest of the command's number, in the "BK" forms: a constant), 25-31 which. A value: type (32 bits, the low four count), then
// 64 bits. The records of the machine (state, global part, table, function, call record) are in arico/binding/script.h.

#include "arico/systems/new_engine/script_machine.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <memory>
#include <string_view>
#include <type_traits>
#include <vector>

#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "arico/binding/cpu_patches.h"
#include "arico/binding/game_constants.h"
#include "arico/binding/game_function_tables.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/game_variables.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/script.h"
#include "arico/binding/script_clock_reads.h"
#include "base/log.h"

namespace Core::NewEngine::Machine {
namespace {
using namespace Core::NativeGuest;
namespace At = Core::Binding::At;
using Core::Binding::ScriptCallRecord, Core::Binding::ScriptClosure, Core::Binding::ScriptEntry, Core::Binding::ScriptGameFunction, Core::Binding::ScriptGlobals,
    Core::Binding::ScriptString, Core::Binding::ScriptTable, Core::Binding::ScriptUpvalue, Core::Binding::ScriptValue, Core::Binding::ScriptVm, Core::Binding::ScriptVmHead;

constexpr u64 Loop = At::ScriptExecute, LoopBytes = 0x7970, Head = At::ScriptExecuteHead, Fetch = At::ScriptExecuteFetch, TableOfCommands = At::ScriptExecuteCommandTable,
              TableAddress = At::ScriptExecuteTableDistance;
constexpr u32 Commands = 92, Kinds = 128;
constexpr u16 Places[] = {
#include "arico/systems/new_engine/script_machine_places.inc"
};
constexpr const char* Names[Commands] = {
    "GETFIELD", "TEST", "CALL_I", "CALL_C", "EQ", "EQ_BK", "GETGLOBAL", "MOVE", "SELF", "RETURN", "GETTABLE_S", "GETTABLE_N", "GETTABLE", "LOADBOOL", "TFORLOOP", "SETFIELD", "SETTABLE_S", "SETTABLE_S_BK",
    "SETTABLE_N", "SETTABLE_N_BK", "SETTABLE", "SETTABLE_BK", "TAILCALL_I", "TAILCALL_C", "TAILCALL_M", "LOADK", "LOADNIL", "SETGLOBAL", "JMP", "CALL_M", "CALL", "II", "INI", "IS", "IIL", "INIL", "ISL",
    "TAILCALL", "GETUPVAL", "SETUPVAL", "ADD", "ADD_BK", "SUB", "SUB_BK", "MUL", "MUL_BK", "DIV", "DIV_BK", "MOD", "MOD_BK", "POW", "POW_BK", "NEWTABLE", "UNM", "NOT", "LEN", "LT", "LT_BK", "LE", "LE_BK",
    "CONCAT", "TESTSET", "FORPREP", "FORLOOP", "SETLIST", "CLOSE", "CLOSURE", "VARARG", "TAILCALL_I_R1", "CALL_I_R1", "SETUPVAL_R1", "TEST_R1", "NOT_R1", "GETFIELD_R1", "SETFIELD_R1", "NEWSTRUCT", "DATA",
    "SETSLOTN", "SETSLOTI", "SETSLOT", "SETSLOTS", "SETSLOTMT", "CHECKTYPE", "CHECKTYPES", "GETSLOT", "GETSLOTMT", "SELFSLOT", "SELFSLOTMT", "GETFIELD_MM", "CHECKTYPE_D", "GETSLOT_D", "GETGLOBAL_MEM"};

enum Type : u32 { Nil = 0, Bool = 1, Number = 3, String = 4, Table = 5, Struct = 12, ScriptFunction = 9, GameFunction = 10 };
struct Value {
    u32 type, rest;
    u64 v;
};
static_assert(sizeof(Value) == 16);
struct Two {
    u64 type, v;
};
struct Record {
    Value* base;
    const u32* pc;
    s16 a, further;
    s32 results;
};
static_assert(sizeof(Record) == 0x18);

/// What goes in and out of the copy for one command
struct One {
    u64 state;
    const u32* pc;
    u64 depth;
    u64 args_end, tail_end;     ///< where the arguments of the next call end when the command before it said so, else 0
    u64 last_type, last_value; ///< the value the command before took hold of ("R1" commands do not fetch it again)
    u32 running;                ///< came back at the next command. 0: the function the loop was called for is over
};
using OneFn = u64(PS4_SYSV_ABI*)(One*);
using LoopFn = u64(PS4_SYSV_ABI*)(u64 state, const u32* pc, s32 depth);
using FieldFn = Two(PS4_SYSV_ABI*)(u64 state, u64 type, u64 object, u64 key_type, u64 key, const u32* pc, u64 hops);
using GameFn = s32(PS4_SYSV_ABI*)(u64 state);
using SetTextFn = void(PS4_SYSV_ABI*)(u64 table, u64 state, u64 key, const Value* what);
using SetTextClassFn = void(PS4_SYSV_ABI*)(u64 state, u64 type, u64 table, u64 key, const Value* what, const u32* pc);
using LengthFn = u32(PS4_SYSV_ABI*)(u64 table);
using NextFn = Two(PS4_SYSV_ABI*)(u64 table, Value* key); ///< the value behind `key`; `key` becomes its key

std::atomic<OneFn> one{nullptr};
LoopFn game_loop = nullptr;
/// Functions of the game our commands call themselves and that may be called once only (the check compares these calls)
enum Asked : u32 { FieldOfClass, FieldOfObject, SetText, SetTextClass, Askeds };
struct Place {
    u64 address;
    u32 narrow; ///< which of the arguments are 32 bits
};
constexpr Place AskedPlaces[Askeds] = {{At::ScriptFieldOfClass, 1 << 1 | 1 << 3 | 1 << 6}, {At::ScriptFieldOfObject, 1 << 1 | 1 << 3 | 1 << 6}, {At::ScriptSetText, 0}, {At::ScriptSetTextClass, 1 << 1}};
std::array<u64, Askeds> asked{};                    ///< the functions
std::array<std::atomic<u64>, Askeds> asked_by_copy; ///< where the copy goes for them: there, or the check's way there
LengthFn table_length = nullptr;
NextFn table_next = nullptr;
u64 next_of_list = 0, next_of_table = 0, references = 0;

std::atomic<bool> on{false}, failed{false};
std::atomic<u32> mode{0}; ///< 1 count, 2 check
std::array<u64, Kinds> c_ours{}, c_copy{}; ///< (one thread at a time: the scripts' lock)
std::array<std::array<u32, 256>, Kinds> c_why{}; ///< (counting) left to the copy, by the kinds of the values in A and in B (TFORLOOP: in A and A + 1)
u64 c_checked = 0, c_different = 0, c_runs = 0, c_game_runs = 0, c_calls = 0, c_behind = 0, c_not_behind = 0;
std::array<u64, 6> first_different{};

// ---- the copy of the game's loop ----
/// BMI1 is there, and the game's loop still has its own BMI1 instructions (TLG_ISA_REWRITE replaces them on a processor that has it, as a test)
bool LoopCanBeCopied() {
    constexpr u8 Vex = 0xc4; // (how a BEXTR begins; a replaced one is a jump)
    return __builtin_cpu_supports("bmi") != 0 && R<u8>(Global(At::ScriptExecuteFirstUnpack)) == Vex;
}
bool MakeCopy() {
    const u64 from = Global(Loop);
    std::vector<u8> code(LoopBytes);
    std::memcpy(code.data(), reinterpret_cast<const void*>(from), LoopBytes);
    const u64 guard = R<u64>(Global(At::FinishReturnValue));
    OneFn entry = nullptr;
    const bool made = EmitInTrampolineArea(reinterpret_cast<const void*>(from), [&](Xbyak::CodeGenerator& c) {
        using namespace Xbyak::util;
        // (the check looks at these calls)
        std::array<const u8*, Askeds> ways;
        for (u32 i = 0; i < Askeds; ++i) {
            ways[i] = c.getCurr();
            c.mov(rax, reinterpret_cast<u64>(&asked_by_copy[i]));
            c.jmp(ptr[rax]);
        }
        c.align(64);
        u8* const copy = const_cast<u8*>(c.getCurr());
        for (const u16 place : Places) {
            s32 distance;
            std::memcpy(&distance, &code[place], 4);
            s64 there = distance + static_cast<s64>(from) - static_cast<s64>(reinterpret_cast<u64>(copy));
            for (u32 i = 0; i < Askeds; ++i) {
                if (code[place - 1] == 0xe8 && from + place + sizeof(distance) + distance == asked[i]) {
                    there = static_cast<s64>(reinterpret_cast<u64>(ways[i])) - static_cast<s64>(reinterpret_cast<u64>(copy) + place + sizeof(distance));
                    break;
                }
            }
            distance = static_cast<s32>(there);
            if (distance != there) {
                return false;
            }
            std::memcpy(&code[place], &distance, 4);
        }
        for (const u32 clock : At::ScriptStatisticClockReads) { // read for a statistics page nobody opens (see scripts.cpp)
            if (clock >= Loop && clock < Loop + LoopBytes) {
                code[clock - Loop] = 0x66, code[clock - Loop + 1] = 0x90;
            }
        }
        // its table of jumps, behind the code: distances from the table itself
        const u32 table = LoopBytes;
        const s32 to_table = static_cast<s32>(table - (TableAddress - Loop + 4));
        std::memcpy(&code[TableAddress - Loop], &to_table, 4);
        for (u32 i = 0; i < Commands; ++i) {
            const u32 handler = static_cast<u32>(TableOfCommands + static_cast<s64>(R<s32>(Global(TableOfCommands) + 4ull * i)) - Loop);
            if (handler >= LoopBytes) {
                return false;
            }
            const s32 distance = static_cast<s32>(handler) - static_cast<s32>(table);
            code.insert(code.end(), reinterpret_cast<const u8*>(&distance), reinterpret_cast<const u8*>(&distance) + 4);
        }
        const u32 leave = static_cast<u32>(code.size()); // the head: out
        const s32 out = static_cast<s32>(leave - (Head - Loop + 5));
        code[Head - Loop] = 0xe9;
        std::memcpy(&code[Head - Loop + 1], &out, 4);
        c.db(code.data(), code.size());
        // out: the frame of the loop as it stands, back to the caller
        c.mov(rdi, ptr[rbp + 0x10]);
        c.mov(rax, ptr[rbp - 0x80]);
        c.mov(ptr[rdi + offsetof(One, pc)], rax);
        c.movsxd(rax, dword[rbp - 0xec]);
        c.mov(ptr[rdi + offsetof(One, depth)], rax);
        c.mov(rax, ptr[rbp - 0xd8]);
        c.mov(ptr[rdi + offsetof(One, args_end)], rax);
        c.mov(rax, ptr[rbp - 0xe0]);
        c.mov(ptr[rdi + offsetof(One, tail_end)], rax);
        c.mov(rax, ptr[rbp - 0xa8]);
        c.mov(ptr[rdi + offsetof(One, last_type)], rax);
        c.mov(rax, ptr[rbp - 0xb8]);
        c.mov(ptr[rdi + offsetof(One, last_value)], rax);
        c.mov(dword[rdi + offsetof(One, running)], 1);
        c.add(rsp, 0x128);
        c.pop(rbx), c.pop(r12), c.pop(r13), c.pop(r14), c.pop(r15), c.pop(rbp);
        c.ret();
        c.align(16);
        // in: the loop's own frame, filled as at the head, then its fetch
        Xbyak::Label frame;
        entry = reinterpret_cast<OneFn>(const_cast<u8*>(c.getCurr()));
        c.push(rdi);
        c.mov(dword[rdi + offsetof(One, running)], 0);
        c.call(frame);
        c.pop(rdi);
        c.ret();
        c.L(frame);
        c.push(rbp);
        c.mov(rbp, rsp);
        c.push(r15), c.push(r14), c.push(r13), c.push(r12), c.push(rbx);
        c.sub(rsp, 0x128);
        c.mov(rax, guard);
        c.mov(rax, ptr[rax]);
        c.mov(ptr[rbp - 0x30], rax);
        c.mov(r11, ptr[rdi + offsetof(One, state)]);
        c.mov(ptr[rbp - 0xb0], r11);
        c.lea(rax, ptr[r11 + offsetof(ScriptVm, calls_memory)]);
        c.mov(ptr[rbp - 0xe8], rax);
        c.mov(rax, ptr[rdi + offsetof(One, depth)]);
        c.mov(dword[rbp - 0xec], eax);
        c.mov(rax, ptr[rdi + offsetof(One, args_end)]);
        c.mov(ptr[rbp - 0xd8], rax);
        c.mov(rax, ptr[rdi + offsetof(One, tail_end)]);
        c.mov(ptr[rbp - 0xe0], rax);
        c.mov(rax, ptr[rdi + offsetof(One, last_type)]);
        c.mov(ptr[rbp - 0xa8], rax);
        c.mov(rax, ptr[rdi + offsetof(One, last_value)]);
        c.mov(ptr[rbp - 0xb8], rax);
        c.mov(r8, ptr[r11 + offsetof(ScriptVm, stack_base)]);
        c.mov(ptr[rbp - 0x68], r8);
        c.mov(rax, ptr[r8 - (sizeof(ScriptValue) - offsetof(ScriptValue, value))]); // (the running function: the value below the registers)
        c.mov(ptr[rbp - 0x98], rax);
        c.mov(rax, ptr[rax + offsetof(ScriptClosure, constants)]);
        c.mov(ptr[rbp - 0xa0], rax);
        c.mov(r13, ptr[rdi + offsetof(One, pc)]);
        c.xor_(r15d, r15d);
        c.xor_(r12d, r12d);
        c.xor_(r10d, r10d);
        c.mov(ptr[rbp - 0x90], r12);
        c.jmp(copy + (Fetch - Loop), Xbyak::CodeGenerator::T_NEAR);
        return true;
    });
    if (!made) {
        return false;
    }
    one.store(entry, std::memory_order_release);
    return true;
}

// ---- our loop ----
#define USUAL(x) __builtin_expect(!!(x), 1)
#define MACHINE __attribute__((target("avx,bmi")))
#define MACHINE_INLINE __attribute__((always_inline, target("avx,bmi"))) inline

MACHINE_INLINE u32 Is(u32 type) {
    return type & 15;
}
MACHINE_INLINE float Float(const Value* v) {
    return std::bit_cast<float>(static_cast<u32>(v->v));
}
MACHINE_INLINE void Put(Value* to, u32 type, u64 v) {
    to->type = type, to->v = v;
}
MACHINE_INLINE void PutNumber(Value* to, float x) { ///< (the upper half of the value stays, as in the game's loop)
    std::memcpy(&to->v, &x, 4), to->type = Number;
}
MACHINE_INLINE void PutBool(Value* to, u32 x) {
    std::memcpy(&to->v, &x, 4), to->type = Bool;
}
MACHINE_INLINE void Copy(Value* to, const Value* from) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(to), _mm_loadu_si128(reinterpret_cast<const __m128i*>(from)));
}
MACHINE_INLINE void Look(u64 at) {
    _mm_prefetch(reinterpret_cast<const char*>(at), _MM_HINT_T0);
}
/// A value read from a table: the commands to come look into it, so its memory is asked for now (a table's head; a function's commands and constants)
MACHINE_INLINE void Got(Value* to, u32 type, u64 v) {
    if (Is(type) == Table) {
        Look(v);
    } else if (Is(type) == ScriptFunction) {
        Look(R<u64>(v + offsetof(ScriptClosure, code))), Look(R<u64>(v + offsetof(ScriptClosure, constants)));
    }
    Put(to, type, v);
}
/// The entry of a key in a table's named part; 0: none
MACHINE_INLINE u64 Find(u64 table, u32 type, u64 key) {
    const u64 first = R<u64>(table + offsetof(ScriptTable, entries));
    if (!USUAL(first != 0)) {
        return 0;
    }
    u64 at = first + (((key >> 5 ^ key >> 8 ^ key) & R<u32>(table + offsetof(ScriptTable, mask))) * sizeof(ScriptEntry));
    while (!USUAL(R<u64>(at + offsetof(ScriptEntry, key.value)) == key && Is(R<u32>(at) ^ type) == 0)) {
        at = R<u64>(first - sizeof(u64) - ((at - first) >> 2));
        if (at == 0) {
            return 0;
        }
    }
    return at;
}
/// While the garbage walk marks (ScriptGlobals::garbage_state = 1) it has to be told what comes into a container it has seen: the game's work. True: nothing to tell
MACHINE_INLINE bool Quiet(u64 global, u64 container, const Value* what) {
    if (USUAL(R<u32>(global + offsetof(ScriptGlobals, garbage_state)) != 1) || (R<u8>(container) & 1) == 0) {
        return true;
    }
    const u32 type = Is(what->type); // (kinds 4 to 10 and 12 are objects; a text with the highest bit of length_and_mark stays for ever)
    return (0x17f0 >> type & 1) == 0 || (type == String && R<s64>(what->v + offsetof(ScriptString, length_and_mark)) < 0) || (R<u64>(what->v) & 1) != 0;
}
/// The same for an entry that is there but empty: its key counts as new
MACHINE_INLINE bool QuietEmpty(u64 global, u64 container) {
    return R<u32>(global + offsetof(ScriptGlobals, garbage_state)) != 1 || (R<u8>(container) & 1) == 0;
}
/// The entry of a whole number in a table's named part; 0: none
MACHINE_INLINE u64 FindNumber(u64 table, u32 n, float x) {
    const u64 first = R<u64>(table + offsetof(ScriptTable, entries));
    if (first == 0) {
        return 0;
    }
    for (u64 at = first + (static_cast<u64>(n & R<u32>(table + offsetof(ScriptTable, mask))) * sizeof(ScriptEntry));;) {
        if (Is(R<u32>(at)) == Number && !(R<float>(at + offsetof(ScriptEntry, key.value)) < x) && !(R<float>(at + offsetof(ScriptEntry, key.value)) > x)) {
            return at;
        }
        at = R<u64>(first - sizeof(u64) - ((at - first) >> 2));
        if (at == 0) {
            return 0;
        }
    }
}
/// A new value for an entry that is there (0x01e85760): the table's stamp goes on too
MACHINE_INLINE void SetEntry(u64 table, u64 at, const Value* what) {
    W<u32>(at + offsetof(ScriptEntry, value), what->type), W<u64>(at + offsetof(ScriptEntry, value.value), what->v);
    const u32 stamp = R<u32>(table + offsetof(ScriptTable, stamp));
    W<u32>(table + offsetof(ScriptTable, stamp), (stamp >> 1 & 0x7ffffff0) | (stamp >> 6 ^ stamp >> 4) << 31);
}
/// A field the table does not have, looked for in its class, the class's class and so on (0x01e9c780, 0x01e9c900), as long as those are plain tables. False: the game's function has to do it
MACHINE_INLINE bool FromClass(u64 global, u64 table, u32 type, u64 key, Two& found, u32 hops = 0) {
    const u32 index_type = R<u32>(global + offsetof(ScriptGlobals, index_name));
    const u64 index = R<u64>(global + offsetof(ScriptGlobals, index_name.value));
    for (; hops < 0x20; ++hops) {
        const u64 meta = R<u64>(table + offsetof(ScriptTable, metatable));
        if (meta == 0) {
            found = {0, 0};
            return true;
        }
        if ((meta & 1) != 0) {
            return false;
        }
        const u64 in = Find(meta, index_type, index);
        if (in == 0 || Is(R<u32>(in + offsetof(ScriptEntry, value))) == Nil) {
            found = {0, 0};
            return true;
        }
        if (Is(R<u32>(in + offsetof(ScriptEntry, value))) != Table) {
            return false;
        }
        table = R<u64>(in + offsetof(ScriptEntry, value.value));
        if (const u64 at = Find(table, type, key); at != 0 && Is(R<u32>(at + offsetof(ScriptEntry, value))) != Nil) {
            found = {R<u32>(at + offsetof(ScriptEntry, value)), R<u64>(at + offsetof(ScriptEntry, value.value))};
            return true;
        }
    }
    return false;
}

enum class How : u32 { Fast, Count, Check };
struct Level;
using Arguments = std::array<u64, 7>;
/// How::Check: one command of ours, for the check below
struct Stop {
    const u32* pc;
    s64 depth;
    u64 result;
    enum What : u32 { Done, Over, NotOurs, Asks } what; ///< Asks: stands where it calls the game (a function of the game, a field of an object): that is done once only, by the game's code
    Level* level;
    bool answers; ///< second round: that call is over, its answer and the memory behind it are known
    bool answered;
    /// False: stop here
    bool Ask(u64 function, const Arguments& arguments, Two& answer);
};

// Each command is a function of its own that ends in a jump to the next one, with the loop's whole state in registers (the first four in those a call into the game leaves alone).
#if __has_attribute(preserve_none) && __has_cpp_attribute(clang::musttail)
#define TAIL [[clang::musttail]]
#define WAY __attribute__((preserve_none))
constexpr bool Built = true;
#else // (the part cannot be switched on then)
#define TAIL
#define WAY
constexpr bool Built = false;
#endif
#define MACHINE_WAY WAY MACHINE static
#define MACHINE_STATE u64 L, const u32 *pc, Value *base, const Value *constants, s64 depth, u32 i
struct Step {
    u64(WAY* go)(MACHINE_STATE);
};
thread_local Stop* stop = nullptr; ///< How::Check

#define A (i & 0xff)
#define B (i >> 17 & 0xff)
#define C (i >> 8 & 0xff)
#define WIDE(command) static_cast<s64>((command) >> 8 & 0x1ffff)
#define VALUE_B ((i >> 25 & 1) != 0 ? constants + B : base + B)
#define VALUE_C ((i >> 16 & 1) != 0 ? constants + C : base + C)
#define TO(way) TAIL return way(L, pc, base, constants, depth, i)
#define NEXT                                                                                                                                                                                      \
    do {                                                                                                                                                                                          \
        if constexpr (how == How::Check) {                                                                                                                                                        \
            stop->what = Stop::Done, stop->pc = pc, stop->depth = depth;                                                                                                                          \
            return 0;                                                                                                                                                                             \
        } else {                                                                                                                                                                                  \
            i = *pc++;                                                                                                                                                                            \
            if constexpr (how == How::Count) {                                                                                                                                                    \
                ++c_ours[i >> 25];                                                                                                                                                                \
            }                                                                                                                                                                                     \
            TAIL return table[i >> 25].go(L, pc, base, constants, depth, i);                                                                                              \
        }                                                                                                                                                                                         \
    } while (0)
#define MARK W<const u32*>(L + offsetof(ScriptVm, command_at), pc - 1) // (which command runs: whoever is called may ask)
// The check's second round: what the table pointed to may be gone since the call
#define AFTER_CALL (how == How::Check && stop->answers)
// A text as the key (0x01e85760, 0x01e9f080): the entry is there, or the game's function makes it
#define SETTEXT(in, key, what, ask)                                                                                                                                                               \
    do {                                                                                                                                                                                          \
        if (const u64 at = Is(in.type) == Table && R<u32>(in.v + offsetof(ScriptTable, mask)) != 0xffffffffu && !AFTER_CALL ? Find(in.v, String, key) : 0;                                                               \
            USUAL(at != 0 && (Is(R<u32>(at + offsetof(ScriptEntry, value))) != Nil || (R<u64>(in.v + offsetof(ScriptTable, metatable)) == 0 && QuietEmpty(G, in.v))) && Quiet(G, in.v, what))) {                                                      \
            SetEntry(in.v, at, what);                                                                                                                                                             \
            NEXT;                                                                                                                                                                                 \
        }                                                                                                                                                                                         \
        TO(ask);                                                                                                                                                                                  \
    } while (0)
#define ASKSETTEXT(in, key, what)                                                                                                                                                                 \
    do {                                                                                                                                                                                          \
        if (Is(in.type) == Struct) {                                                                                                                                                              \
            TO(copy);                                                                                                                                                                             \
        }                                                                                                                                                                                         \
        const bool plain = Is(in.type) == Table && R<u64>(in.v + offsetof(ScriptTable, metatable)) == 0;                                                                                                                      \
        MARK;                                                                                                                                                                                     \
        if constexpr (how == How::Check) {                                                                                                                                                        \
            if (!(plain ? stop->Ask(asked[SetText], {in.v, L, key, reinterpret_cast<u64>(what)}, found)                                                                                           \
                        : stop->Ask(asked[SetTextClass], {L, in.type, in.v, key, reinterpret_cast<u64>(what), reinterpret_cast<u64>(pc)}, found))) {                                              \
                return 0;                                                                                                                                                                         \
            }                                                                                                                                                                                     \
        } else if (plain) {                                                                                                                                                                       \
            reinterpret_cast<SetTextFn>(asked[SetText])(in.v, L, key, what);                                                                                                                      \
        } else {                                                                                                                                                                                  \
            reinterpret_cast<SetTextClassFn>(asked[SetTextClass])(L, in.type, in.v, key, what, pc);                                                                                               \
        }                                                                                                                                                                                         \
        base = R<Value*>(L + offsetof(ScriptVm, stack_base));                                                                                                                                                               \
        NEXT;                                                                                                                                                                                     \
    } while (0)
#define JUMP_IF(x) pc += (x) ? WIDE(*pc) - 0xfffe : 1
#define FIELD(function, object, key_type, key)                                                                                                                                                    \
    do {                                                                                                                                                                                          \
        if constexpr (how == How::Check) {                                                                                                                                                        \
            if (!stop->Ask(asked[function], {L, (object).type, (object).v, key_type, key, reinterpret_cast<u64>(pc), 0x20}, found)) {                                                       \
                return 0;                                                                                                                                                                         \
            }                                                                                                                                                                                     \
        } else {                                                                                                                                                                                  \
            found = reinterpret_cast<FieldFn>(asked[function])(L, (object).type, (object).v, key_type, key, pc, 0x20);                                                                            \
        }                                                                                                                                                                                         \
    } while (0)


/// How::Check: one command, then out with where it stands
template <How how>
struct Ways {
MACHINE_WAY u64 move(MACHINE_STATE) {
    const Value from = base[B];
    Put(base + A, from.type, from.v);
    NEXT;
}
MACHINE_WAY u64 loadk(MACHINE_STATE) {
    Copy(base + A, constants + WIDE(i));
    NEXT;
}
MACHINE_WAY u64 loadnil(MACHINE_STATE) {
    for (Value *to = base + A, *last = base + B; to <= last; ++to) {
        to->type = Nil;
    }
    NEXT;
}
MACHINE_WAY u64 loadbool(MACHINE_STATE) {
    PutBool(base + A, B);
    pc += C;
    NEXT;
}
MACHINE_WAY u64 jump(MACHINE_STATE) {
    pc += WIDE(i) - 0xffff;
    NEXT;
}
MACHINE_WAY u64 getupvalue(MACHINE_STATE) {
    const u64 function = base[-1].v;
    Copy(base + A, R<const Value*>(R<u64>(function + offsetof(ScriptClosure, upvalues) + 8ull * B) + offsetof(ScriptUpvalue, value)));
    NEXT;
}
MACHINE_WAY u64 getglobal_mem(MACHINE_STATE) {
    const u64 function = base[-1].v;
    Two found; // (the table's stamp has not changed: the value is the one kept among the constants)
    const Value* const kept = constants + WIDE(*pc);
    const u64 globals = R<u64>(function + offsetof(ScriptClosure, globals));
    if (!USUAL(kept->type == R<u32>(globals + offsetof(ScriptTable, stamp)) && kept->v == globals)) {
        TO(getglobal);
    }
    Got(base + A, kept[1].type, kept[1].v);
    ++pc;
    NEXT;
}
MACHINE_WAY u64 getglobal(MACHINE_STATE) {
    const u64 function = base[-1].v;
    Two found; // (keeps the value and the table's stamp for the command above)
    const u64 globals = R<u64>(function + offsetof(ScriptClosure, globals));
    const Value* const key = constants + WIDE(i);
    if (const u64 at = Find(globals, key->type, key->v); USUAL(at != 0 && Is(R<u32>(at + offsetof(ScriptEntry, value))) != Nil)) {
        Value* const kept = const_cast<Value*>(constants) + WIDE(*pc);
        const u32 type = R<u32>(at + offsetof(ScriptEntry, value));
        const u64 value = R<u64>(at + offsetof(ScriptEntry, value.value));
        Put(kept, R<u32>(globals + offsetof(ScriptTable, stamp)), globals), Put(kept + 1, type, value);
        Got(base + A, type, value);
        ++pc;
        NEXT;
    }
    TO(getglobal_class);
}
MACHINE_WAY u64 getglobal_class(MACHINE_STATE) {
    Two found;
    const u64 G = R<u64>(L + offsetof(ScriptVm, globals_record)), globals = R<u64>(base[-1].v + offsetof(ScriptClosure, globals));
    const Value* const key = constants + WIDE(i);
    Value* const kept = const_cast<Value*>(constants) + WIDE(*pc);
    // a file's own table: the names of all stand in the table its class leads to. Nothing is kept
    const u64 meta = R<u64>(globals + offsetof(ScriptTable, metatable));
    if (meta != 0) {
        if ((meta & 1) != 0) {
            TO(copy);
        }
        const u64 in = Find(meta, R<u32>(G + offsetof(ScriptGlobals, index_name)), R<u64>(G + offsetof(ScriptGlobals, index_name.value)));
        if (in != 0 && Is(R<u32>(in + offsetof(ScriptEntry, value))) != Nil) {
            if (Is(R<u32>(in + offsetof(ScriptEntry, value))) != Table) {
                TO(copy);
            }
            const u64 all = R<u64>(in + offsetof(ScriptEntry, value.value));
            if (const u64 at = Find(all, key->type, key->v); USUAL(at != 0 && Is(R<u32>(at + offsetof(ScriptEntry, value))) != Nil)) {
                found = {R<u32>(at + offsetof(ScriptEntry, value)), R<u64>(at + offsetof(ScriptEntry, value.value))};
            } else if (!FromClass(G, all, key->type, key->v, found, 1)) {
                TO(copy);
            }
            kept->v = 0;
            Got(base + A, static_cast<u32>(found.type), found.v);
            ++pc;
            NEXT;
        }
    }
    kept->v = 0, base[A].type = Nil;
    ++pc;
    NEXT;
}
// (the rare half of a way is a function for itself: so the usual half needs no stack)
MACHINE_WAY u64 getfield(MACHINE_STATE) {
    const Value from = base[B];
    if (USUAL(Is(from.type) == Table)) {
        const Value* const key = constants + C;
        if (const u64 at = Find(from.v, key->type, key->v); USUAL(at != 0 && Is(R<u32>(at + offsetof(ScriptEntry, value))) != Nil)) {
            Got(base + A, R<u32>(at + offsetof(ScriptEntry, value)), R<u64>(at + offsetof(ScriptEntry, value.value)));
            pc += 2;
            NEXT;
        }
    }
    TO(getfield_class);
}
MACHINE_WAY u64 getfield_class(MACHINE_STATE) {
    Two found;
    const Value from = base[B];
    const Value* const key = constants + C;
    if (USUAL(Is(from.type) == Table && FromClass(R<u64>(L + offsetof(ScriptVm, globals_record)), from.v, key->type, key->v, found))) {
        Got(base + A, static_cast<u32>(found.type), found.v);
        pc += 2;
        NEXT;
    }
    TO(getfield_ask);
}
MACHINE_WAY u64 getfield_ask(MACHINE_STATE) {
    Two found;
    const Value from = base[B];
    const Value* const key = constants + C;
    if (Is(from.type) == Struct) {
        TO(copy);
    }
    MARK;
    FIELD(Is(from.type) == Table ? FieldOfClass : FieldOfObject, from, key->type, key->v);
    base = R<Value*>(L + offsetof(ScriptVm, stack_base));
    Put(base + A, static_cast<u32>(found.type), found.v);
    pc += 2;
    NEXT;
}
MACHINE_WAY u64 self(MACHINE_STATE) {
    const Value from = base[B];
    if (USUAL(Is(from.type) == Table)) {
        const Value* const key = VALUE_C;
        if (const u64 at = Find(from.v, key->type, key->v); at != 0 && Is(R<u32>(at + offsetof(ScriptEntry, value))) != Nil) {
            Put(base + A + 1, from.type, from.v);
            Got(base + A, R<u32>(at + offsetof(ScriptEntry, value)), R<u64>(at + offsetof(ScriptEntry, value.value)));
            NEXT;
        }
    }
    TO(self_class);
}
MACHINE_WAY u64 self_class(MACHINE_STATE) {
    Two found;
    const Value from = base[B];
    const Value* const key = VALUE_C;
    if (USUAL(Is(from.type) == Table && FromClass(R<u64>(L + offsetof(ScriptVm, globals_record)), from.v, key->type, key->v, found))) {
        Put(base + A + 1, from.type, from.v);
        Got(base + A, static_cast<u32>(found.type), found.v);
        NEXT;
    }
    TO(self_ask);
}
MACHINE_WAY u64 self_ask(MACHINE_STATE) {
    Two found;
    const Value from = base[B], key = *(VALUE_C);
    if (Is(from.type) == Struct) {
        TO(copy);
    }
    Put(base + A + 1, from.type, from.v);
    MARK;
    FIELD(Is(from.type) == Table ? FieldOfClass : FieldOfObject, from, key.type, key.v);
    base = R<Value*>(L + offsetof(ScriptVm, stack_base));
    Put(base + A, static_cast<u32>(found.type), found.v);
    NEXT;
}
MACHINE_WAY u64 gettable_s(MACHINE_STATE) {
    const Value from = base[B];
    const Value* const key = VALUE_C;
    if (USUAL(Is(key->type) == String && Is(from.type) == Table)) {
        if (const u64 at = Find(from.v, key->type, key->v); USUAL(at != 0 && Is(R<u32>(at + offsetof(ScriptEntry, value))) != Nil)) {
            Got(base + A, R<u32>(at + offsetof(ScriptEntry, value)), R<u64>(at + offsetof(ScriptEntry, value.value)));
            pc += 2;
            NEXT;
        }
        TO(gettable_s_class);
    }
    TO(copy);
}
MACHINE_WAY u64 gettable_s_class(MACHINE_STATE) {
    Two found;
    const Value* const key = VALUE_C;
    if (USUAL(FromClass(R<u64>(L + offsetof(ScriptVm, globals_record)), base[B].v, key->type, key->v, found))) {
        Got(base + A, static_cast<u32>(found.type), found.v);
        pc += 2;
        NEXT;
    }
    TO(copy);
}
MACHINE_WAY u64 gettable_n(MACHINE_STATE) {
    const Value from = base[B];
    const Value* const key = VALUE_C;
    if (!USUAL(Is(key->type) == Number && Is(from.type) == Table)) {
        TO(copy);
    }
    const float x = Float(key);
    const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(x)));
    const Value* got;
    if (const Value* const list = R<const Value*>(from.v + offsetof(ScriptTable, list)); USUAL(list != nullptr && static_cast<float>(static_cast<s32>(n)) == x && n - 1 < R<u32>(from.v + offsetof(ScriptTable, list_length)))) {
        got = list + (n - 1);
    } else {
        const u64 at = FindNumber(from.v, n, x);
        got = at != 0 ? reinterpret_cast<const Value*>(at + offsetof(ScriptEntry, value)) : nullptr;
    }
    if (USUAL(got != nullptr && Is(got->type) != Nil)) {
        Got(base + A, got->type, got->v);
    } else if (R<u64>(from.v + offsetof(ScriptTable, metatable)) == 0) {
        Put(base + A, Nil, 0);
    } else {
        TO(copy);
    }
    pc += 2;
    NEXT;
}
MACHINE_WAY u64 setfield(MACHINE_STATE) {
    const u64 G = R<u64>(L + offsetof(ScriptVm, globals_record));
    const Value in = base[A];
    const Value *const key = constants + B, *const what = VALUE_C;
    SETTEXT(in, key->v, what, setfield_ask);
}
MACHINE_WAY u64 setfield_ask(MACHINE_STATE) {
    Two found;
    const Value in = base[A];
    const Value *const key = constants + B, *const what = VALUE_C;
    ASKSETTEXT(in, key->v, what);
}
MACHINE_WAY u64 settable_s(MACHINE_STATE) { // the same with a key from a register
    const u64 G = R<u64>(L + offsetof(ScriptVm, globals_record));
    const Value in = base[A];
    const Value *const key = VALUE_B, *const what = VALUE_C;
    if (!USUAL(Is(key->type) == String)) {
        TO(copy);
    }
    SETTEXT(in, key->v, what, settable_s_ask);
}
MACHINE_WAY u64 settable_s_ask(MACHINE_STATE) {
    Two found;
    const Value in = base[A];
    const Value *const key = VALUE_B, *const what = VALUE_C;
    ASKSETTEXT(in, key->v, what);
}
MACHINE_WAY u64 setglobal(MACHINE_STATE) {
    const u64 G = R<u64>(L + offsetof(ScriptVm, globals_record));
    const Value in{Table, 0, R<u64>(base[-1].v + offsetof(ScriptClosure, globals))};
    const Value* const what = base + A;
    SETTEXT(in, constants[WIDE(i)].v, what, setglobal_ask);
}
MACHINE_WAY u64 setglobal_ask(MACHINE_STATE) {
    Two found;
    const Value in{Table, 0, R<u64>(base[-1].v + offsetof(ScriptClosure, globals))};
    const Value* const what = base + A;
    ASKSETTEXT(in, constants[WIDE(i)].v, what);
}
MACHINE_WAY u64 settable_n(MACHINE_STATE) {
    const u64 G = R<u64>(L + offsetof(ScriptVm, globals_record));
    Two found; // a place inside the table's list (no new stamp). A list that starts with one certain text belongs to the game (its references): the game checks more there
    const Value in = base[A];
    const Value *const key = VALUE_B, *const what = VALUE_C;
    if (!USUAL(Is(in.type) == Table && Is(key->type) == Number && R<u64>(in.v + offsetof(ScriptTable, metatable)) == 0 && Quiet(G, in.v, what))) {
        TO(copy);
    }
    const float x = Float(key);
    const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(x)));
    Value* const list = R<Value*>(in.v + offsetof(ScriptTable, list));
    if (!USUAL(static_cast<s32>(n) > 0 && static_cast<float>(static_cast<s32>(n)) == x && n - 1 < R<u32>(in.v + offsetof(ScriptTable, list_length)) && list->v != references)) {
        TO(copy);
    }
    Put(list + (n - 1), what->type, what->v);
    NEXT;
}
MACHINE_WAY u64 setupvalue(MACHINE_STATE) {
    const u64 function = base[-1].v;
    const u64 G = R<u64>(L + offsetof(ScriptVm, globals_record));
    const Value v = base[A];
    const u64 captured = R<u64>(function + offsetof(ScriptClosure, upvalues) + 8ull * B);
    if (!USUAL(Quiet(G, captured, &v))) {
        TO(copy);
    }
    Put(R<Value*>(captured + offsetof(ScriptUpvalue, value)), v.type, v.v);
    NEXT;
}
MACHINE_WAY u64 length(MACHINE_STATE) {
    const Value v = base[B];
    if (!USUAL(Is(v.type) == Table)) {
        TO(copy);
    }
    PutNumber(base + A, static_cast<float>(static_cast<s64>(static_cast<u32>(table_length(v.v)))));
    NEXT;
}
MACHINE_WAY u64 tforloop(MACHINE_STATE) {
    Two found; // one step of ipairs inside the table's list (At::ScriptNextOfList) or of pairs (At::ScriptNextOfTable)
    Value* const f = base + A;
    if (!USUAL(C == 2 && Is(f->type) == GameFunction && Is(f[1].type) == Table)) {
        TO(copy);
    }
    const u64 step = R<u64>(f->v + offsetof(ScriptGameFunction, function));
    if (step == next_of_table) {
        const Two got = table_next(f[1].v, f + 2);
        if (Is(static_cast<u32>(got.type)) == Nil) {
            f[2].type = Nil;
        }
        Copy(f + 3, f + 2);
        Put(f + 4, static_cast<u32>(got.type), got.v);
        pc += Is(f[3].type) != Nil ? WIDE(*pc) - 0xfffe : 1;
        NEXT;
    }
    if (!USUAL(step == next_of_list)) {
        TO(copy);
    }
    const float x = Float(f + 2);
    const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(x)));
    Value got{Nil, 0, 0};
    if (USUAL(n < R<u32>(f[1].v + offsetof(ScriptTable, list_length)))) {
        const Value* const list = R<const Value*>(f[1].v + offsetof(ScriptTable, list));
        got = list[n];
        if (n + 2 < R<u32>(f[1].v + offsetof(ScriptTable, list_length)) && Is(list[n + 2].type) == Table) { // (the one after the next)
            Look(list[n + 2].v);
        }
    } else if (const u64 at = FindNumber(f[1].v, n + 1, static_cast<float>(static_cast<s32>(n + 1))); at != 0) {
        got = *reinterpret_cast<const Value*>(at + offsetof(ScriptEntry, value));
    }
    Got(f + 4, got.type, got.v);
    if (Is(got.type) != Nil) {
        const float next = x + 1.0f;
        std::memcpy(&f[2].v, &next, 4);
    } else {
        f[2].type = Nil;
    }
    Copy(f + 3, f + 2);
    pc += Is(f[3].type) != Nil ? WIDE(*pc) - 0xfffe : 1;
    NEXT;
}
MACHINE_WAY u64 testset(MACHINE_STATE) {
    const Value* const v = base + B;
    const u32 yes = Is(v->type) != Nil && !(Is(v->type) == Bool && static_cast<u32>(v->v) == 0) ? 1 : 0;
    if (yes == C) {
        Copy(base + A, v);
        pc += WIDE(*pc) - 0xfffe;
    } else {
        ++pc;
    }
    NEXT;
}
MACHINE_WAY u64 test(MACHINE_STATE) {
    const Value v = base[A];
    const u32 yes = Is(v.type) != Nil && !(Is(v.type) == Bool && static_cast<u32>(v.v) == 0) ? 1 : 0;
    JUMP_IF(yes == C);
    NEXT;
}
MACHINE_WAY u64 minus(MACHINE_STATE) {
    const Value* const x = base + B;
    if (!USUAL(Is(x->type) == Number)) {
        TO(copy);
    }
    PutNumber(base + A, std::bit_cast<float>(static_cast<u32>(x->v) ^ 0x80000000u));
    NEXT;
}
MACHINE_WAY u64 negate(MACHINE_STATE) {
    const Value v = base[B];
    PutBool(base + A, Is(v.type) == Nil || (Is(v.type) == Bool && static_cast<u32>(v.v) == 0) ? 1 : 0);
    NEXT;
}
MACHINE_WAY u64 equal(MACHINE_STATE) {
    const u64 function = base[-1].v;
    const Value *const x = VALUE_B, *const y = VALUE_C;
    const u32 type = Is(x->type);
    u32 same;
    if (type != Is(y->type)) {
        same = 0;
    } else if (type == Nil) {
        same = 1;
    } else if (type == Bool) {
        same = static_cast<u32>(x->v) == static_cast<u32>(y->v);
    } else if (type == Number) {
        same = !(Float(x) < Float(y)) && !(Float(x) > Float(y)); // (no number counts as the same)
    } else if (x->v == y->v) {
        same = 1;
    } else if (type == Struct || (type | 2) == 7) {
        TO(copy); // (they may have a function for it)
    } else {
        same = 0;
    }
    JUMP_IF(same == A);
    NEXT;
}
MACHINE_WAY u64 less(MACHINE_STATE) {
    const Value *const x = VALUE_B, *const y = VALUE_C;
    if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {
        TO(copy);
    }
    const u32 yes = !(Float(x) >= Float(y));
    JUMP_IF(yes == A);
    NEXT;
}
MACHINE_WAY u64 less_equal(MACHINE_STATE) {
    const Value *const x = VALUE_B, *const y = VALUE_C;
    if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {
        TO(copy);
    }
    const u32 yes = !(Float(x) > Float(y));
    JUMP_IF(yes == A);
    NEXT;
}
#define ARITHMETIC(name, sign)                                                                                                                                                                    \
    MACHINE_WAY u64 name(MACHINE_STATE) {                                                                                                                                                         \
        const Value *const x = VALUE_B, *const y = VALUE_C;                                                                                                                                       \
        if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {                                                                                                                             \
            TO(copy);                                                                                                                                                                            \
        }                                                                                                                                                                                         \
        PutNumber(base + A, Float(x) sign Float(y));                                                                                                                                              \
        NEXT;                                                                                                                                                                                     \
    }
    ARITHMETIC(add, +)
    ARITHMETIC(subtract, -)
    ARITHMETIC(multiply, *)
    ARITHMETIC(divide, /)
MACHINE_WAY u64 modulo(MACHINE_STATE) {
    const Value *const x = VALUE_B, *const y = VALUE_C;
    if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {
        TO(copy);
    }
    const __m128 a = _mm_set_ss(Float(x)), b = _mm_set_ss(Float(y));
    PutNumber(base + A, _mm_cvtss_f32(_mm_sub_ss(a, _mm_mul_ss(_mm_round_ss(a, _mm_div_ss(a, b), 9), b))));
    NEXT;
}
MACHINE_WAY u64 forprep(MACHINE_STATE) {
    Value* const f = base + A;
    if (!USUAL(Is(f[0].type) == Number && Is(f[1].type) == Number && Is(f[2].type) == Number)) {
        TO(copy);
    }
    const float from = Float(f), step = Float(f + 2);
    float rounds = (Float(f + 1) - from) / step;
    rounds = 0.0f <= rounds ? rounds : -1.0f;
    f[1].v = 1073741824.0f - rounds >= 0.0f ? static_cast<u64>(static_cast<s64>(static_cast<s32>(static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(rounds))) + 1))) : 0;
    f[1].type = 2;
    PutNumber(f + 2, step), PutNumber(f, from - step), PutNumber(f + 3, from);
    pc += WIDE(i) - 0xffff;
    i = *pc++; // (always the FORLOOP that belongs to it: the game's loop goes on with it at once too)
    if constexpr (how == How::Count) {
        ++c_ours[i >> 25];
    }
    TO(forloop);
}
MACHINE_WAY u64 forloop(MACHINE_STATE) {
    Value* const f = base + A;
    if (const s32 left = static_cast<s32>(f[1].v); left > 0) {
        f[1].v = static_cast<u64>(static_cast<s64>(left - 1));
        const float x = Float(f) + Float(f + 2);
        PutNumber(f, x), PutNumber(f + 3, x);
        pc += WIDE(i) - 0xffff;
    }
    NEXT;
}
MACHINE_WAY u64 call_script(MACHINE_STATE) {
    Value* const f = base + A;
    if (!USUAL(Is(f->type) == ScriptFunction && B != 0)) {
        TO(copy);
    }
    const u64 to = f->v;
    const u32 room = R<u16>(to + offsetof(ScriptClosure, registers)), wanted = R<u8>(to + offsetof(ScriptClosure, fixed_arguments));
    Record* const r = R<Record*>(L + offsetof(ScriptVm, running_call)) + 1;
    Value* end = f + B;
    if (!USUAL(reinterpret_cast<u64>(r) != R<u64>(L + offsetof(ScriptVm, calls_end)) && R<u64>(L + offsetof(ScriptVm, stack_end)) >= reinterpret_cast<u64>(end + room + 1) && (R<u8>(to + offsetof(ScriptClosure, argument_flags)) & 2) == 0)) {
        TO(copy);
    }
    W<Record*>(L + offsetof(ScriptVm, running_call), r);
    r->base = base, r->a = 0, r->further = 0, r->results = static_cast<s32>(C) - 1, r->pc = pc;
    base = f + 1;
    W<Value*>(L + offsetof(ScriptVm, stack_base), base);
    for (Value* const last = base + wanted; end < last; ++end) {
        end->type = Nil;
    }
    W<Value*>(L + offsetof(ScriptVm, stack_top), base + room);
    constants = R<const Value*>(to + offsetof(ScriptClosure, constants)), pc = R<const u32*>(to + offsetof(ScriptClosure, code));
    ++depth;
    NEXT;
}
MACHINE_WAY u64 tailcall_script(MACHINE_STATE) {
    Two found; // the called function takes the place of the running one
    const Value* from = base + A;
    if (!USUAL(Is(from->type) == ScriptFunction && B != 0 && (R<u8>(base[-1].v + offsetof(ScriptClosure, captures_locals)) == 0 || R<u64>(L + offsetof(ScriptVm, open_upvalues)) == 0))) {
        TO(copy);
    }
    const u64 to = from->v;
    const u32 room = R<u16>(to + offsetof(ScriptClosure, registers)), wanted = R<u8>(to + offsetof(ScriptClosure, fixed_arguments));
    Record* const r = R<Record*>(L + offsetof(ScriptVm, running_call));
    Value* const start = base - r->further;
    Value* put = start - 1;
    if (!USUAL((R<u8>(to + offsetof(ScriptClosure, argument_flags)) & 2) == 0 && R<u64>(L + offsetof(ScriptVm, stack_end)) >= reinterpret_cast<u64>(put + B + room + 1))) {
        TO(copy);
    }
    ++r->a, r->further = 0;
    for (const Value* const last = from + B; from != last;) {
        Copy(put++, from++);
    }
    base = start;
    for (Value* const last = base + wanted; put < last; ++put) {
        put->type = Nil;
    }
    W<Value*>(L + offsetof(ScriptVm, stack_base), base), W<Value*>(L + offsetof(ScriptVm, stack_top), base + room);
    constants = R<const Value*>(to + offsetof(ScriptClosure, constants)), pc = R<const u32*>(to + offsetof(ScriptClosure, code));
    NEXT;
}
MACHINE_WAY u64 call_game(MACHINE_STATE) {
    Two found;
    Value* const f = base + A;
    if (!USUAL(Is(f->type) == GameFunction && B != 0)) {
        TO(copy);
    }
    const u64 to = f->v;
    Record* r = R<Record*>(L + offsetof(ScriptVm, running_call)) + 1;
    Value* const end = f + B;
    if (!USUAL(reinterpret_cast<u64>(r) != R<u64>(L + offsetof(ScriptVm, calls_end)) && static_cast<s32>((R<u64>(L + offsetof(ScriptVm, stack_end)) - reinterpret_cast<u64>(end)) >> 4) > 0x13 && R<s32>(L + offsetof(ScriptVm, c_call_depth)) < 0x80)) {
        TO(copy);
    }
    MARK;
    W<Record*>(L + offsetof(ScriptVm, running_call), r);
    r->base = base, r->a = 0, r->further = 0, r->results = static_cast<s32>(C) - 1, r->pc = pc;
    W<Value*>(L + offsetof(ScriptVm, stack_base), f + 1), W<Value*>(L + offsetof(ScriptVm, stack_top), end);
    const u32 statistics = R<u32>(L + offsetof(ScriptVm, status));
    W<u32>(L + offsetof(ScriptVm, status), 0);
    W<s32>(L + offsetof(ScriptVm, c_call_depth), R<s32>(L + offsetof(ScriptVm, c_call_depth)) + 1);
    s32 got;
    if constexpr (how == How::Check) {
        if (!stop->Ask(R<u64>(to + offsetof(ScriptGameFunction, function)), {to}, found)) {
            return 0;
        }
        got = static_cast<s32>(found.type);
    } else {
        got = R<GameFn>(to + offsetof(ScriptGameFunction, function))(L);
    }
    if (!USUAL(got <= static_cast<s32>((R<u64>(L + offsetof(ScriptVm, stack_top)) - R<u64>(L + offsetof(ScriptVm, stack_base))) >> 4))) { // (more results than there are: the game stops with a text)
        __builtin_trap();
    }
    W<s32>(L + offsetof(ScriptVm, c_call_depth), R<s32>(L + offsetof(ScriptVm, c_call_depth)) - 1);
    if (R<s32>(L + offsetof(ScriptVm, status)) != -500) {
        W<u32>(L + offsetof(ScriptVm, status), statistics);
    }
    if (got < 0) { // (a coroutine rests)
        if constexpr (how == How::Check) {
            stop->what = Stop::Over, stop->result = static_cast<u32>(got);
        }
        return static_cast<u32>(got);
    }
    r = R<Record*>(L + offsetof(ScriptVm, running_call));
    Value* to_value = R<Value*>(L + offsetof(ScriptVm, stack_base)) - 1;
    const Value* from = R<const Value*>(L + offsetof(ScriptVm, stack_top)) - got;
    const u32 results = static_cast<u32>(r->results), n = std::min(results, static_cast<u32>(got));
    for (u32 k = 0; k < n; ++k) {
        Copy(to_value++, from++);
    }
    base = r->base;
    if (results != 0xffffffffu) {
        Value* const top = base + R<u16>(base[-1].v + offsetof(ScriptClosure, registers));
        for (; to_value < top; ++to_value) {
            to_value->type = Nil;
        }
        to_value = top;
    }
    W<Record*>(L + offsetof(ScriptVm, running_call), r - 1), W<Value*>(L + offsetof(ScriptVm, stack_base), base), W<Value*>(L + offsetof(ScriptVm, stack_top), to_value);
    NEXT;
}
MACHINE_WAY u64 leave(MACHINE_STATE) {
    Two found; // RETURN
    if (!USUAL(R<u8>(base[-1].v + offsetof(ScriptClosure, captures_locals)) == 0 || R<u64>(L + offsetof(ScriptVm, open_upvalues)) == 0)) {
        TO(copy);
    }
    const Value* from = base + A;
    if (depth <= 0) { // the function the loop was called for
        MARK;
        u32 n = B - 1;
        if (B != 0) {
            W<const Value*>(L + offsetof(ScriptVm, stack_top), from + n);
        } else {
            n = static_cast<u32>((R<u64>(L + offsetof(ScriptVm, stack_top)) - reinterpret_cast<u64>(from)) >> 4);
        }
        if constexpr (how == How::Check) {
            stop->what = Stop::Over, stop->result = n, stop->pc = pc, stop->depth = depth;
        }
        return n;
    }
    Record* const r = R<Record*>(L + offsetof(ScriptVm, running_call));
    const u32 there = static_cast<u32>((R<u64>(L + offsetof(ScriptVm, stack_top)) - reinterpret_cast<u64>(from)) >> 4), results = static_cast<u32>(r->results);
    const u32 n = std::min(std::min(B - 1, there), results);
    Value* to = base - 1 - r->further;
    for (u32 k = 0; k < n; ++k) {
        Copy(to++, from++);
    }
    base = r->base, pc = r->pc;
    const u64 function = base[-1].v;
    if (results != 0xffffffffu) {
        Value* const top = base + r->further + R<u16>(function + offsetof(ScriptClosure, registers));
        for (; to < top; ++to) {
            to->type = Nil;
        }
    }
    W<Value*>(L + offsetof(ScriptVm, stack_base), base), W<Value*>(L + offsetof(ScriptVm, stack_top), to), W<Record*>(L + offsetof(ScriptVm, running_call), r - 1);
    constants = R<const Value*>(function + offsetof(ScriptClosure, constants));
    --depth;
    NEXT;
}
MACHINE_WAY u64 copy(MACHINE_STATE) {
    Two found; // the game's own code for this command
    if constexpr (how == How::Check) {
        stop->what = Stop::NotOurs;
        return 0;
    }
    if constexpr (how == How::Count) {
        --c_ours[i >> 25], ++c_copy[i >> 25];
        ++c_why[i >> 25][Is(base[A].type) << 4 | Is(i >> 25 == 14 ? base[A + 1].type : (i >> 25 & 1) != 0 && i >> 25 >= 40 ? 0 : base[B].type)];
    }
    const OneFn game = one.load(std::memory_order_relaxed);
    One o{.state = L, .pc = pc - 1, .depth = static_cast<u64>(depth), .args_end = 0, .tail_end = 0, .last_type = 0, .last_value = 0, .running = 0};
    if (const u32 kind = (i >> 25) - 68; kind < 7) { // (these take the value over from the command before: it stands in the register too)
        const Value& v = base[kind == 4 || kind == 5 ? B : A];
        o.last_type = v.type, o.last_value = v.v;
    }
    do {
        const u64 result = game(&o);
        if (o.running == 0) {
            return result;
        }
    } while ((o.args_end | o.tail_end) != 0); // (a call that belongs to it follows)
    base = R<Value*>(L + offsetof(ScriptVm, stack_base)), pc = o.pc, depth = static_cast<s64>(o.depth);
    constants = R<const Value*>(base[-1].v + offsetof(ScriptClosure, constants));
    NEXT;
}

static const Step table[Kinds];
};
#undef A
#undef B
#undef C
#undef WIDE
#undef VALUE_B
#undef VALUE_C
#undef TO
#undef NEXT
#undef MARK
#undef JUMP_IF
#undef FIELD
#undef SETTEXT
#undef ASKSETTEXT
#undef AFTER_CALL
#undef ARITHMETIC
#undef TAIL

template <How how>
const Step Ways<how>::table[Kinds] = {
#define X(name) {&Ways<how>::name}
    X(getfield), X(test), X(call_script), X(call_game), X(equal), X(equal), X(getglobal), X(move), X(self), X(leave), X(gettable_s), X(gettable_n), X(copy), X(loadbool), X(tforloop), X(setfield), // 0
    X(settable_s), X(settable_s), X(settable_n), X(settable_n), X(copy), X(copy), X(tailcall_script), X(copy), X(copy), X(loadk), X(loadnil), X(setglobal), X(jump), X(copy), X(copy), X(copy), // 16
    X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(getupvalue), X(setupvalue), X(add), X(add), X(subtract), X(subtract), X(multiply), X(multiply), X(divide), X(divide), // 32
    X(modulo), X(modulo), X(copy), X(copy), X(copy), X(minus), X(negate), X(length), X(less), X(less), X(less_equal), X(less_equal), X(copy), X(testset), X(forprep), X(forloop), // 48
    X(copy), X(copy), X(copy), X(copy), X(tailcall_script), X(call_script), X(setupvalue), X(test), X(negate), X(getfield), X(setfield), X(copy), X(copy), X(copy), X(copy), X(copy), // 64
    X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(getglobal_mem), X(copy), X(copy), X(copy), X(copy), // 80
    X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), // 96
    X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), X(copy), // 112
#undef X
};
/// The machine's loop
template <How how>
MACHINE __attribute__((noinline)) u64 Run(u64 L, const u32* pc, s64 depth) {
    Value* const base = R<Value*>(L + offsetof(ScriptVm, stack_base));
    const u32 i = *pc++;
    if constexpr (how == How::Count) {
        ++c_ours[i >> 25];
    }
    return Ways<how>::table[i >> 25].go(L, pc, base, R<const Value*>(base[-1].v + offsetof(ScriptClosure, constants)), depth, i);
}

// ---- the check: every command of ours, then the game's on the same input ----
// "first_different": the command's kind, the command, where, the game's, ours, its place. Where: 1 the value handed on to an "R1" command, 2 the next command, the depth or the result, 8 the arguments
// of a call, 9 a call the game does not make; else upper half: 3 + piece (behind the command) or 16 + piece (at a call), lower half: the byte in it. Pieces: 0 the state, 1 the call records,
// 2 the registers, 3 and on what the command writes to (a constant kept, a captured variable, the table, its entry).
// A command that calls the game is taken apart, since the call may be made only once: 1. ours up to the call, all memory put by, the input again; 2. the game's code for the whole command, where the
// call itself first compares the memory and the arguments it is made with and keeps what it leaves behind; 3. the input again, ours once more: at the call it is handed that memory and the answer.
/// The memory one command can change: the state's head, call records, the registers of caller, function and called function, the entry and head of the table written to
struct Memory {
    struct Piece {
        u64 at;
        u32 bytes;
    };
    using Shot = std::vector<u8>;
    std::array<Piece, 6> pieces;
    u32 n = 0;
    void Add(u64 at, u64 bytes) {
        pieces[n++] = {at, static_cast<u32>(bytes)};
    }
    void Take(Shot& to) const {
        to.clear();
        for (u32 i = 0; i < n; ++i) {
            const auto* const now = reinterpret_cast<const u8*>(pieces[i].at);
            to.insert(to.end(), now, now + pieces[i].bytes);
        }
    }
    void Back(const Shot& from) const {
        const u8* at = from.data();
        for (u32 i = 0; i < n; ++i) {
            std::memcpy(reinterpret_cast<void*>(pieces[i].at), at, pieces[i].bytes);
            at += pieces[i].bytes;
        }
    }
};
/// One run of the loop that is being checked (one can start inside another: a function of the game calls a script)
struct Level {
    u64 frame = 0, state = 0;
    Memory memory;
    Memory::Shot input, ours, ours_at_call, behind_call, end;
    u64 function = 0; ///< the call ours stands at
    Arguments arguments{};
    Two answer{};
    u32 command = 0;
    const u32* at = nullptr;
    bool called = false, over = false; ///< the call was made; its memory behind it is kept
};
thread_local std::vector<std::unique_ptr<Level>> levels;
thread_local u32 levels_used = 0;
thread_local Level* waiting = nullptr; ///< the run whose command is in the copy just now and will call
/// The one game function object that leads to `CallOnce` for one time. (Not a level's: if the game's code raises an error before the call, the level is gone but the object still leads there)
struct {
    u64 object = 0, function = 0;
} patched;
void Unpatch() {
    if (patched.object != 0) {
        W<u64>(patched.object + offsetof(ScriptGameFunction, function), patched.function);
        patched.object = 0;
    }
}
void Differs(u32 command, u64 where, u64 theirs, u64 ours, const u32* pc) {
    if (++c_different == 1) {
        first_different = {command >> 25, command, where, theirs, ours, reinterpret_cast<u64>(pc)};
    }
}
/// `with_command`: ScriptVm::command_at counts too. It is kept up only where somebody can ask for it: at a call
void Compare(const Level& v, const Memory::Shot& theirs, const Memory::Shot& ours, bool with_command, u32 kind) {
    size_t at = 0;
    for (u32 i = 0; i < v.memory.n; ++i) {
        for (u32 k = 0; k < v.memory.pieces[i].bytes; k += 4) {
            u32 a, b;
            std::memcpy(&a, theirs.data() + at + k, 4), std::memcpy(&b, ours.data() + at + k, 4);
            if (a != b && (with_command || i != 0 || (k != offsetof(ScriptVm, command_at) && k != offsetof(ScriptVm, command_at) + sizeof(u32)))) {
                Differs(v.command, static_cast<u64>(kind + i) << 32 | k, a, b, v.at);
                break;
            }
        }
        at += v.memory.pieces[i].bytes;
    }
}
bool Stop::Ask(u64 function, const Arguments& arguments, Two& answer) {
    if (!answers) {
        level->function = function, level->arguments = arguments;
        level->memory.Take(level->ours_at_call);
        what = Asks;
        return false;
    }
    level->memory.Back(level->behind_call);
    answer = level->answer, answered = true;
    return true;
}
/// Around the one call of a command: before it, is it ours? Behind it, what is there now
Level* BeforeCall(u64 function, Arguments theirs, u32 narrow) {
    Level* const v = waiting;
    if (v == nullptr) {
        return nullptr;
    }
    waiting = nullptr;
    v->called = true;
    ++c_calls;
    Arguments mine = v->arguments;
    for (u32 i = 0; i < mine.size(); ++i) {
        if ((narrow >> i & 1) != 0) {
            theirs[i] = static_cast<u32>(theirs[i]), mine[i] = static_cast<u32>(mine[i]);
        }
    }
    if (function != v->function || theirs != mine) {
        Differs(v->command, 8, function, v->function, v->at);
    }
    thread_local Memory::Shot now;
    v->memory.Take(now);
    Compare(*v, now, v->ours_at_call, true, 0x10);
    return v;
}
void BehindCall(Level* v, Two answer) {
    const auto word = [&](u32 at) {
        u64 x;
        std::memcpy(&x, v->input.data() + at, 8);
        return x;
    };
    // (registers and call records can have moved to a bigger place: then the first round alone counts)
    const Memory::Piece& registers = v->memory.pieces[2];
    if (R<u64>(v->state + offsetof(ScriptVm, stack_memory)) != word(u32{offsetof(ScriptVm, stack_memory)}) ||
        R<u64>(v->state + offsetof(ScriptVm, calls_memory)) != word(u32{offsetof(ScriptVm, calls_memory)}) || R<u64>(v->state + offsetof(ScriptVm, stack_top)) > registers.at + registers.bytes) {
        return;
    }
    v->answer = answer, v->over = true;
    v->memory.Take(v->behind_call);
}
s32 PS4_SYSV_ABI CallOnce(u64 state) {
    const u64 object = patched.object, function = patched.function;
    Unpatch();
    Level* const v = BeforeCall(function, {object}, 0);
    const s32 got = reinterpret_cast<GameFn>(function)(state);
    if (v != nullptr) { // (nobody waits: the command that was to call it ended in an error before)
        BehindCall(v, {static_cast<u32>(got), 0});
    }
    return got;
}
template <class T>
u64 Bits(T x) {
    if constexpr (std::is_pointer_v<T>) {
        return reinterpret_cast<u64>(x);
    } else {
        return x;
    }
}
/// The check's way to one of the functions above, for the copy
template <class Answer, class... A>
using PlainFunction = Answer(PS4_SYSV_ABI*)(A...);
template <u32 Which, class F>
struct Once;
template <u32 Which, class Answer, class... A>
struct Once<Which, PlainFunction<Answer, A...>> {
    static Answer PS4_SYSV_ABI Go(A... arguments) {
        const auto function = reinterpret_cast<Answer(PS4_SYSV_ABI*)(A...)>(asked[Which]);
        Level* const v = BeforeCall(asked[Which], {Bits(arguments)...}, AskedPlaces[Which].narrow);
        if constexpr (std::is_void_v<Answer>) {
            function(arguments...);
            if (v != nullptr) {
                BehindCall(v, {});
            }
        } else {
            const Answer answer = function(arguments...);
            if (v != nullptr) {
                BehindCall(v, answer);
            }
            return answer;
        }
    }
};
MACHINE __attribute__((noinline)) u64 RunChecked(u64 L, const u32* pc, s64 depth) {
    const u64 frame = reinterpret_cast<u64>(__builtin_frame_address(0));
    waiting = nullptr; // (a command that waits for its call does not get here before it: this one ended in an error)
    Unpatch();
    while (levels_used > 0 && levels[levels_used - 1]->frame <= frame) { // (an error went past them)
        --levels_used;
    }
    const u32 mine = levels_used++;
    if (levels.size() < levels_used) {
        levels.push_back(std::make_unique<Level>());
    }
    Level& v = *levels[mine];
    v.frame = frame, v.state = L;
    One o{.state = L, .pc = pc, .depth = static_cast<u64>(depth), .args_end = 0, .tail_end = 0, .last_type = 0, .last_value = 0, .running = 0};
    const OneFn copy = one.load();
    const auto game = [&] {
        const u64 result = copy(&o);
        waiting = nullptr;
        Unpatch();
        levels_used = mine + 1;
        return result;
    };
    for (;;) {
        const u32 command = *o.pc, kind = command >> 25;
        const u32* const at = o.pc;
        if ((o.args_end | o.tail_end) != 0) {
            if (const u64 result = game(); o.running == 0) {
                levels_used = mine;
                return result;
            }
            continue;
        }
        const Value* const base = R<const Value*>(L + offsetof(ScriptVm, stack_base));
        const Record* const r = R<const Record*>(L + offsetof(ScriptVm, running_call));
        v.memory.n = 0, v.command = command, v.at = at, v.called = v.over = false, v.function = 0;
        const u64 first = reinterpret_cast<u64>(o.depth != 0 && static_cast<s64>(o.depth) > 0 ? std::min(r->base, const_cast<Value*>(base)) - 1 : base - 1);
        // (the function's registers, the called one's, and some room for a function of the game)
        const Value& f = base[command & 0xff];
        const u32 room = Is(f.type) == ScriptFunction ? R<u16>(f.v + offsetof(ScriptClosure, registers)) : 0;
        const u64 last = std::max(R<u64>(L + offsetof(ScriptVm, stack_top)), reinterpret_cast<u64>(base + R<u16>(base[-1].v + offsetof(ScriptClosure, registers)) + room + 1)) + 0x400;
        v.memory.Add(L, sizeof(ScriptVmHead));
        v.memory.Add(reinterpret_cast<u64>(r - 1), 3 * sizeof(Record));
        v.memory.Add(first, std::min(R<u64>(L + offsetof(ScriptVm, stack_end)), last) - first);
        if (kind == 6 || kind == 91) {
            v.memory.Add(R<u64>(base[-1].v + offsetof(ScriptClosure, constants)) + ((at[1] >> 8 & 0x1ffffull) * sizeof(ScriptValue)), 2 * sizeof(ScriptValue));
        }
        if (kind == 39 || kind == 70) {
            v.memory.Add(R<u64>(R<u64>(base[-1].v + offsetof(ScriptClosure, upvalues) + 8ull * (command >> 17 & 0xff)) + offsetof(ScriptUpvalue, value)), 0x10);
        }
        if (kind == 27) {
            const u64 globals = R<u64>(base[-1].v + offsetof(ScriptClosure, globals));
            v.memory.Add(globals, 0x40);
            if (const u64 entry = Find(globals, String, R<const Value*>(base[-1].v + offsetof(ScriptClosure, constants))[command >> 8 & 0x1ffff].v); entry != 0) {
                v.memory.Add(entry, sizeof(ScriptEntry));
            }
        }
        if ((kind == 18 || kind == 19) && Is(f.type) == Table) {
            const Value* const from = kind == 18 ? base : R<const Value*>(base[-1].v + offsetof(ScriptClosure, constants));
            v.memory.Add(f.v, 0x40);
            if (const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(Float(from + (command >> 17 & 0xff))))) - 1; n < R<u32>(f.v + offsetof(ScriptTable, list_length))) {
                v.memory.Add(R<u64>(f.v + offsetof(ScriptTable, list)) + sizeof(ScriptValue) * n, 0x10);
            }
        }
        if (((kind >= 15 && kind <= 17) || kind == 74) && Is(f.type) == Table) {
            const Value* const from = kind == 16 ? base : R<const Value*>(base[-1].v + offsetof(ScriptClosure, constants));
            const u64 table = f.v, key = from[command >> 17 & 0xff].v;
            v.memory.Add(table, 0x40);
            if (const u64 entry = Find(table, String, key); entry != 0) {
                v.memory.Add(entry, sizeof(ScriptEntry));
            }
        }
        v.memory.Take(v.input);
        Stop one_command{.level = &v, .answers = false, .answered = false};
        stop = &one_command;
        (void)Run<How::Check>(L, at, static_cast<s64>(o.depth));
        if (one_command.what == Stop::NotOurs) {
            ++c_copy[kind];
        } else {
            ++c_ours[kind];
            if (one_command.what != Stop::Asks) {
                v.memory.Take(v.ours);
            }
            v.memory.Back(v.input);
        }
        if (const u32 r1 = kind - 68; r1 < 7) {
            const Value& value = base[r1 == 4 || r1 == 5 ? command >> 17 & 0xff : command & 0xff];
            if (o.last_type != 0 && (o.last_type != value.type || (o.last_value != value.v && Is(value.type) >= 2 && Is(value.type) != Number))) { // (the register stands for the value handed on: does it?)
                Differs(command, 1, o.last_type, value.type, at);
            }
            o.last_type = value.type, o.last_value = value.v;
        } else {
            o.last_type = 0;
        }
        const u64 depth_before = o.depth;
        if (one_command.what == Stop::Asks) {
            waiting = &v;
            if (kind == 3) {
                patched.object = v.arguments[0], patched.function = v.function;
                W<u64>(patched.object + offsetof(ScriptGameFunction, function), reinterpret_cast<u64>(&CallOnce));
            }
        }
        const u64 result = game();
        if (one_command.what == Stop::NotOurs) {
        } else {
            ++c_checked;
            bool compare = one_command.what != Stop::Asks;
            if (!compare) {
                if (!v.called) {
                    Differs(command, 9, 0, v.function, at);
                } else if (v.over) {
                    v.memory.Take(v.end), v.memory.Back(v.input);
                    one_command.answers = true;
                    stop = &one_command;
                    (void)Run<How::Check>(L, at, static_cast<s64>(depth_before));
                    v.memory.Take(v.ours), v.memory.Back(v.end);
                    compare = one_command.answered; // (not: the call itself has put the field into the table)
                }
                ++(compare ? c_behind : c_not_behind);
            }
            if (compare) {
                if ((o.running == 0) != (one_command.what == Stop::Over) ||
                    (o.running == 0 ? static_cast<u32>(result) != static_cast<u32>(one_command.result) : o.pc != one_command.pc || static_cast<s64>(o.depth) != one_command.depth)) {
                    Differs(command, 2, reinterpret_cast<u64>(o.pc), reinterpret_cast<u64>(one_command.pc), at);
                }
                v.memory.Take(v.end);
                Compare(v, v.end, v.ours, false, 3);
            }
        }
        if (o.running == 0) {
            levels_used = mine;
            return result;
        }
    }
}

/// 0x024a8e80 (state, command, depth)
u64 PS4_SYSV_ABI Enter(u64 L, const u32* pc, s32 depth) {
    const u64 G = R<u64>(L + offsetof(ScriptVm, globals_record));
    if (!on.load(std::memory_order_relaxed) || R<u64>(G + offsetof(ScriptGlobals, debug_hook)) != 0 || R<u64>(G + offsetof(ScriptGlobals, profiler)) != 0) { // (a debugger, the profiler)
        ++c_game_runs;
        static const LoopFn game = reinterpret_cast<LoopFn>(GuestHooks::OriginalEntry("HksExecute")); // (the first scripts run long before the part can be switched on)
        return game(L, pc, depth);
    }
    ++c_runs;
    switch (mode.load(std::memory_order_relaxed)) {
    case 0:
        return Run<How::Fast>(L, pc, depth);
    case 1:
        return Run<How::Count>(L, pc, depth);
    default:
        return RunChecked(L, pc, depth);
    }
}
} // namespace

namespace {
void Point() {
    const bool checks = mode.load() == 2;
    const std::array<u64, Askeds> by_check{reinterpret_cast<u64>(&Once<FieldOfClass, FieldFn>::Go), reinterpret_cast<u64>(&Once<FieldOfObject, FieldFn>::Go),
                                           reinterpret_cast<u64>(&Once<SetText, SetTextFn>::Go), reinterpret_cast<u64>(&Once<SetTextClass, SetTextClassFn>::Go)};
    for (u32 i = 0; i < Askeds; ++i) {
        asked_by_copy[i].store(checks ? by_check[i] : asked[i]);
    }
}
} // namespace

void Switch(bool wanted) {
    if (on.load(std::memory_order_relaxed) == wanted || failed.load(std::memory_order_relaxed)) {
        return;
    }
    if (wanted && one.load() == nullptr) {
        if (!Built) {
            failed.store(true);
            return;
        }
        if (!LoopCanBeCopied()) {
            LOG_INFO(Core, "the scripts run in the game's own loop: ours needs BMI1, which this processor lacks or TLG_ISA_REWRITE replaced");
            failed.store(true);
            return;
        }
        game_loop = reinterpret_cast<LoopFn>(GuestHooks::OriginalEntry("HksExecute"));
        for (u32 i = 0; i < Askeds; ++i) {
            asked[i] = Global(AskedPlaces[i].address);
        }
        Point();
        table_length = reinterpret_cast<LengthFn>(Global(At::ScriptTableLength)), next_of_list = Global(At::ScriptNextOfList);
        table_next = reinterpret_cast<NextFn>(Global(At::ScriptTableNext)), next_of_table = Global(At::ScriptNextOfTable), references = Global(At::ScriptReferenceListMark);
        if (game_loop == nullptr || !MakeCopy()) {
            failed.store(true);
            return;
        }
    }
    on.store(wanted);
}
void SetCount(bool wanted) {
    mode.store(wanted ? 1 : 0); // (the way to the check's two calls stays as it is: they pass on what no check waits for)
}
void SetCheck(bool wanted) {
    mode.store(wanted ? 2 : 0);
    if (one.load() != nullptr) {
        Point();
    }
}
u64 FindHandler(const char* name) {
    return std::string_view{name} == "new_engine_script_machine" ? reinterpret_cast<u64>(&Enter) : 0;
}
nlohmann::json Report() {
    nlohmann::json j;
    j["on"] = on.load(), j["no_copy_could_be_made"] = failed.load(), j["mode"] = mode.load() == 0 ? "fast" : mode.load() == 1 ? "count" : "check";
    j["runs"] = c_runs, j["runs_of_the_games_loop"] = c_game_runs, j["checked"] = c_checked, j["different"] = c_different;
    j["calls_of_the_game_compared"] = c_calls, j["and_behind_the_call"] = c_behind, j["not_behind_the_call"] = c_not_behind;
    if (c_different != 0) {
        j["first_different"] = first_different;
    }
    std::vector<u32> order;
    u64 ours = 0, copies = 0;
    for (u32 i = 0; i < Commands; ++i) {
        ours += c_ours[i], copies += c_copy[i];
        if (c_ours[i] + c_copy[i] != 0) {
            order.push_back(i);
        }
    }
    std::sort(order.begin(), order.end(), [](u32 a, u32 b) { return c_ours[a] + c_copy[a] > c_ours[b] + c_copy[b]; });
    j["ours"] = ours, j["by_the_games_code"] = copies;
    nlohmann::json& list = j["commands_ours_and_by_the_games_code"] = nlohmann::json::array();
    for (const u32 i : order) {
        list.push_back({Names[i], c_ours[i], c_copy[i]});
    }
    std::vector<std::array<u32, 4>> why;
    for (u32 k = 0; k < Commands; ++k) {
        for (u32 t = 0; t < 256; ++t) {
            if (c_why[k][t] != 0) {
                why.push_back({c_why[k][t], k, t >> 4, t & 15});
            }
        }
    }
    std::sort(why.begin(), why.end(), std::greater<>());
    nlohmann::json& left = j["left_number_command_kind_in_a_kind_in_b"] = nlohmann::json::array();
    for (size_t k = 0; k < std::min<size_t>(why.size(), 16); ++k) {
        left.push_back({why[k][0], Names[why[k][1]], why[k][2], why[k][3]});
    }
    return j;
}

} // namespace Core::NewEngine::Machine
