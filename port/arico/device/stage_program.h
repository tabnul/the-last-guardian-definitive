// SPDX-License-Identifier: GPL-2.0-or-later

// One translated program as the renderer knows it: its lists of buffers, images and samplers and
// the user data of the draw that uses it now. The shader tool's own type adds what only the
// translation needs.
//
// "Flat user data" are the up to 16 words the game hands to the program followed by the words it
// reads out of tables those point to (table_walk.h collects them). Every descriptor of the program
// is found there.
//
// The field order of the lists began as the one of the translator (shadPS4, GPL-2.0-or-later);
// the shader store writes them out, so a change here needs a new version of the store.

#pragma once

#include <compare>
#include <cstring>
#include <span>
#include <vector>

#include "arico/device/stage_resources.h"
#include "arico/device/stage_state.h"
#include "arico/device/table_walk.h"
#include "base/types.h"

namespace Core::Program {

/// A program as a draw or dispatch uses it: its 16 user words (kept by the caller), its code and the number that stands for the code
struct ShaderParams {
    static constexpr u32 NumShaderUserData = 16;

    std::span<const u32, NumShaderUserData> user_data;
    std::span<const u32> code;
    u64 hash;

    [[nodiscard]] VAddr Base() const noexcept {
        return reinterpret_cast<VAddr>(code.data());
    }
};

/// Where the bindings of a stage begin: the stages of one pipeline share the counters.
struct Bindings {
    u32 unified{};
    u32 buffer{};
    u32 indexed{}; ///< words of the draw's row in the indexed data path

    auto operator<=>(const Bindings&) const = default;
};

/// How the flat user data of a program are made.
struct TableInfo {
    TableWalk::Function walker_func{}; ///< none: the program reads no tables
    size_t walker_func_size{};
    u32 flattened_bufsize_dw = NUM_USER_DATA_REGS;

    /// Where the words behind the first 16 come from, for those copied out of a table one user
    /// data register points to: word `16 + i` is word `table_src[i]` of the table behind
    /// register `table_root_plus1[i] - 1` (0: made another way). A draw whose record holds the
    /// table's words needs no walk for them.
    static constexpr u32 MaxTableMap = 384;
    u8 table_root_plus1[MaxTableMap]{};
    u16 table_src[MaxTableMap]{};

    bool TableSource(u32 flat_offset, u32& root_sgpr, u32& src_dword) const noexcept {
        const u32 entry = flat_offset - NUM_USER_DATA_REGS;
        if (flat_offset < NUM_USER_DATA_REGS || entry >= MaxTableMap || !table_root_plus1[entry]) {
            return false;
        }
        root_sgpr = table_root_plus1[entry] - 1u;
        src_dword = table_src[entry];
        return true;
    }
};

struct StageInfo;

// Hooks for this thread, all of them empty in the running game except while it records a recipe.
// A program can depend on more of the game's memory than its code: descriptor tables, the code
// that fetches the vertices, the tessellation constants. The shader tool runs in a process that
// has none of that memory.
/// Told about every read of the game's memory, with the bytes.
inline thread_local void (*guest_read_hook)(const void* address, const void* bytes, size_t size) = nullptr;
/// Asked whether the recorded memory holds a place.
inline thread_local bool (*guest_valid_hook)(const void* address, size_t size) = nullptr;
/// Has the bytes brought to their place before they are read.
inline thread_local void (*guest_need_hook)(const void* address, size_t size) = nullptr;
/// Taken as the flat user data, instead of making them.
inline thread_local const std::vector<u32>* replay_flat = nullptr;
/// Has the game make the flat user data.
inline thread_local void (*guest_flat_hook)(const StageInfo& info, std::vector<u32>& flat) = nullptr;

/// What the shader store keeps of a program.
struct StageLists {
    BufferResourceList buffers;
    ImageResourceList images;
    SamplerResourceList samplers;
    FMaskResourceList fmasks;

    u32 fetch_shader_sgpr_base{};
    u32 shared_memory_scratch_size{};

    u64 pgm_hash{};

    /// Where the descriptor of the tessellation constants stands: a word behind the pointer in a
    /// user data register, or (UserDataItself) in the user data.
    static constexpr u32 UserDataItself = 104; ///< one more than the last scalar register
    s32 tess_consts_dword_offset = -1;
    u32 tess_consts_ptr_base = UserDataItself;
    HwStage hw_stage;
    SwStage sw_stage;

    u8 mrt_mask{};
    bool has_fetch_shader{};
    bool has_bitwise_xor{};
    bool uses_dma{};
    bool indexed{};          ///< built for the indexed data path
    bool constant_offsets{}; ///< built with Options::constant_offsets

    StageLists() = default;
    StageLists(HwStage hardware, SwStage meant, u64 hash)
        : pgm_hash{hash}, hw_stage{hardware}, sw_stage{meant} {}
};

struct StageInfo : StageLists {
    std::span<const u32> user_data;
    std::vector<u32> flattened_ud_buf;
    TableInfo srt_info;
    VAddr pgm_base{};

    StageInfo() = default;
    StageInfo(HwStage hardware, SwStage meant, ShaderParams params)
        : StageLists(hardware, meant, params.hash), user_data{params.user_data},
          pgm_base{params.Base()} {}

    /// The user data of the draw a thread works on. The thread that takes the game's calls sets
    /// the members above anew for every draw while another one may still record the draw before:
    /// that one puts the values of its own draw here.
    struct UdSnapshot {
        const StageInfo* info;
        const u32* user_data;
        u32 user_data_size;
        const u32* flat;
        u32 flat_size;
        VAddr pgm_base;
    };
    static constexpr u32 MaxUdSnapshots = 6;
    static inline thread_local UdSnapshot ud_snapshots[MaxUdSnapshots];
    static inline thread_local u32 num_ud_snapshots = 0;

    const UdSnapshot* Snapshot() const noexcept {
        for (const UdSnapshot& held : std::span{ud_snapshots, num_ud_snapshots}) {
            if (held.info == this) {
                return &held;
            }
        }
        return nullptr;
    }
    std::span<const u32> UserData() const noexcept {
        const UdSnapshot* held = Snapshot();
        return held ? std::span{held->user_data, held->user_data_size} : user_data;
    }
    std::span<const u32> FlatUserData() const noexcept {
        const UdSnapshot* held = Snapshot();
        return held ? std::span{held->flat, held->flat_size} : std::span<const u32>{flattened_ud_buf};
    }
    VAddr ProgramBase() const noexcept {
        const UdSnapshot* held = Snapshot();
        return held ? held->pgm_base : pgm_base;
    }

    template <typename T>
    T ReadUdSharp(u32 place) const noexcept {
        return *reinterpret_cast<const T*>(&FlatUserData()[place]);
    }

    /// Reads behind the pointer in user data register `ptr_index`, or the user data themselves.
    template <typename T>
    T ReadUdReg(u32 ptr_index, u32 dword_offset) const noexcept {
        const auto words = UserData();
        T value;
        if (ptr_index == UserDataItself) {
            std::memcpy(&value, words.data() + dword_offset, sizeof(T));
            return value;
        }
        u64 pointer;
        std::memcpy(&pointer, &words[ptr_index], sizeof(pointer));
        ReadGame((pointer & 0xffff'ffff'ffffULL) + dword_offset * sizeof(u32), &value, sizeof(T));
        return value;
    }

    /// Counts the bindings of this stage, so that the next one of the pipeline begins behind it.
    void AddBindings(Bindings& next) const;
    /// Makes the flat user data anew from `user_data`.
    void RefreshFlatBuf();
    void ReadTessConstantBuffer(TessellationDataConstantBuffer& out) const;

private:
    static void ReadGame(VAddr address, void* out, size_t size);
};

} // namespace Core::Program
