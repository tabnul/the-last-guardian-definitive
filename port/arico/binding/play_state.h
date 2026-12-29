// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: play state. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct Hud {
    u8 unused_000[0x2c];
    u32 shows_guides;
    u32 runs_spell;
    u8 unused_034[0x8];
    u32 mode;
    u8 unused_040[0x8];
    float light_measure; ///< what the eye level follows
    u32 modes[4]; ///< [0] = the sound mode
    u32 shown_mode; ///< 0 = hidden, 1 = shown, 2 = shown with the counters' hud_name
    u8 unused_060[0x20];
    u32 debug_overlay; ///< not 0 = the treasure overlay of the developers is on
};
static_assert(offsetof(Hud, shows_guides) == 0x2c);
static_assert(offsetof(Hud, runs_spell) == 0x30);
static_assert(offsetof(Hud, mode) == 0x3c);
static_assert(offsetof(Hud, light_measure) == 0x48);
static_assert(offsetof(Hud, modes) == 0x4c);
static_assert(offsetof(Hud, shown_mode) == 0x5c);
static_assert(offsetof(Hud, debug_overlay) == 0x80);

struct MenuMode {
    u8 unused_000[0x20];
    u32 busy;
    u8 unused_024[0xd4];
    u32 cleared_word;
    s32 mode; ///< 0 none, 7 blocked
    u16 change_wanted;
};
static_assert(offsetof(MenuMode, busy) == 0x20);
static_assert(offsetof(MenuMode, cleared_word) == 0xf8);
static_assert(offsetof(MenuMode, mode) == 0xfc);
static_assert(offsetof(MenuMode, change_wanted) == 0x100);

struct SaveData {
    u8 unused_000[0x24];
    s32 lock;
    u8 unused_028[0x8];
    u64 player_settings; ///< PlayerSettings
    u64 counters; ///< address of the PlayCounters
    u64 save_memory; ///< address of the SaveMemory
    u64 fur_buffer; ///< address of a FurRecordList
    u64 skin_buffer; ///< address of a FurRecordList
    u32 saves_fur; ///< the fur is to be put into the save memory
    u32 restores_fur;
    float sync_countdown; ///< seconds until the save memory is written
};
static_assert(offsetof(SaveData, lock) == 0x24);
static_assert(offsetof(SaveData, player_settings) == 0x30);
static_assert(offsetof(SaveData, counters) == 0x38);
static_assert(offsetof(SaveData, save_memory) == 0x40);
static_assert(offsetof(SaveData, fur_buffer) == 0x48);
static_assert(offsetof(SaveData, skin_buffer) == 0x50);
static_assert(offsetof(SaveData, saves_fur) == 0x58);
static_assert(offsetof(SaveData, restores_fur) == 0x5c);
static_assert(offsetof(SaveData, sync_countdown) == 0x60);

struct PlayCounters {
    u8 unused_000[0x30];
    u32 play_seconds;
    float play_remainder; ///< part of a second
    u64 skin_values; ///< address of floats
    u8 unused_040[0x10];
    float skin_value; ///< for the boy's skin material
    u8 unused_054[0x4];
    float companion_time; ///< seconds times the active companions
    u8 unused_05c[0xc];
    u64 spear_marks; ///< takes the notes about spears that stick
    u8 unused_070[0x25c];
    u32 hud_name; ///< name id; not 0 = the HUD goes to its second mode
    u8 unused_2d0[0x4];
    u32 paint_allowed;
};
static_assert(offsetof(PlayCounters, play_seconds) == 0x30);
static_assert(offsetof(PlayCounters, play_remainder) == 0x34);
static_assert(offsetof(PlayCounters, skin_values) == 0x38);
static_assert(offsetof(PlayCounters, skin_value) == 0x50);
static_assert(offsetof(PlayCounters, companion_time) == 0x58);
static_assert(offsetof(PlayCounters, spear_marks) == 0x68);
static_assert(offsetof(PlayCounters, hud_name) == 0x2cc);
static_assert(offsetof(PlayCounters, paint_allowed) == 0x2d4);

struct PlayerController {
    u8 unused_000[0x38];
    u32 active;
};
static_assert(offsetof(PlayerController, active) == 0x38);

struct UserRecord {
    u8 unused_000[0x8];
    u32 user_id;
};
static_assert(offsetof(UserRecord, user_id) == 0x8);

/// the platform's download progress dialog
struct InstallDialog {
    u8 unused_000[0x8];
    u32 user_id;
    u32 step; ///< 1 wait, 2 open, 3 shown, 4 close
    s32 last_chunk;
    u8 unused_014[0x24];
    u64 semaphore;
    u8 unused_040[0x8];
    u32 answered;
};
static_assert(offsetof(InstallDialog, user_id) == 0x8);
static_assert(offsetof(InstallDialog, step) == 0xc);
static_assert(offsetof(InstallDialog, last_chunk) == 0x10);
static_assert(offsetof(InstallDialog, semaphore) == 0x38);
static_assert(offsetof(InstallDialog, answered) == 0x48);

/// trophies handed one by one to a worker thread
struct TrophyQueue {
    u8 enabled;
    u8 unused_001[0x3];
    s32 ids[0x50]; ///< -1: empty
    u8 unused_144[0x8];
    u32 done_bits[3];
    u8 unused_158[0x4];
    s32 running_id;
    u8 unused_160[0x8];
    u64 semaphore;
    u64 mutex; ///< address of the QueueMutex
    u32 busy;
};
static_assert(offsetof(TrophyQueue, enabled) == 0x0);
static_assert(offsetof(TrophyQueue, ids) == 0x4);
static_assert(offsetof(TrophyQueue, done_bits) == 0x14c);
static_assert(offsetof(TrophyQueue, running_id) == 0x15c);
static_assert(offsetof(TrophyQueue, semaphore) == 0x168);
static_assert(offsetof(TrophyQueue, mutex) == 0x170);
static_assert(offsetof(TrophyQueue, busy) == 0x178);

struct QueueMutex {
    u8 unused_000[0x8];
    u32 held;
};
static_assert(offsetof(QueueMutex, held) == 0x8);

/// the memory that is written to the save file
struct SaveMemory {
    u8 unused_00000[0x52000];
    u8 fur[0x20000]; ///< a copy of the fur buffer
};
static_assert(offsetof(SaveMemory, fur) == 0x52000);

} // namespace Core::Binding
