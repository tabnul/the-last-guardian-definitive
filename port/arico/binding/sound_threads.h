// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: sound threads. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// the part of a sound thread's record that its thread function reads
struct SoundThread {
    u8 unused_000[0x38];
    u64 owner; ///< for the bank loader thread: the BankLoader
    u8 quit_wanted;
};
static_assert(offsetof(SoundThread, owner) == 0x38);
static_assert(offsetof(SoundThread, quit_wanted) == 0x40);

/// one audio output port, as the mixer gets it
struct OutputPort {
    u32 kind; ///< 0 = the main port
    u8 unused_004[0x14];
    u64 buffer; ///< the half of the mix memory to fill
};
static_assert(offsetof(OutputPort, kind) == 0x0);
static_assert(offsetof(OutputPort, buffer) == 0x18);
static_assert(sizeof(OutputPort) == 0x20);

struct OutputPortState {
    u32 state; ///< 2 = ready to play, 3 = being played
    u8 unused_004[0x4];
    s32 handle;
};
static_assert(offsetof(OutputPortState, state) == 0x0);
static_assert(offsetof(OutputPortState, handle) == 0x8);
static_assert(sizeof(OutputPortState) == 0xc);

/// the queue of file work for streamed sound
struct StreamScheduler {
    u8 unused_000[0x98];
    u64 wake_flag; ///< the event flag the stream thread waits on
    u8 unused_0a0[0x60];
    u64 requests; ///< address of the StreamRequest ring
    u32 request_capacity;
    u8 unused_10c[0x4];
    u32 next_request; ///< the entry to read next
    u32 waiting_requests;
    u8 unused_118[0x50];
    u64 open_file; ///< address of the function that opens a file, 0 = none
    u64 close_file;
    u64 read_file;
};
static_assert(offsetof(StreamScheduler, wake_flag) == 0x98);
static_assert(offsetof(StreamScheduler, requests) == 0x100);
static_assert(offsetof(StreamScheduler, request_capacity) == 0x108);
static_assert(offsetof(StreamScheduler, next_request) == 0x110);
static_assert(offsetof(StreamScheduler, waiting_requests) == 0x114);
static_assert(offsetof(StreamScheduler, open_file) == 0x168);
static_assert(offsetof(StreamScheduler, close_file) == 0x170);
static_assert(offsetof(StreamScheduler, read_file) == 0x178);

struct StreamRequest {
    u64 job; ///< the StreamJob
    u32 kind; ///< 0 = open, 1 = close, 2 = read
    u8 unused_00c[0x4];
    u64 read_arguments[3]; ///< passed on to the read function
};
static_assert(offsetof(StreamRequest, job) == 0x0);
static_assert(offsetof(StreamRequest, kind) == 0x8);
static_assert(offsetof(StreamRequest, read_arguments) == 0x10);
static_assert(sizeof(StreamRequest) == 0x28);

struct StreamJob {
    u8 unused_000[0x18];
    u32 result;
    u8 unused_01c[0x4];
    u64 file;
    u64 user_data; ///< passed on to the open, close and read functions
    u64 opened_file; ///< filled by the open function, passed on to the close and read functions
};
static_assert(offsetof(StreamJob, result) == 0x18);
static_assert(offsetof(StreamJob, file) == 0x20);
static_assert(offsetof(StreamJob, user_data) == 0x28);
static_assert(offsetof(StreamJob, opened_file) == 0x30);

/// a link of the loader's lists; the list heads have the same form
struct LoaderListLink {
    u64 next;
    u64 previous;
    u64 item; ///< the record this link lies in, 0 in a list head
};
static_assert(offsetof(LoaderListLink, next) == 0x0);
static_assert(offsetof(LoaderListLink, previous) == 0x8);
static_assert(offsetof(LoaderListLink, item) == 0x10);
static_assert(sizeof(LoaderListLink) == 0x18);

struct BankLoader {
    u8 unused_000[0x20];
    u64 waiting_jobs; ///< address of the first LoaderListLink
    u8 unused_028[0x8];
    u64 done_jobs; ///< address of the first LoaderListLink
    u8 unused_038[0x10];
    u32 lock;
    u8 unused_04c[0x1c];
    u64 bank_memory_size; ///< passed together with BankJob::bank_memory
    u8 unused_070[0x50];
    u64 wake_flag; ///< the event flag the loader thread waits on
};
static_assert(offsetof(BankLoader, waiting_jobs) == 0x20);
static_assert(offsetof(BankLoader, done_jobs) == 0x30);
static_assert(offsetof(BankLoader, lock) == 0x48);
static_assert(offsetof(BankLoader, bank_memory_size) == 0x68);
static_assert(offsetof(BankLoader, wake_flag) == 0xc0);

/// one sound bank to load
struct BankJob {
    u32 kind;
    u8 unused_004[0x4];
    u64 path;
    u64 user_data;
    u64 bank_memory;
    u64 own_block; ///< memory made for this bank alone, when it did not fit in bank_memory
    LoaderListLink link;
    u32 state; ///< 2 = loading, 3 = done
    s32 result;
    u64 bank; ///< the loaded bank, written by the sound library
    u32 bank_extra; ///< written together with it
    u8 options; ///< bit 0 = a block of its own is allowed
};
static_assert(offsetof(BankJob, kind) == 0x0);
static_assert(offsetof(BankJob, path) == 0x8);
static_assert(offsetof(BankJob, user_data) == 0x10);
static_assert(offsetof(BankJob, bank_memory) == 0x18);
static_assert(offsetof(BankJob, own_block) == 0x20);
static_assert(offsetof(BankJob, link) == 0x28);
static_assert(offsetof(BankJob, state) == 0x40);
static_assert(offsetof(BankJob, result) == 0x44);
static_assert(offsetof(BankJob, bank) == 0x48);
static_assert(offsetof(BankJob, bank_extra) == 0x50);
static_assert(offsetof(BankJob, options) == 0x54);

/// the memory the mixer fills: one block a port, each block two halves that are filled in turn
inline constexpr u64 MixHalfBytes = 0x2000;
inline constexpr u64 MixPortBytes = 2 * MixHalfBytes;

} // namespace Core::Binding
