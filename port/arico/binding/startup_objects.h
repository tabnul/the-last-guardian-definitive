// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: objects our own start of the game makes. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "arico/binding/allocator.h"
#include "arico/binding/config_reader.h"
#include "arico/binding/recursive_lock.h"
#include "base/types.h"

namespace Core::Binding {

/// the object that reads the game's files; the start keeps it on its stack (StartUpStack)
struct FileSystemObject {
    struct Slot {
        u32 number; ///< its own place in the list
        u32 cleared;
    };
    u64 functions;
    Slot slots[0x20];
    u32 last_used; ///< 0xffffffff at the start
    u8 unused_10c[0x4];
    RecursiveLock lock;
};
static_assert(sizeof(FileSystemObject::Slot) == 0x8);
static_assert(offsetof(FileSystemObject, slots) == 0x8);
static_assert(offsetof(FileSystemObject, last_used) == 0x108);
static_assert(offsetof(FileSystemObject, lock) == 0x110);
static_assert(sizeof(FileSystemObject) == 0x128);

struct SpillTable {
    u32 cleared_a; ///< all of it is 0 at the start
    u8 unused_004[0x4];
    u8 entries[0x200];
    u32 cleared_b;
    u8 unused_20c[0x4];
    u64 cleared_c;
    u32 cleared_d;
    u8 unused_21c[0x4];
};
static_assert(offsetof(SpillTable, entries) == 0x8);
static_assert(offsetof(SpillTable, cleared_b) == 0x208);
static_assert(offsetof(SpillTable, cleared_c) == 0x210);
static_assert(offsetof(SpillTable, cleared_d) == 0x218);
static_assert(sizeof(SpillTable) == 0x220);

/// the block our start of the game works in, laid out as the game's own stack there
struct StartUpStack {
    u8 unused_00000[0x78];
    u32 config_name; ///< name id of the config object
    u32 config_size; ///< bytes of the memory configuration file
    union {
        MemoryRecord user_records[0x3fa];
        u8 argument_text[0x40]; ///< an argument without its quotes; the length kept free for it is not known
        u64 found_value; ///< what the spill table has for a key
        u64 mutex_attribute; ///< for the lock of the object manager
    };
    u8 unused_12eb8[0x8];
    MemoryRecord default_records[6];
    union {
        ConfigReader reader;
        u64 file_mutex_attribute; ///< for the lock of the file system object
    };
    FileSystemObject file_system;
    u8 record_name[0x108]; ///< the name of the record being read; the length kept free for it is not known
};
static_assert(offsetof(StartUpStack, config_name) == 0x78);
static_assert(offsetof(StartUpStack, config_size) == 0x7c);
static_assert(offsetof(StartUpStack, user_records) == 0x80);
static_assert(offsetof(StartUpStack, argument_text) == 0x80);
static_assert(offsetof(StartUpStack, found_value) == 0x80);
static_assert(offsetof(StartUpStack, mutex_attribute) == 0x80);
static_assert(offsetof(StartUpStack, default_records) == 0x12ec0);
static_assert(offsetof(StartUpStack, reader) == 0x13088);
static_assert(offsetof(StartUpStack, file_mutex_attribute) == 0x13088);
static_assert(offsetof(StartUpStack, file_system) == 0x134d0);
static_assert(offsetof(StartUpStack, record_name) == 0x135f8);
static_assert(sizeof(StartUpStack) == 0x13700);

} // namespace Core::Binding
