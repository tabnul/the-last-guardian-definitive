// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: what the game hands to the console's dialog that shows how far the install is. Known only from what our own code in
// port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// the parts of the install to show
struct InstallChunkList {
    u8 unused_000[0x8];
    u64 chunks; ///< address of the numbers, u16 each
    u32 count;
    u8 unused_014[0x24];
};
static_assert(offsetof(InstallChunkList, chunks) == 0x8);
static_assert(offsetof(InstallChunkList, count) == 0x10);
static_assert(sizeof(InstallChunkList) == 0x38);

struct InstallDialogChoice {
    u8 unused_000[0x8];
    u64 chunk_list; ///< address of an InstallChunkList
    u32 list_count;
    u8 unused_014[0x3c];
};
static_assert(offsetof(InstallDialogChoice, chunk_list) == 0x8);
static_assert(offsetof(InstallDialogChoice, list_count) == 0x10);
static_assert(sizeof(InstallDialogChoice) == 0x50);

struct InstallDialogRequest {
    u64 common_bytes; ///< size of the part every dialog has: up to own_bytes
    u8 unused_008[0x24];
    u32 check_word; ///< the record's own address (low half) with a fixed number added
    u64 own_bytes; ///< size of the whole record
    u32 user_id;
    u32 kind; ///< 1: shows the progress
    u64 choice; ///< address of an InstallDialogChoice
    u8 unused_048[0x20];
};
static_assert(offsetof(InstallDialogRequest, common_bytes) == 0x0);
static_assert(offsetof(InstallDialogRequest, check_word) == 0x2c);
static_assert(offsetof(InstallDialogRequest, own_bytes) == 0x30);
static_assert(offsetof(InstallDialogRequest, user_id) == 0x38);
static_assert(offsetof(InstallDialogRequest, kind) == 0x3c);
static_assert(offsetof(InstallDialogRequest, choice) == 0x40);
static_assert(sizeof(InstallDialogRequest) == 0x68);

} // namespace Core::Binding
