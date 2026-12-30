// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Machine" (1048576): our own loop for the game's scripts. Written from the machine code of 0x024a8e80.
//
// The game's loop reads its place, the function's registers and constants from its stack frame again for every command, writes them back, and jumps from one spot for all commands. Outside the game
// the loop here does script-like code in about 60 % of the time.
//
// How it takes over exactly:
//   - ours are only the usual ways of the usual commands (a field that is there, two numbers, a script function with a fixed list of arguments ...);
//   - everything else, each command for itself, is done by the game's own code: a copy of its loop (30 KB) whose head does not fetch the next command but comes back here. So errors, the machine's
//     rewriting of its commands, garbage steps, varargs, metamethods in functions are the game's;
//   - what lies in memory between two commands is what the game's loop would have left there; only its statistics of the clock (global part + 0x4a8 to + 0x4ef, a page nobody opens) are not kept;
//   - who may ask which command runs (an error's text, a function of the game) finds it: it is written down before every call out of here.
// What is not a plain run of commands:
//   - a debugger or the profiler (global part + 0x498, + 0x4a0): looked at when the loop is entered; then the game's loop runs, as with the part off. One attached in the middle of a script is
//     noticed at the next call into the machine. The game's other two loops (0x024b07f0, 0x024b6a10, for hooks) are not touched.
//   - a coroutine has a state of its own, and going on with it enters the loop again. When it rests, the function of the game that says so returns a negative number: the loop leaves with it, as
//     the game's does; its place is in its call record, not in our frame, so either loop can go on with it.
//   - an error inside a function of the game (or in the copy) jumps to whoever wants to catch it and never comes back: our frame is just dropped. It holds nothing to give back (no lock, no memory).
//
// A command: bits 0-7 A, 8-16 C (bit 16: a constant), 17-24 B (bit 25, the lowest of the command's number, in the "BK" forms: a constant), 25-31 which. A value: type (32 bits, the low four count), then
// 64 bits. A table: + 0x10 its metatable, + 0x18 a stamp, + 0x1c mask, + 0x20 entries (32 bytes: key, value; the links lie below, backwards), + 0x28 list, + 0x30 its length.
// The state: + 0x10 global part, + 0x20 end of the call records, + 0x28 the running one, + 0x30 the command (for error texts), + 0x48 top, + 0x50 registers, + 0x58 the stack's end, + 0x68 open upvalues,
// + 0x98 depth of C calls. A call record: the caller's registers, its next command, + 0x10, + 0x12 further arguments, + 0x14 results wanted.

#include "native/new_engine/script_machine.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <memory>
#include <string_view>
#include <type_traits>
#include <vector>

#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/shadps4/core/cpu_patches.h"

namespace Core::NewEngine::Machine {
namespace {
using namespace Core::NativeGuest;

constexpr u64 Loop = 0x024a8e80, LoopBytes = 0x7970, Head = 0x024a8fd0, Fetch = 0x024a9073, TableOfCommands = 0x0253afb0, TableAddress = 0x024a90ab + 3;
constexpr u32 Commands = 92, Kinds = 128;
constexpr u16 Places[] = {
#include "native/new_engine/script_machine_places.inc"
};
constexpr u32 Clocks[] = {
#include "native/new_engine/scripts_clocks.inc"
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
    u64 ghidra;
    u32 narrow; ///< which of the arguments are 32 bits
};
constexpr Place AskedPlaces[Askeds] = {{0x01e9c780, 1 << 1 | 1 << 3 | 1 << 6}, {0x01e9cd90, 1 << 1 | 1 << 3 | 1 << 6}, {0x01e85760, 0}, {0x01e9f080, 1 << 1}};
std::array<u64, Askeds> asked{};                    ///< the functions
std::array<std::atomic<u64>, Askeds> asked_by_copy; ///< where the copy goes for them: there, or the check's way there
LengthFn table_length = nullptr;
NextFn table_next = nullptr;
u64 next_of_list = 0, next_of_table = 0, references = 0;

std::atomic<bool> on{false}, failed{false};
std::atomic<u32> mode{0}; ///< 1 count, 2 check
std::array<u64, Kinds> c_ours{}, c_copy{}; ///< (one thread at a time: the scripts' lock)
u64 c_checked = 0, c_different = 0, c_runs = 0, c_game_runs = 0, c_calls = 0, c_behind = 0, c_not_behind = 0;
std::array<u64, 6> first_different{};

// ---- the copy of the game's loop ----
bool MakeCopy() {
    const u64 from = Global(Loop);
    std::vector<u8> code(LoopBytes);
    std::memcpy(code.data(), reinterpret_cast<const void*>(from), LoopBytes);
    const u64 guard = R<u64>(Global(0x02700698));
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
                if (code[place - 1] == 0xe8 && from + place + 4 + distance == asked[i]) {
                    there = static_cast<s64>(reinterpret_cast<u64>(ways[i])) - static_cast<s64>(reinterpret_cast<u64>(copy) + place + 4);
                    break;
                }
            }
            distance = static_cast<s32>(there);
            if (distance != there) {
                return false;
            }
            std::memcpy(&code[place], &distance, 4);
        }
        for (const u32 clock : Clocks) { // read for a statistics page nobody opens (see scripts.cpp)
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
        c.lea(rax, ptr[r11 + 0x18]);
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
        c.mov(r8, ptr[r11 + 0x50]);
        c.mov(ptr[rbp - 0x68], r8);
        c.mov(rax, ptr[r8 - 8]);
        c.mov(ptr[rbp - 0x98], rax);
        c.mov(rax, ptr[rax + 0x21]);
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
/// The entry of a key in a table's named part; 0: none
MACHINE_INLINE u64 Find(u64 table, u32 type, u64 key) {
    const u64 first = R<u64>(table + 0x20);
    if (!USUAL(first != 0)) {
        return 0;
    }
    u64 at = first + (((key >> 5 ^ key >> 8 ^ key) & R<u32>(table + 0x1c)) << 5);
    while (!USUAL(R<u64>(at + 8) == key && Is(R<u32>(at) ^ type) == 0)) {
        at = R<u64>(first - 8 - ((at - first) >> 2));
        if (at == 0) {
            return 0;
        }
    }
    return at;
}
/// While the garbage walk marks (global part + 0xb8 = 1) it has to be told what comes into a container it has seen: the game's work. True: nothing to tell
MACHINE_INLINE bool Quiet(u64 global, u64 container, const Value* what) {
    if (USUAL(R<u32>(global + 0xb8) != 1) || (R<u8>(container) & 1) == 0) {
        return true;
    }
    const u32 type = Is(what->type); // (kinds 4 to 10 and 12 are objects; a text with the highest bit at + 8 stays for ever)
    return (0x17f0 >> type & 1) == 0 || (type == String && R<s64>(what->v + 8) < 0) || (R<u64>(what->v) & 1) != 0;
}
/// The same for an entry that is there but empty: its key counts as new
MACHINE_INLINE bool QuietEmpty(u64 global, u64 container) {
    return R<u32>(global + 0xb8) != 1 || (R<u8>(container) & 1) == 0;
}
/// The entry of a whole number in a table's named part; 0: none
MACHINE_INLINE u64 FindNumber(u64 table, u32 n, float x) {
    const u64 first = R<u64>(table + 0x20);
    if (first == 0) {
        return 0;
    }
    for (u64 at = first + (static_cast<u64>(n & R<u32>(table + 0x1c)) << 5);;) {
        if (Is(R<u32>(at)) == Number && !(R<float>(at + 8) < x) && !(R<float>(at + 8) > x)) {
            return at;
        }
        at = R<u64>(first - 8 - ((at - first) >> 2));
        if (at == 0) {
            return 0;
        }
    }
}
/// A new value for an entry that is there (0x01e85760): the table's stamp goes on too
MACHINE_INLINE void SetEntry(u64 table, u64 at, const Value* what) {
    W<u32>(at + 0x10, what->type), W<u64>(at + 0x18, what->v);
    const u32 stamp = R<u32>(table + 0x18);
    W<u32>(table + 0x18, (stamp >> 1 & 0x7ffffff0) | (stamp >> 6 ^ stamp >> 4) << 31);
}
/// A field the table does not have, looked for in its class, the class's class and so on (0x01e9c780, 0x01e9c900), as long as those are plain tables. False: the game's function has to do it
MACHINE_INLINE bool FromClass(u64 global, u64 table, u32 type, u64 key, Two& found, u32 hops = 0) {
    const u32 index_type = R<u32>(global + 0x218);
    const u64 index = R<u64>(global + 0x220);
    for (; hops < 0x20; ++hops) {
        const u64 meta = R<u64>(table + 0x10);
        if (meta == 0) {
            found = {0, 0};
            return true;
        }
        if ((meta & 1) != 0) {
            return false;
        }
        const u64 in = Find(meta, index_type, index);
        if (in == 0 || Is(R<u32>(in + 0x10)) == Nil) {
            found = {0, 0};
            return true;
        }
        if (Is(R<u32>(in + 0x10)) != Table) {
            return false;
        }
        table = R<u64>(in + 0x18);
        if (const u64 at = Find(table, type, key); at != 0 && Is(R<u32>(at + 0x10)) != Nil) {
            found = {R<u32>(at + 0x10), R<u64>(at + 0x18)};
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

/// The machine's loop. How::Check: one command, then out with where it stands
template <How how>
MACHINE __attribute__((noinline)) u64 Run(const u64 L, const u32* pc, s64 depth, Stop* stop) {
    static const void* const ways[Kinds] = {
        &&getfield, &&test, &&call_script, &&call_game, &&equal, &&equal, &&getglobal, &&move, &&self, &&leave, &&gettable_s, &&gettable_n, &&copy, &&loadbool, &&tforloop, &&setfield, // 0
        &&settable_s, &&settable_s, &&settable_n, &&settable_n, &&copy, &&copy, &&tailcall_script, &&copy, &&copy, &&loadk, &&loadnil, &&setglobal, &&jump, &&copy, &&copy, &&copy, // 16
        &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&getupvalue, &&setupvalue, &&add, &&add, &&subtract, &&subtract, &&multiply, &&multiply, &&divide, &&divide, // 32
        &&modulo, &&modulo, &&copy, &&copy, &&copy, &&minus, &&negate, &&length, &&less, &&less, &&less_equal, &&less_equal, &&copy, &&testset, &&forprep, &&forloop, // 48
        &&copy, &&copy, &&copy, &&copy, &&tailcall_script, &&call_script, &&setupvalue, &&test, &&negate, &&getfield, &&setfield, &&copy, &&copy, &&copy, &&copy, &&copy, // 64
        &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&getglobal_mem, &&copy, &&copy, &&copy, &&copy, // 80
        &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, // 96
        &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, &&copy, // 112
    };
    const u64 G = R<u64>(L + 0x10);
    Value* base = R<Value*>(L + 0x50);
    u64 function = base[-1].v;
    const Value* constants = R<const Value*>(function + 0x21);
    u32 i = 0;
    Two found;

#define A (i & 0xff)
#define B (i >> 17 & 0xff)
#define C (i >> 8 & 0xff)
#define WIDE(command) static_cast<s64>((command) >> 8 & 0x1ffff)
#define VALUE_B ((i >> 25 & 1) != 0 ? constants + B : base + B)
#define VALUE_C ((i >> 16 & 1) != 0 ? constants + C : base + C)
#define NEXT                                                                                                                                                                                      \
    do {                                                                                                                                                                                          \
        if constexpr (how == How::Check) {                                                                                                                                                        \
            goto one_done;                                                                                                                                                                        \
        }                                                                                                                                                                                         \
        i = *pc++;                                                                                                                                                                                \
        if constexpr (how == How::Count) {                                                                                                                                                        \
            ++c_ours[i >> 25];                                                                                                                                                                    \
        }                                                                                                                                                                                         \
        goto* ways[i >> 25];                                                                                                                                                                      \
    } while (0)
#define MARK W<const u32*>(L + 0x30, pc - 1) // (which command runs: whoever is called may ask)
// The check's second round: what the table pointed to may be gone since the call
#define AFTER_CALL (how == How::Check && stop->answers)
// A text as the key (0x01e85760, 0x01e9f080): the entry is there, or the game's function makes it
#define SETTEXT(in, key, what)                                                                                                                                                                    \
    do {                                                                                                                                                                                          \
        if (!USUAL(Is(in.type) == Table)) {                                                                                                                                                       \
            goto copy;                                                                                                                                                                            \
        }                                                                                                                                                                                         \
        const u64 meta = R<u64>(in.v + 0x10);                                                                                                                                                     \
        if (const u64 at = R<u32>(in.v + 0x1c) != 0xffffffffu && !AFTER_CALL ? Find(in.v, String, key) : 0;                                                                                                      \
            USUAL(at != 0 && (Is(R<u32>(at + 0x10)) != Nil || (meta == 0 && QuietEmpty(G, in.v))) && Quiet(G, in.v, what))) {                                                                     \
            SetEntry(in.v, at, what);                                                                                                                                                             \
            NEXT;                                                                                                                                                                                 \
        }                                                                                                                                                                                         \
        MARK;                                                                                                                                                                                     \
        if constexpr (how == How::Check) {                                                                                                                                                        \
            if (!(meta == 0 ? stop->Ask(asked[SetText], {in.v, L, key, reinterpret_cast<u64>(what)}, found)                                                                                       \
                            : stop->Ask(asked[SetTextClass], {L, in.type, in.v, key, reinterpret_cast<u64>(what), reinterpret_cast<u64>(pc)}, found))) {                                          \
                return 0;                                                                                                                                                                         \
            }                                                                                                                                                                                     \
        } else if (meta == 0) {                                                                                                                                                                   \
            reinterpret_cast<SetTextFn>(asked[SetText])(in.v, L, key, what);                                                                                                                      \
        } else {                                                                                                                                                                                  \
            reinterpret_cast<SetTextClassFn>(asked[SetTextClass])(L, in.type, in.v, key, what, pc);                                                                                               \
        }                                                                                                                                                                                         \
        base = R<Value*>(L + 0x50);                                                                                                                                                               \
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

    i = *pc++;
    if constexpr (how == How::Count) {
        ++c_ours[i >> 25];
    }
    goto* ways[i >> 25];

move : {
    const Value from = base[B];
    Put(base + A, from.type, from.v);
    NEXT;
}
loadk : {
    Copy(base + A, constants + WIDE(i));
    NEXT;
}
loadnil : {
    for (Value *to = base + A, *last = base + B; to <= last; ++to) {
        to->type = Nil;
    }
    NEXT;
}
loadbool : {
    PutBool(base + A, B);
    pc += C;
    NEXT;
}
jump : {
    pc += WIDE(i) - 0xffff;
    NEXT;
}
getupvalue : {
    Copy(base + A, R<const Value*>(R<u64>(function + 0x38 + 8ull * B) + 0x20));
    NEXT;
}
getglobal_mem : { // (the table's stamp has not changed: the value is the one kept among the constants)
    const Value* const kept = constants + WIDE(*pc);
    const u64 globals = R<u64>(function + 0x18);
    if (!USUAL(kept->type == R<u32>(globals + 0x18) && kept->v == globals)) {
        goto getglobal;
    }
    Put(base + A, kept[1].type, kept[1].v);
    ++pc;
    NEXT;
}
getglobal : { // (keeps the value and the table's stamp for the command above)
    const u64 globals = R<u64>(function + 0x18);
    const Value* const key = constants + WIDE(i);
    Value* const kept = const_cast<Value*>(constants) + WIDE(*pc);
    if (const u64 at = Find(globals, key->type, key->v); USUAL(at != 0 && Is(R<u32>(at + 0x10)) != Nil)) {
        const u32 type = R<u32>(at + 0x10);
        const u64 value = R<u64>(at + 0x18);
        Put(kept, R<u32>(globals + 0x18), globals), Put(kept + 1, type, value);
        Put(base + A, type, value);
        ++pc;
        NEXT;
    }
    // a file's own table: the names of all stand in the table its class leads to. Nothing is kept
    const u64 meta = R<u64>(globals + 0x10);
    if (meta != 0) {
        if ((meta & 1) != 0) {
            goto copy;
        }
        const u64 in = Find(meta, R<u32>(G + 0x218), R<u64>(G + 0x220));
        if (in != 0 && Is(R<u32>(in + 0x10)) != Nil) {
            if (Is(R<u32>(in + 0x10)) != Table) {
                goto copy;
            }
            const u64 all = R<u64>(in + 0x18);
            if (const u64 at = Find(all, key->type, key->v); USUAL(at != 0 && Is(R<u32>(at + 0x10)) != Nil)) {
                found = {R<u32>(at + 0x10), R<u64>(at + 0x18)};
            } else if (!FromClass(G, all, key->type, key->v, found, 1)) {
                goto copy;
            }
            kept->v = 0;
            Put(base + A, static_cast<u32>(found.type), found.v);
            ++pc;
            NEXT;
        }
    }
    kept->v = 0, base[A].type = Nil;
    ++pc;
    NEXT;
}
getfield : {
    const Value from = base[B];
    const Value* const key = constants + C;
    if (USUAL(Is(from.type) == Table)) {
        if (const u64 at = Find(from.v, key->type, key->v); USUAL(at != 0 && Is(R<u32>(at + 0x10)) != Nil)) {
            Put(base + A, R<u32>(at + 0x10), R<u64>(at + 0x18));
            pc += 2;
            NEXT;
        }
        if (FromClass(G, from.v, key->type, key->v, found)) {
            Put(base + A, static_cast<u32>(found.type), found.v);
            pc += 2;
            NEXT;
        }
        MARK;
        FIELD(FieldOfClass, from, key->type, key->v);
    } else {
        if (Is(from.type) == Struct) {
            goto copy;
        }
        MARK;
        FIELD(FieldOfObject, from, key->type, key->v);
    }
    base = R<Value*>(L + 0x50);
    Put(base + A, static_cast<u32>(found.type), found.v);
    pc += 2;
    NEXT;
}
self : {
    const Value from = base[B], key = *(VALUE_C);
    if (USUAL(Is(from.type) == Table)) {
        if (const u64 at = Find(from.v, key.type, key.v); at != 0 && Is(R<u32>(at + 0x10)) != Nil) {
            found = {R<u32>(at + 0x10), R<u64>(at + 0x18)};
        } else if (!FromClass(G, from.v, key.type, key.v, found)) {
            Put(base + A + 1, from.type, from.v);
            MARK;
            FIELD(FieldOfClass, from, key.type, key.v);
            base = R<Value*>(L + 0x50);
            Put(base + A, static_cast<u32>(found.type), found.v);
            NEXT;
        }
        Put(base + A + 1, from.type, from.v);
    } else {
        if (Is(from.type) == Struct) {
            goto copy;
        }
        Put(base + A + 1, from.type, from.v);
        MARK;
        FIELD(FieldOfObject, from, key.type, key.v);
        base = R<Value*>(L + 0x50);
    }
    Put(base + A, static_cast<u32>(found.type), found.v);
    NEXT;
}
gettable_s : {
    const Value from = base[B], key = *(VALUE_C);
    if (!USUAL(Is(key.type) == String && Is(from.type) == Table)) {
        goto copy;
    }
    if (const u64 at = Find(from.v, key.type, key.v); USUAL(at != 0 && Is(R<u32>(at + 0x10)) != Nil)) {
        found = {R<u32>(at + 0x10), R<u64>(at + 0x18)};
    } else if (!FromClass(G, from.v, key.type, key.v, found)) {
        goto copy;
    }
    Put(base + A, static_cast<u32>(found.type), found.v);
    pc += 2;
    NEXT;
}
gettable_n : {
    const Value from = base[B];
    const Value* const key = VALUE_C;
    if (!USUAL(Is(key->type) == Number && Is(from.type) == Table)) {
        goto copy;
    }
    const float x = Float(key);
    const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(x)));
    const Value* got;
    if (const Value* const list = R<const Value*>(from.v + 0x28); USUAL(list != nullptr && static_cast<float>(static_cast<s32>(n)) == x && n - 1 < R<u32>(from.v + 0x30))) {
        got = list + (n - 1);
    } else {
        const u64 at = FindNumber(from.v, n, x);
        got = at != 0 ? reinterpret_cast<const Value*>(at + 0x10) : nullptr;
    }
    if (USUAL(got != nullptr && Is(got->type) != Nil)) {
        Put(base + A, got->type, got->v);
    } else if (R<u64>(from.v + 0x10) == 0) {
        Put(base + A, Nil, 0);
    } else {
        goto copy;
    }
    pc += 2;
    NEXT;
}
setfield : {
    const Value in = base[A];
    const Value *const key = constants + B, *const what = VALUE_C;
    SETTEXT(in, key->v, what);
}
settable_s : { // the same with a key from a register
    const Value in = base[A];
    const Value *const key = VALUE_B, *const what = VALUE_C;
    if (!USUAL(Is(key->type) == String)) {
        goto copy;
    }
    SETTEXT(in, key->v, what);
}
setglobal : {
    const Value in{Table, 0, R<u64>(function + 0x18)};
    const Value* const what = base + A;
    SETTEXT(in, constants[WIDE(i)].v, what);
}
settable_n : { // a place inside the table's list (0x01e9f820; no new stamp). A list that starts with one certain text belongs to the game (its references): the game checks more there
    const Value in = base[A];
    const Value *const key = VALUE_B, *const what = VALUE_C;
    if (!USUAL(Is(in.type) == Table && Is(key->type) == Number && R<u64>(in.v + 0x10) == 0 && Quiet(G, in.v, what))) {
        goto copy;
    }
    const float x = Float(key);
    const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(x)));
    Value* const list = R<Value*>(in.v + 0x28);
    if (!USUAL(static_cast<s32>(n) > 0 && static_cast<float>(static_cast<s32>(n)) == x && n - 1 < R<u32>(in.v + 0x30) && list->v != references)) {
        goto copy;
    }
    Put(list + (n - 1), what->type, what->v);
    NEXT;
}
setupvalue : {
    const Value v = base[A];
    const u64 captured = R<u64>(function + 0x38 + 8ull * B);
    if (!USUAL(Quiet(G, captured, &v))) {
        goto copy;
    }
    Put(R<Value*>(captured + 0x20), v.type, v.v);
    NEXT;
}
length : {
    const Value v = base[B];
    if (!USUAL(Is(v.type) == Table)) {
        goto copy;
    }
    PutNumber(base + A, static_cast<float>(static_cast<s64>(static_cast<u32>(table_length(v.v)))));
    NEXT;
}
tforloop : { // one step of ipairs inside the table's list (0x01ea13e0) or of pairs (0x01ea21f0)
    Value* const f = base + A;
    if (!USUAL(C == 2 && Is(f->type) == GameFunction && Is(f[1].type) == Table)) {
        goto copy;
    }
    const u64 step = R<u64>(f->v + 0x10);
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
        goto copy;
    }
    const float x = Float(f + 2);
    const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(x)));
    Value got{Nil, 0, 0};
    if (USUAL(n < R<u32>(f[1].v + 0x30))) {
        got = R<const Value*>(f[1].v + 0x28)[n];
    } else if (const u64 at = FindNumber(f[1].v, n + 1, static_cast<float>(static_cast<s32>(n + 1))); at != 0) {
        got = *reinterpret_cast<const Value*>(at + 0x10);
    }
    Put(f + 4, got.type, got.v);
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
testset : {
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
test : {
    const Value v = base[A];
    const u32 yes = Is(v.type) != Nil && !(Is(v.type) == Bool && static_cast<u32>(v.v) == 0) ? 1 : 0;
    JUMP_IF(yes == C);
    NEXT;
}
minus : {
    const Value* const x = base + B;
    if (!USUAL(Is(x->type) == Number)) {
        goto copy;
    }
    PutNumber(base + A, std::bit_cast<float>(static_cast<u32>(x->v) ^ 0x80000000u));
    NEXT;
}
negate : {
    const Value v = base[B];
    PutBool(base + A, Is(v.type) == Nil || (Is(v.type) == Bool && static_cast<u32>(v.v) == 0) ? 1 : 0);
    NEXT;
}
equal : {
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
        goto copy; // (they may have a function for it)
    } else {
        same = 0;
    }
    JUMP_IF(same == A);
    NEXT;
}
less : {
    const Value *const x = VALUE_B, *const y = VALUE_C;
    if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {
        goto copy;
    }
    const u32 yes = !(Float(x) >= Float(y));
    JUMP_IF(yes == A);
    NEXT;
}
less_equal : {
    const Value *const x = VALUE_B, *const y = VALUE_C;
    if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {
        goto copy;
    }
    const u32 yes = !(Float(x) > Float(y));
    JUMP_IF(yes == A);
    NEXT;
}
#define ARITHMETIC(name, sign)                                                                                                                                                                    \
    name : {                                                                                                                                                                                      \
        const Value *const x = VALUE_B, *const y = VALUE_C;                                                                                                                                       \
        if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {                                                                                                                             \
            goto copy;                                                                                                                                                                            \
        }                                                                                                                                                                                         \
        PutNumber(base + A, Float(x) sign Float(y));                                                                                                                                              \
        NEXT;                                                                                                                                                                                     \
    }
    ARITHMETIC(add, +)
    ARITHMETIC(subtract, -)
    ARITHMETIC(multiply, *)
    ARITHMETIC(divide, /)
modulo : {
    const Value *const x = VALUE_B, *const y = VALUE_C;
    if (!USUAL(Is(x->type) == Number && Is(y->type) == Number)) {
        goto copy;
    }
    const __m128 a = _mm_set_ss(Float(x)), b = _mm_set_ss(Float(y));
    PutNumber(base + A, _mm_cvtss_f32(_mm_sub_ss(a, _mm_mul_ss(_mm_round_ss(a, _mm_div_ss(a, b), 9), b))));
    NEXT;
}
forprep : {
    Value* const f = base + A;
    if (!USUAL(Is(f[0].type) == Number && Is(f[1].type) == Number && Is(f[2].type) == Number)) {
        goto copy;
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
}
forloop : {
    Value* const f = base + A;
    if (const s32 left = static_cast<s32>(f[1].v); left > 0) {
        f[1].v = static_cast<u64>(static_cast<s64>(left - 1));
        const float x = Float(f) + Float(f + 2);
        PutNumber(f, x), PutNumber(f + 3, x);
        pc += WIDE(i) - 0xffff;
    }
    NEXT;
}
call_script : {
    Value* const f = base + A;
    if (!USUAL(Is(f->type) == ScriptFunction && B != 0)) {
        goto copy;
    }
    const u64 to = f->v;
    const u32 room = R<u16>(to + 0x31), wanted = R<u8>(to + 0x34);
    Record* const r = R<Record*>(L + 0x28) + 1;
    Value* end = f + B;
    if (!USUAL(reinterpret_cast<u64>(r) != R<u64>(L + 0x20) && R<u64>(L + 0x58) >= reinterpret_cast<u64>(end + room + 1) && (R<u8>(to + 0x33) & 2) == 0)) {
        goto copy;
    }
    W<Record*>(L + 0x28, r);
    r->base = base, r->a = 0, r->further = 0, r->results = static_cast<s32>(C) - 1, r->pc = pc;
    base = f + 1;
    W<Value*>(L + 0x50, base);
    for (Value* const last = base + wanted; end < last; ++end) {
        end->type = Nil;
    }
    W<Value*>(L + 0x48, base + room);
    function = to, constants = R<const Value*>(to + 0x21), pc = R<const u32*>(to + 0x29);
    ++depth;
    NEXT;
}
tailcall_script : { // the called function takes the place of the running one
    const Value* from = base + A;
    if (!USUAL(Is(from->type) == ScriptFunction && B != 0 && (R<u8>(function + 0x20) == 0 || R<u64>(L + 0x68) == 0))) {
        goto copy;
    }
    const u64 to = from->v;
    const u32 room = R<u16>(to + 0x31), wanted = R<u8>(to + 0x34);
    Record* const r = R<Record*>(L + 0x28);
    Value* const start = base - r->further;
    Value* put = start - 1;
    if (!USUAL((R<u8>(to + 0x33) & 2) == 0 && R<u64>(L + 0x58) >= reinterpret_cast<u64>(put + B + room + 1))) {
        goto copy;
    }
    ++r->a, r->further = 0;
    for (const Value* const last = from + B; from != last;) {
        Copy(put++, from++);
    }
    base = start;
    for (Value* const last = base + wanted; put < last; ++put) {
        put->type = Nil;
    }
    W<Value*>(L + 0x50, base), W<Value*>(L + 0x48, base + room);
    function = to, constants = R<const Value*>(to + 0x21), pc = R<const u32*>(to + 0x29);
    NEXT;
}
call_game : {
    Value* const f = base + A;
    if (!USUAL(Is(f->type) == GameFunction && B != 0)) {
        goto copy;
    }
    const u64 to = f->v;
    Record* r = R<Record*>(L + 0x28) + 1;
    Value* const end = f + B;
    if (!USUAL(reinterpret_cast<u64>(r) != R<u64>(L + 0x20) && static_cast<s32>((R<u64>(L + 0x58) - reinterpret_cast<u64>(end)) >> 4) > 0x13 && R<s32>(L + 0x98) < 0x80)) {
        goto copy;
    }
    MARK;
    W<Record*>(L + 0x28, r);
    r->base = base, r->a = 0, r->further = 0, r->results = static_cast<s32>(C) - 1, r->pc = pc;
    W<Value*>(L + 0x50, f + 1), W<Value*>(L + 0x48, end);
    const u32 statistics = R<u32>(L + 0xc4);
    W<u32>(L + 0xc4, 0);
    W<s32>(L + 0x98, R<s32>(L + 0x98) + 1);
    s32 got;
    if constexpr (how == How::Check) {
        if (!stop->Ask(R<u64>(to + 0x10), {to}, found)) {
            return 0;
        }
        got = static_cast<s32>(found.type);
    } else {
        got = R<GameFn>(to + 0x10)(L);
    }
    if (!USUAL(got <= static_cast<s32>((R<u64>(L + 0x48) - R<u64>(L + 0x50)) >> 4))) { // (more results than there are: the game stops with a text)
        __builtin_trap();
    }
    W<s32>(L + 0x98, R<s32>(L + 0x98) - 1);
    if (R<s32>(L + 0xc4) != -500) {
        W<u32>(L + 0xc4, statistics);
    }
    if (got < 0) { // (a coroutine rests)
        if constexpr (how == How::Check) {
            stop->what = Stop::Over, stop->result = static_cast<u32>(got);
        }
        return static_cast<u32>(got);
    }
    r = R<Record*>(L + 0x28);
    Value* to_value = R<Value*>(L + 0x50) - 1;
    const Value* from = R<const Value*>(L + 0x48) - got;
    const u32 results = static_cast<u32>(r->results), n = std::min(results, static_cast<u32>(got));
    for (u32 k = 0; k < n; ++k) {
        Copy(to_value++, from++);
    }
    base = r->base;
    if (results != 0xffffffffu) {
        Value* const top = base + R<u16>(base[-1].v + 0x31);
        for (; to_value < top; ++to_value) {
            to_value->type = Nil;
        }
        to_value = top;
    }
    W<Record*>(L + 0x28, r - 1), W<Value*>(L + 0x50, base), W<Value*>(L + 0x48, to_value);
    NEXT;
}
leave : { // RETURN
    if (!USUAL(R<u8>(function + 0x20) == 0 || R<u64>(L + 0x68) == 0)) {
        goto copy;
    }
    const Value* from = base + A;
    if (depth <= 0) { // the function the loop was called for
        MARK;
        u32 n = B - 1;
        if (B != 0) {
            W<const Value*>(L + 0x48, from + n);
        } else {
            n = static_cast<u32>((R<u64>(L + 0x48) - reinterpret_cast<u64>(from)) >> 4);
        }
        if constexpr (how == How::Check) {
            stop->what = Stop::Over, stop->result = n, stop->pc = pc, stop->depth = depth;
        }
        return n;
    }
    Record* const r = R<Record*>(L + 0x28);
    const u32 there = static_cast<u32>((R<u64>(L + 0x48) - reinterpret_cast<u64>(from)) >> 4), results = static_cast<u32>(r->results);
    const u32 n = std::min(std::min(B - 1, there), results);
    Value* to = base - 1 - r->further;
    for (u32 k = 0; k < n; ++k) {
        Copy(to++, from++);
    }
    base = r->base, pc = r->pc;
    function = base[-1].v;
    if (results != 0xffffffffu) {
        Value* const top = base + r->further + R<u16>(function + 0x31);
        for (; to < top; ++to) {
            to->type = Nil;
        }
    }
    W<Value*>(L + 0x50, base), W<Value*>(L + 0x48, to), W<Record*>(L + 0x28, r - 1);
    constants = R<const Value*>(function + 0x21);
    --depth;
    NEXT;
}
copy : { // the game's own code for this command
    if constexpr (how == How::Check) {
        stop->what = Stop::NotOurs;
        return 0;
    }
    if constexpr (how == How::Count) {
        --c_ours[i >> 25], ++c_copy[i >> 25];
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
    base = R<Value*>(L + 0x50), pc = o.pc, depth = static_cast<s64>(o.depth);
    function = base[-1].v, constants = R<const Value*>(function + 0x21);
    NEXT;
}
one_done:
    if constexpr (how == How::Check) {
        stop->what = Stop::Done, stop->pc = pc, stop->depth = depth;
    }
    return 0;
#undef A
#undef B
#undef C
#undef WIDE
#undef VALUE_B
#undef VALUE_C
#undef NEXT
#undef MARK
#undef JUMP_IF
#undef FIELD
#undef SETTEXT
#undef AFTER_CALL
#undef ARITHMETIC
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
    u64 function = 0, patched = 0; ///< the call ours stands at; the game function object that leads to `CallOnce` for this one time
    Arguments arguments{};
    Two answer{};
    u32 command = 0;
    const u32* at = nullptr;
    bool called = false, over = false; ///< the call was made; its memory behind it is kept
};
thread_local std::vector<std::unique_ptr<Level>> levels;
thread_local u32 levels_used = 0;
thread_local Level* waiting = nullptr; ///< the run whose command is in the copy just now and will call
void Differs(u32 command, u64 where, u64 theirs, u64 ours, const u32* pc) {
    if (++c_different == 1) {
        first_different = {command >> 25, command, where, theirs, ours, reinterpret_cast<u64>(pc)};
    }
}
/// `with_command`: the command's place (+ 0x30) counts too. It is kept up only where somebody can ask for it: at a call
void Compare(const Level& v, const Memory::Shot& theirs, const Memory::Shot& ours, bool with_command, u32 kind) {
    size_t at = 0;
    for (u32 i = 0; i < v.memory.n; ++i) {
        for (u32 k = 0; k < v.memory.pieces[i].bytes; k += 4) {
            u32 a, b;
            std::memcpy(&a, theirs.data() + at + k, 4), std::memcpy(&b, ours.data() + at + k, 4);
            if (a != b && (with_command || i != 0 || (k != 0x30 && k != 0x34))) {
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
    if (R<u64>(v->state + 0x60) != word(0x60) || R<u64>(v->state + 0x18) != word(0x18) || R<u64>(v->state + 0x48) > registers.at + registers.bytes) {
        return;
    }
    v->answer = answer, v->over = true;
    v->memory.Take(v->behind_call);
}
s32 PS4_SYSV_ABI CallOnce(u64 state) {
    Level* const v = waiting;
    const u64 object = v->patched, function = v->function;
    W<u64>(object + 0x10, function);
    BeforeCall(function, {object}, 0);
    v->patched = 0;
    const s32 got = reinterpret_cast<GameFn>(function)(state);
    BehindCall(v, {static_cast<u32>(got), 0});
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
template <u32 Which, class F>
struct Once;
template <u32 Which, class Answer, class... Of>
struct Once<Which, Answer(PS4_SYSV_ABI*)(Of...)> {
    static Answer PS4_SYSV_ABI Go(Of... arguments) {
        const auto function = reinterpret_cast<Answer(PS4_SYSV_ABI*)(Of...)>(asked[Which]);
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
void Unpatch(Level& v) {
    if (v.patched != 0) { // (never seen: the game's code left before the call)
        W<u64>(v.patched + 0x10, v.function);
        v.patched = 0;
    }
}
MACHINE __attribute__((noinline)) u64 RunChecked(u64 L, const u32* pc, s64 depth) {
    const u64 frame = reinterpret_cast<u64>(__builtin_frame_address(0));
    while (levels_used > 0 && levels[levels_used - 1]->frame <= frame) { // (an error went past them)
        Unpatch(*levels[--levels_used]);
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
        while (levels_used > mine + 1) {
            Unpatch(*levels[--levels_used]);
        }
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
        const Value* const base = R<const Value*>(L + 0x50);
        const Record* const r = R<const Record*>(L + 0x28);
        v.memory.n = 0, v.command = command, v.at = at, v.called = v.over = false, v.function = v.patched = 0;
        const u64 first = reinterpret_cast<u64>(o.depth != 0 && static_cast<s64>(o.depth) > 0 ? std::min(r->base, const_cast<Value*>(base)) - 1 : base - 1);
        // (the function's registers, the called one's, and some room for a function of the game)
        const Value& f = base[command & 0xff];
        const u32 room = Is(f.type) == ScriptFunction ? R<u16>(f.v + 0x31) : 0;
        const u64 last = std::max(R<u64>(L + 0x48), reinterpret_cast<u64>(base + R<u16>(base[-1].v + 0x31) + room + 1)) + 0x400;
        v.memory.Add(L, 0x100);
        v.memory.Add(reinterpret_cast<u64>(r - 1), 3 * sizeof(Record));
        v.memory.Add(first, std::min(R<u64>(L + 0x58), last) - first);
        if (kind == 6 || kind == 91) {
            v.memory.Add(R<u64>(base[-1].v + 0x21) + ((at[1] >> 8 & 0x1ffffull) << 4), 0x20);
        }
        if (kind == 39 || kind == 70) {
            v.memory.Add(R<u64>(R<u64>(base[-1].v + 0x38 + 8ull * (command >> 17 & 0xff)) + 0x20), 0x10);
        }
        if (kind == 27) {
            const u64 globals = R<u64>(base[-1].v + 0x18);
            v.memory.Add(globals, 0x40);
            if (const u64 entry = Find(globals, String, R<const Value*>(base[-1].v + 0x21)[command >> 8 & 0x1ffff].v); entry != 0) {
                v.memory.Add(entry, 0x20);
            }
        }
        if ((kind == 18 || kind == 19) && Is(f.type) == Table) {
            const Value* const from = kind == 18 ? base : R<const Value*>(base[-1].v + 0x21);
            v.memory.Add(f.v, 0x40);
            if (const u32 n = static_cast<u32>(_mm_cvttss_si32(_mm_set_ss(Float(from + (command >> 17 & 0xff))))) - 1; n < R<u32>(f.v + 0x30)) {
                v.memory.Add(R<u64>(f.v + 0x28) + 16ull * n, 0x10);
            }
        }
        if (((kind >= 15 && kind <= 17) || kind == 74) && Is(f.type) == Table) {
            const Value* const from = kind == 16 ? base : R<const Value*>(base[-1].v + 0x21);
            const u64 table = f.v, key = from[command >> 17 & 0xff].v;
            v.memory.Add(table, 0x40);
            if (const u64 entry = Find(table, String, key); entry != 0) {
                v.memory.Add(entry, 0x20);
            }
        }
        v.memory.Take(v.input);
        Stop stop{.level = &v, .answers = false, .answered = false};
        (void)Run<How::Check>(L, at, static_cast<s64>(o.depth), &stop);
        if (stop.what == Stop::NotOurs) {
            ++c_copy[kind];
        } else {
            ++c_ours[kind];
            if (stop.what != Stop::Asks) {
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
        if (stop.what == Stop::Asks) {
            waiting = &v;
            if (kind == 3) {
                v.patched = v.arguments[0];
                W<u64>(v.patched + 0x10, reinterpret_cast<u64>(&CallOnce));
            }
        }
        const u64 result = game();
        if (stop.what == Stop::NotOurs) {
        } else {
            ++c_checked;
            bool compare = stop.what != Stop::Asks;
            if (!compare) {
                Unpatch(v);
                if (!v.called) {
                    Differs(command, 9, 0, v.function, at);
                } else if (v.over) {
                    v.memory.Take(v.end), v.memory.Back(v.input);
                    stop.answers = true;
                    (void)Run<How::Check>(L, at, static_cast<s64>(depth_before), &stop);
                    v.memory.Take(v.ours), v.memory.Back(v.end);
                    compare = stop.answered; // (not: the call itself has put the field into the table)
                }
                ++(compare ? c_behind : c_not_behind);
            }
            if (compare) {
                if ((o.running == 0) != (stop.what == Stop::Over) ||
                    (o.running == 0 ? static_cast<u32>(result) != static_cast<u32>(stop.result) : o.pc != stop.pc || static_cast<s64>(o.depth) != stop.depth)) {
                    Differs(command, 2, reinterpret_cast<u64>(o.pc), reinterpret_cast<u64>(stop.pc), at);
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
    const u64 G = R<u64>(L + 0x10);
    if (!on.load(std::memory_order_relaxed) || R<u64>(G + 0x498) != 0 || R<u64>(G + 0x4a0) != 0) { // (a debugger, the profiler)
        ++c_game_runs;
        static const LoopFn game = reinterpret_cast<LoopFn>(GuestHooks::OriginalEntry("HksExecute")); // (the first scripts run long before the part can be switched on)
        return game(L, pc, depth);
    }
    ++c_runs;
    switch (mode.load(std::memory_order_relaxed)) {
    case 0:
        return Run<How::Fast>(L, pc, depth, nullptr);
    case 1:
        return Run<How::Count>(L, pc, depth, nullptr);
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
        game_loop = reinterpret_cast<LoopFn>(GuestHooks::OriginalEntry("HksExecute"));
        for (u32 i = 0; i < Askeds; ++i) {
            asked[i] = Global(AskedPlaces[i].ghidra);
        }
        Point();
        table_length = reinterpret_cast<LengthFn>(Global(0x01ea24e0)), next_of_list = Global(0x01ea13e0);
        table_next = reinterpret_cast<NextFn>(Global(0x01e85ba0)), next_of_table = Global(0x01ea21f0), references = Global(0x069f4200);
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
    return j;
}

} // namespace Core::NewEngine::Machine
