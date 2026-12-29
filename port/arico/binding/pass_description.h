// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: pass description. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// what one run of a pass draws
struct PassDescription {
    u8 unused_000[0x8];
    u32 view_type;
    u8 unused_00c[0x4];
    u32 pass_kind;
    u8 plain_materials;
    u8 unused_015[0x7];
    u8 early_wanted;
    u8 late_wanted;
    u8 unused_01e[0x2];
    u32 item_mask;
    u8 unused_024[0x4];
    u64 visibility_owner;
};
static_assert(offsetof(PassDescription, view_type) == 0x8);
static_assert(offsetof(PassDescription, pass_kind) == 0x10);
static_assert(offsetof(PassDescription, plain_materials) == 0x14);
static_assert(offsetof(PassDescription, early_wanted) == 0x1c);
static_assert(offsetof(PassDescription, late_wanted) == 0x1d);
static_assert(offsetof(PassDescription, item_mask) == 0x20);
static_assert(offsetof(PassDescription, visibility_owner) == 0x28);

struct VisibilityOwner {
    u8 unused_000[0x790];
    u32 visibility_id;
};
static_assert(offsetof(VisibilityOwner, visibility_id) == 0x790);

/// What the game's object table gives for a handle.
struct LookupObject {
    u8 unused_000[0x20];
    s32 not_ready;
    u8 unused_024[0x14];
    u64 texture;
};
static_assert(offsetof(LookupObject, not_ready) == 0x20);
static_assert(offsetof(LookupObject, texture) == 0x38);
static_assert(sizeof(LookupObject) == 0x40);

/// The holder of a handle for the game's object table.
struct LookupSource {
    u8 unused_000[0x30];
    u64 handle;
};
static_assert(offsetof(LookupSource, handle) == 0x30);
static_assert(sizeof(LookupSource) == 0x38);

/// What the colour pass is given besides its list.
struct GBufferArguments {
    u8 unused_000[0x2d0];
    u64 lookup_source;
};
static_assert(offsetof(GBufferArguments, lookup_source) == 0x2d0);
static_assert(sizeof(GBufferArguments) == 0x2d8);

} // namespace Core::Binding
