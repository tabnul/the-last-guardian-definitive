// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: sound manager. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/recursive_lock.h"

namespace Core::Binding {

/// filled by the sound library
struct ListenerState {
    u8 unused_000[0x2c];
    u32 usable;
    u8 unused_030[0xd8];
};
static_assert(offsetof(ListenerState, usable) == 0x2c);
static_assert(sizeof(ListenerState) == 0x108);

struct SoundManager {
    u8 unused_000[0x28];
    u64 placements; ///< first PlacementItem
    u8 unused_030[0x30];
    u64 tickers; ///< first SoundTicker
    u8 unused_068[0x30];
    u64 banks; ///< first SoundBankItem
    u8 unused_0a0[0x30];
    u64 voice_banks; ///< first VoiceBankItem
    u8 unused_0d8[0x20];
    GameArray one_shot_voices; ///< of OneShotVoice
    u8 unused_110[0x1c];
    float master_volume;
    u8 raise_requests[2]; ///< either one = short_fade goes up
    u8 unused_132[0x2];
    float short_fade; ///< 0 to 0.1
    u8 raise_on; ///< the raise_requests as last handed on
    u8 unused_139[0x3];
    u32 under_water;
    u8 unused_140[0x20];
    u64 listener; ///< the SoundListener, 0 = the one of the world
    u8 unused_168[0x8];
    RecursiveLock lock;
    u32 lock_wanted; ///< 1 while a sound worker passes through the lock
    u8 unused_18c[0x4];
    ListenerState listener_state;
    u64 bank_records; ///< first BankRecord
    u64 voice_bank_records; ///< first VoiceBankRecord
    u64 voice_records; ///< first VoiceRecord
    u64 placement_records; ///< first PlacementRecord
    u8 unused_2b8[0x28];
    u64 ticker_hook; ///< function told of every ticker, 0 = the manager's own
    u8 unused_2e8[0x4];
    float slow_fade; ///< goes down while the listener is in slow motion
    float fast_fade; ///< 0.3 to 1
    float panner_angle;
    float panner_distance;
    u32 sent_scene; ///< name id last given to the sound library
    u32 sent_mode;
    /// [1] = lift, [2] = under water, [3] = slow, [4] = wind, [5] = wind against, [6] = panner angle, [7] = panner distance
    float sent_parameters[8];
};
static_assert(offsetof(SoundManager, placements) == 0x28);
static_assert(offsetof(SoundManager, tickers) == 0x60);
static_assert(offsetof(SoundManager, banks) == 0x98);
static_assert(offsetof(SoundManager, voice_banks) == 0xd0);
static_assert(offsetof(SoundManager, one_shot_voices) == 0xf8);
static_assert(offsetof(SoundManager, master_volume) == 0x12c);
static_assert(offsetof(SoundManager, raise_requests) == 0x130);
static_assert(offsetof(SoundManager, short_fade) == 0x134);
static_assert(offsetof(SoundManager, raise_on) == 0x138);
static_assert(offsetof(SoundManager, under_water) == 0x13c);
static_assert(offsetof(SoundManager, listener) == 0x160);
static_assert(offsetof(SoundManager, lock) == 0x170);
static_assert(offsetof(SoundManager, lock_wanted) == 0x188);
static_assert(offsetof(SoundManager, listener_state) == 0x190);
static_assert(offsetof(SoundManager, bank_records) == 0x298);
static_assert(offsetof(SoundManager, voice_bank_records) == 0x2a0);
static_assert(offsetof(SoundManager, voice_records) == 0x2a8);
static_assert(offsetof(SoundManager, placement_records) == 0x2b0);
static_assert(offsetof(SoundManager, ticker_hook) == 0x2e0);
static_assert(offsetof(SoundManager, slow_fade) == 0x2ec);
static_assert(offsetof(SoundManager, fast_fade) == 0x2f0);
static_assert(offsetof(SoundManager, panner_angle) == 0x2f4);
static_assert(offsetof(SoundManager, panner_distance) == 0x2f8);
static_assert(offsetof(SoundManager, sent_scene) == 0x2fc);
static_assert(offsetof(SoundManager, sent_mode) == 0x300);
static_assert(offsetof(SoundManager, sent_parameters) == 0x304);

/// start of the records the manager keeps for its items
struct ManagerRecord {
    u64 functions;
    u32 dropped; ///< 1 = the next clean-up takes it away
    s32 handle; ///< of the sound library, -1 = none
    u64 back; ///< address of the list head or next field before it
    u64 next;
};
static_assert(offsetof(ManagerRecord, functions) == 0x0);
static_assert(offsetof(ManagerRecord, dropped) == 0x8);
static_assert(offsetof(ManagerRecord, handle) == 0xc);
static_assert(offsetof(ManagerRecord, back) == 0x10);
static_assert(offsetof(ManagerRecord, next) == 0x18);
static_assert(sizeof(ManagerRecord) == 0x20);

struct BankRecord {
    ManagerRecord base;
    u32 is_loaded;
    u32 is_started;
};
static_assert(offsetof(BankRecord, base) == 0x0);
static_assert(offsetof(BankRecord, is_loaded) == 0x20);
static_assert(offsetof(BankRecord, is_started) == 0x24);
static_assert(sizeof(BankRecord) == 0x28);

struct VoiceBankRecord {
    ManagerRecord base;
    u8 unused_020[0x64];
    u32 users; ///< number of VoiceRecords that use it
};
static_assert(offsetof(VoiceBankRecord, base) == 0x0);
static_assert(offsetof(VoiceBankRecord, users) == 0x84);
static_assert(sizeof(VoiceBankRecord) == 0x88);

struct VoiceRecord {
    ManagerRecord base;
    u64 bank; ///< the VoiceBankRecord
    u32 play_id;
    u32 play_state;
    u32 flags;
    u32 play_word;
    u8 unused_038[0x8];
};
static_assert(offsetof(VoiceRecord, base) == 0x0);
static_assert(offsetof(VoiceRecord, bank) == 0x20);
static_assert(offsetof(VoiceRecord, play_id) == 0x28);
static_assert(offsetof(VoiceRecord, play_state) == 0x2c);
static_assert(offsetof(VoiceRecord, flags) == 0x30);
static_assert(offsetof(VoiceRecord, play_word) == 0x34);
static_assert(sizeof(VoiceRecord) == 0x40);

struct PlacementRecord {
    ManagerRecord base;
    float rows[0x10]; ///< the matrix
    float position[4];
    float velocity[4];
    u32 item_word;
    float level;
    u8 unused_088[0x8];
};
static_assert(offsetof(PlacementRecord, base) == 0x0);
static_assert(offsetof(PlacementRecord, rows) == 0x20);
static_assert(offsetof(PlacementRecord, position) == 0x60);
static_assert(offsetof(PlacementRecord, velocity) == 0x70);
static_assert(offsetof(PlacementRecord, item_word) == 0x80);
static_assert(offsetof(PlacementRecord, level) == 0x84);
static_assert(sizeof(PlacementRecord) == 0x90);

struct SoundFile {
    u8 unused_000[0x28];
    u64 data;
    u32 size;
};
static_assert(offsetof(SoundFile, data) == 0x28);
static_assert(offsetof(SoundFile, size) == 0x30);

struct SoundBankItem {
    u8 unused_000[0x28];
    u64 next;
    u8 unused_030[0x8];
    u64 file; ///< the SoundFile
    u32 first_name; ///< of the bank's two starting sounds; ids in the name table
    u32 second_name;
    u32 start_wanted;
    u8 unused_04c[0x4];
    u64 record; ///< the BankRecord
};
static_assert(offsetof(SoundBankItem, next) == 0x28);
static_assert(offsetof(SoundBankItem, file) == 0x38);
static_assert(offsetof(SoundBankItem, first_name) == 0x40);
static_assert(offsetof(SoundBankItem, second_name) == 0x44);
static_assert(offsetof(SoundBankItem, start_wanted) == 0x48);
static_assert(offsetof(SoundBankItem, record) == 0x50);

struct VoiceBankItem {
    u8 unused_000[0x28];
    u64 next;
    u8 unused_030[0x8];
    u64 file; ///< the SoundFile
    u64 bank; ///< filled when the record is made
    u64 record; ///< the VoiceBankRecord
};
static_assert(offsetof(VoiceBankItem, next) == 0x28);
static_assert(offsetof(VoiceBankItem, file) == 0x38);
static_assert(offsetof(VoiceBankItem, bank) == 0x40);
static_assert(offsetof(VoiceBankItem, record) == 0x48);

struct PlacementItem {
    u8 unused_000[0x28];
    u64 object; ///< the SceneNode it follows
    u8 unused_030[0x8];
    u64 next;
    u8 unused_040[0x8];
    u64 record; ///< the PlacementRecord
    u32 item_word;
    float level;
    u32 turned;
};
static_assert(offsetof(PlacementItem, object) == 0x28);
static_assert(offsetof(PlacementItem, next) == 0x38);
static_assert(offsetof(PlacementItem, record) == 0x48);
static_assert(offsetof(PlacementItem, item_word) == 0x50);
static_assert(offsetof(PlacementItem, level) == 0x54);
static_assert(offsetof(PlacementItem, turned) == 0x58);

struct SoundTicker {
    u8 unused_000[0x38];
    u64 next;
};
static_assert(offsetof(SoundTicker, next) == 0x38);

struct OneShotVoice {
    u64 owner; ///< the VoiceBankItem
    u32 sound_name; ///< id in the name table, 0 = the first sound
    float gain;
    u64 voice; ///< the VoiceRecord
    u8 unused_018[0x8];
};
static_assert(offsetof(OneShotVoice, owner) == 0x0);
static_assert(offsetof(OneShotVoice, sound_name) == 0x8);
static_assert(offsetof(OneShotVoice, gain) == 0xc);
static_assert(offsetof(OneShotVoice, voice) == 0x10);
static_assert(sizeof(OneShotVoice) == 0x20);

/// what a voice or an effect is started with
struct EffectStart {
    u64 owner; ///< the object the start belongs to
    u64 second_owner; ///< cleared by our code
    float position[4];
    float direction[3];
    u32 aim_word; ///< copied next to the direction as a whole word
    u32 strength;
    u8 unused_034[0xc];
    u64 first_object;
    u64 second_object;
    u8 unused_050[0x8];
    u32 effect_number; ///< all bits set: none yet
    u8 unused_05c[0x14];
    u64 emitter_words[2]; ///< copied from the emitter
    u32 emitter_last_word;
    u8 unused_084[0x14];
    u32 allocator_index;
    u8 unused_09c[0x14];
};
static_assert(offsetof(EffectStart, owner) == 0x0);
static_assert(offsetof(EffectStart, second_owner) == 0x8);
static_assert(offsetof(EffectStart, position) == 0x10);
static_assert(offsetof(EffectStart, direction) == 0x20);
static_assert(offsetof(EffectStart, aim_word) == 0x2c);
static_assert(offsetof(EffectStart, strength) == 0x30);
static_assert(offsetof(EffectStart, first_object) == 0x40);
static_assert(offsetof(EffectStart, second_object) == 0x48);
static_assert(offsetof(EffectStart, effect_number) == 0x58);
static_assert(offsetof(EffectStart, emitter_words) == 0x70);
static_assert(offsetof(EffectStart, emitter_last_word) == 0x80);
static_assert(offsetof(EffectStart, allocator_index) == 0x98);
static_assert(sizeof(EffectStart) == 0xb0);

} // namespace Core::Binding
