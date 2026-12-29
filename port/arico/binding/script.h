// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: script. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// a message of a queue as the scripts read it: a GameMessage with one more field
struct ScriptMessage {
    u8 unused_000[0x8];
    u32 references;
    u32 name; ///< interned name: the kind of message
    u32 object_name; ///< interned name
    u32 argument_name; ///< interned name
    u32 value;
};
static_assert(offsetof(ScriptMessage, references) == 0x8);
static_assert(offsetof(ScriptMessage, name) == 0xc);
static_assert(offsetof(ScriptMessage, object_name) == 0x10);
static_assert(offsetof(ScriptMessage, argument_name) == 0x14);
static_assert(offsetof(ScriptMessage, value) == 0x18);

/// one console command of a script
struct ScriptCommand {
    u8 text[0x100];
    s32 exit_code; ///< wanted when the command fails; 0: none
};
static_assert(offsetof(ScriptCommand, text) == 0x0);
static_assert(offsetof(ScriptCommand, exit_code) == 0x100);
static_assert(sizeof(ScriptCommand) == 0x104);

struct DebugBuffer {
    u8 bytes[0x2c00];
};
static_assert(offsetof(DebugBuffer, bytes) == 0x0);
static_assert(sizeof(DebugBuffer) == 0x2c00);

struct ScriptManager {
    u8 unused_000[0x8];
    u64 mutex;
    u64 lock_owner; ///< thread that holds the mutex
    u32 lock_depth;
    u8 unused_01c[0x4];
    u64 vm_holder; ///< address of the VmHolder
    u8 unused_028[0x10];
    ScriptCommand commands[0x10]; ///< ring
    u32 commands_read;
    u32 commands_written;
    u32 commands_lock;
    u8 unused_1084[0x1c];
    u64 message_queue; ///< address of the queue
    u8 unused_10a8[0x8];
    DebugBuffer debug_buffers[2];
    u32 debug_size;
    u32 debug_half; ///< which debug buffer is being filled
    u8 unused_68b8[0x838];
    GameArray timers; ///< addresses of TimedCallback
    u8 unused_7108[0x20];
    u32 paused; ///< set while Tick runs in a paused game
};
static_assert(offsetof(ScriptManager, mutex) == 0x8);
static_assert(offsetof(ScriptManager, lock_owner) == 0x10);
static_assert(offsetof(ScriptManager, lock_depth) == 0x18);
static_assert(offsetof(ScriptManager, vm_holder) == 0x20);
static_assert(offsetof(ScriptManager, commands) == 0x38);
static_assert(offsetof(ScriptManager, commands_read) == 0x1078);
static_assert(offsetof(ScriptManager, commands_written) == 0x107c);
static_assert(offsetof(ScriptManager, commands_lock) == 0x1080);
static_assert(offsetof(ScriptManager, message_queue) == 0x10a0);
static_assert(offsetof(ScriptManager, debug_buffers) == 0x10b0);
static_assert(offsetof(ScriptManager, debug_size) == 0x68b0);
static_assert(offsetof(ScriptManager, debug_half) == 0x68b4);
static_assert(offsetof(ScriptManager, timers) == 0x70f0);
static_assert(offsetof(ScriptManager, paused) == 0x7128);

struct VmHolder {
    u8 unused_000[0x8];
    u64 state; ///< address of the Lua state (ScriptVm)
};
static_assert(offsetof(VmHolder, state) == 0x8);

/// the game's Lua state
struct ScriptVm {
    u8 unused_000[0x10];
    u64 globals_record; ///< address of the ScriptGlobals
    u8 unused_018[0x30];
    u64 stack_top; ///< address of the first free ScriptValue
    u64 stack_base; ///< address of the first ScriptValue
    u8 unused_058[0x18];
    u32 globals_type; ///< type of the table of globals
    u8 unused_074[0x4];
    u64 globals; ///< address of the table of globals
    u8 unused_080[0x44];
    u32 status;
};
static_assert(offsetof(ScriptVm, globals_record) == 0x10);
static_assert(offsetof(ScriptVm, stack_top) == 0x48);
static_assert(offsetof(ScriptVm, stack_base) == 0x50);
static_assert(offsetof(ScriptVm, globals_type) == 0x70);
static_assert(offsetof(ScriptVm, globals) == 0x78);
static_assert(offsetof(ScriptVm, status) == 0xc4);

/// one Lua value
struct ScriptValue {
    u32 type;
    u8 unused_004[0x4];
    u64 value;
};
static_assert(offsetof(ScriptValue, type) == 0x0);
static_assert(offsetof(ScriptValue, value) == 0x8);
static_assert(sizeof(ScriptValue) == 0x10);

/// what the Lua states share; the counters are the profiler's
struct ScriptGlobals {
    u8 unused_000[0x1c8];
    ScriptValue registry;
    u8 unused_1d8[0x2c0];
    u64 debug_hook; ///< address of the DebugHook
    u8 unused_4a0[0x8];
    s64 profile_level;
    s64 profile_depth;
    u64 profile_since; ///< time stamp
    u64 level_time;
    u64 depth_time;
    u8 unused_4d0[0x18];
    u32 level_count;
    u32 depth_count;
    u8 unused_4f0[0x68];
    u8 chunk_settings[8]; ///< handed along when a text is loaded as a script; its size is not known
};
static_assert(offsetof(ScriptGlobals, registry) == 0x1c8);
static_assert(offsetof(ScriptGlobals, debug_hook) == 0x498);
static_assert(offsetof(ScriptGlobals, profile_level) == 0x4a8);
static_assert(offsetof(ScriptGlobals, profile_depth) == 0x4b0);
static_assert(offsetof(ScriptGlobals, profile_since) == 0x4b8);
static_assert(offsetof(ScriptGlobals, level_time) == 0x4c0);
static_assert(offsetof(ScriptGlobals, depth_time) == 0x4c8);
static_assert(offsetof(ScriptGlobals, level_count) == 0x4e8);
static_assert(offsetof(ScriptGlobals, depth_count) == 0x4ec);
static_assert(offsetof(ScriptGlobals, chunk_settings) == 0x558);

struct DebugHook {
    u8 unused_000[0x8];
    u64 state; ///< address of the Lua state that called it
    u8 unused_010[0x8];
    u64 target; ///< address of the object that takes the call
    u32 busy;
};
static_assert(offsetof(DebugHook, state) == 0x8);
static_assert(offsetof(DebugHook, target) == 0x18);
static_assert(offsetof(DebugHook, busy) == 0x20);

struct TimedCallback {
    s32 value;
    u32 registry_ref;
    u64 object; ///< address of the counted object handed over
    u32 ready;
};
static_assert(offsetof(TimedCallback, value) == 0x0);
static_assert(offsetof(TimedCallback, registry_ref) == 0x4);
static_assert(offsetof(TimedCallback, object) == 0x8);
static_assert(offsetof(TimedCallback, ready) == 0x10);

/// a ScriptMessage that carries a chunk
struct ScriptLoadMessage {
    u8 unused_000[0x18];
    u64 chunk; ///< the chunk record starts here
};
static_assert(offsetof(ScriptLoadMessage, chunk) == 0x18);

struct BehindPhysicsMessage {
    u8 unused_000[0xc];
    u32 name; ///< interned name: the kind of message
    u8 unused_010[0x10];
    u64 handler_value;
    u32 key;
    u32 arguments[3];
};
static_assert(offsetof(BehindPhysicsMessage, name) == 0xc);
static_assert(offsetof(BehindPhysicsMessage, handler_value) == 0x20);
static_assert(offsetof(BehindPhysicsMessage, key) == 0x28);
static_assert(offsetof(BehindPhysicsMessage, arguments) == 0x2c);

struct EventHub {
    u8 unused_000[0x870];
    u64 handler_chains[0x10]; ///< addresses of the first EventHandlerNode, by the low bits of the key
};
static_assert(offsetof(EventHub, handler_chains) == 0x870);

struct EventHandlerNode {
    u32 key;
    u8 unused_004[0x4];
    u64 function; ///< address of the handler
    u64 next; ///< address of the next node
};
static_assert(offsetof(EventHandlerNode, key) == 0x0);
static_assert(offsetof(EventHandlerNode, function) == 0x8);
static_assert(offsetof(EventHandlerNode, next) == 0x10);

/// one record in the physics manager's command data
struct DebugRecord {
    u64 functions; ///< address of the function table
    u64 record_kind;
    u64 data; ///< address of the debug buffer
    u32 data_size;
    u32 cleared_a;
    u32 entry_bytes;
    u32 kind;
    u32 cleared_b;
};
static_assert(offsetof(DebugRecord, functions) == 0x0);
static_assert(offsetof(DebugRecord, record_kind) == 0x8);
static_assert(offsetof(DebugRecord, data) == 0x10);
static_assert(offsetof(DebugRecord, data_size) == 0x18);
static_assert(offsetof(DebugRecord, cleared_a) == 0x1c);
static_assert(offsetof(DebugRecord, entry_bytes) == 0x20);
static_assert(offsetof(DebugRecord, kind) == 0x24);
static_assert(offsetof(DebugRecord, cleared_b) == 0x28);

} // namespace Core::Binding
