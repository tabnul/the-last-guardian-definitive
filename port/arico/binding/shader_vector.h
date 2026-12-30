// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: shader vector. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// four floats: a vector, or one row of a matrix
struct Float4 {
    float x;
    float y;
    float z;
    float w;
};
static_assert(offsetof(Float4, x) == 0x0);
static_assert(offsetof(Float4, y) == 0x4);
static_assert(offsetof(Float4, z) == 0x8);
static_assert(offsetof(Float4, w) == 0xc);
static_assert(sizeof(Float4) == 0x10);

/// four rows; the translation is the last one
struct Matrix {
    Float4 rows[4];
};
static_assert(offsetof(Matrix, rows) == 0x0);
static_assert(sizeof(Matrix) == 0x40);

struct Matrix4 {
    float elements[0x10];
};
static_assert(offsetof(Matrix4, elements) == 0x0);
static_assert(sizeof(Matrix4) == 0x40);

} // namespace Core::Binding
