// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: counted object. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// The game's own objects. Fields of a class that builds on it go in that class's header; for these use CountedObject.
struct CountedObject {
    u64 functions; ///< address of the table of virtual functions
    u32 references; ///< 0xdeadc0de once the object is being destroyed
    u32 name_id; ///< the number of its name in the NameTable
    u8 unused_010[0x6];
    u8 state_bits; ///< bit 1 = finished, bit 2 = loaded
    u8 unused_017[0x1];
    u64 class_record; ///< the class record, whose first word is the parent class
};
static_assert(offsetof(CountedObject, functions) == 0x0);
static_assert(offsetof(CountedObject, references) == 0x8);
static_assert(offsetof(CountedObject, name_id) == 0xc);
static_assert(offsetof(CountedObject, state_bits) == 0x16);
static_assert(offsetof(CountedObject, class_record) == 0x18);

/// Textures and views of the graphics library: the same place, but the count has 64 bits.
struct GraphicsObject {
    u64 functions;
    s64 references;
};
static_assert(offsetof(GraphicsObject, functions) == 0x0);
static_assert(offsetof(GraphicsObject, references) == 0x8);

} // namespace Core::Binding
