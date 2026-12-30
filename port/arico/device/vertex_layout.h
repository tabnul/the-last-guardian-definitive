// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// What a vertex stage reads from which buffer. The game does not describe it in a table: it writes a small function (the "fetch code") that loads
// every attribute into registers, and the vertex shader calls it. This reads the description back out of that code.

#include <boost/container/small_vector.hpp>

#include "base/types.h"
#include "arico/device/stage_program.h"

namespace Core::Program {

/// One attribute the fetch code loads
struct VertexAttribute {
    /// How often the attribute moves on
    enum InstanceIdType : u8 {
        None = 0,          ///< with every vertex
        OverStepRate0 = 1, ///< with every "step rate 0" instances
        OverStepRate1 = 2, ///< with every "step rate 1" instances
        Plain = 3,         ///< with every instance
    };

    u8 dest_vgpr;     ///< the first vector register it goes to
    u8 num_elements;  ///< how many registers it fills (1 to 4)
    u8 sgpr_base;     ///< the user data register pair with the address of the buffer table
    u8 dword_offset;  ///< where in that table its buffer's descriptor is, in words
    u8 instance_data; ///< InstanceIdType
    u8 inst_offset;   ///< bytes added to the buffer's address
    u8 data_format;   ///< not 0: this format counts instead of the buffer's own
    u8 num_format;

    InstanceIdType GetStepRate() const {
        return static_cast<InstanceIdType>(instance_data);
    }
    /// The descriptor of its buffer, read through the stage's user data
    Ps4Layout::Buffer GetSharp(const StageInfo& info) const;

    bool operator==(const VertexAttribute& other) const = default;
};

struct VertexLayout {
    u32 size = 0; ///< bytes of fetch code read (0: no layout). Two layouts are the same whatever the code they came from.
    boost::container::small_vector<VertexAttribute, 8> attributes;
    s8 vertex_offset_sgpr = -1;   ///< the register that is added to the vertex number, -1: none
    s8 instance_offset_sgpr = -1; ///< the register that is added to the instance number, -1: none

    bool operator==(const VertexLayout& other) const {
        return attributes == other.attributes && vertex_offset_sgpr == other.vertex_offset_sgpr && instance_offset_sgpr == other.instance_offset_sgpr;
    }
    bool Empty() const {
        return size == 0;
    }
};

/// Reads the fetch code at `code`. False and one log line when it holds something fetch code never holds.
bool ReadVertexLayout(const u32* code, VertexLayout& out);

/// Where the stage's user data says its fetch code is
const u32* FetchCodeOf(const StageInfo& info, u32 user_register);

/// The layout of a vertex stage. False: the stage has no fetch code, its code is not there any more (a pointer the game left behind) or
/// it cannot be read.
bool VertexLayoutOf(const StageInfo& info, VertexLayout& out);

/// The shader tool builds stages from the shader list, which never holds the game's code: while this is set (one stage at a time on the
/// tool's thread) VertexLayoutOf gives this layout for every stage that has fetch code.
inline thread_local const VertexLayout* listed_layout = nullptr;

} // namespace Core::Program
