// SPDX-FileCopyrightText: Copyright 2026 tlg_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// The shipped shader list (shader-list/shaders.tlgsl) as Arico Engine reads it: its own reader, which needs no code of the normal
// renderer. The list is made by port/tools/shader-list/make_list.py; its format is the one the Classic Engine's
// video_core/renderer_vulkan/shader_list.cpp reads (written by the tlg_pc contributors), and this reader follows it field for field:
//
//   "TLGSLIST", u32 version (3), u64 payload size, u64 field lists id, zlib payload (at most 256 MiB), the payload:
//   u32 sources, per source: u8 kind (1 psarc entry, ident = MD5 of its path; 2 game file, ident = its name), u32-length ident
//   u32 entries, per entry: u32 hw_stage, u32 sw_stage, u64 pgm_hash, u64 perm_idx, u64 pgm_base, user_data, vs_copy, flat (u32-length
//     blobs of u32 words), runtime info and bindings (u32-length blobs of LEB128 numbers, see below), u32 source, u64 offset, u32 length,
//     u32 crc, fetch (u8 present; u32 size, s8 vertex offset sgpr, s8 instance offset sgpr, u8 count, 9 u8 per attribute), u32 regions,
//     per region: u64 address, u32-length blob
//   u32 keys, per key: a u32-length blob of LEB128 numbers (key version, kind, then the key's fields; kind 2 is Arico Engine's own key
//     form, native_vkb_pipeline_warm.cpp)
//   and nothing after it.
//
// The runtime info, bindings and keys are numbers in the order of the Classic Engine's field lists (shader_fields.h). Those lists are
// written down here by member name (native_vkb_list_file.cpp); the file's field lists id is the hash of those names in order, and a
// static_assert proves the names here give the id of the shipped list (FieldListsId). A list made with other field lists is not read.
// Version 2 lists (raw struct bytes of one build's layout) are not read: only a build with the Classic Engine's structs could.

#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "base/types.h"

namespace Core::Vkb::ListFile {

/// The list format version this reader reads
inline constexpr u32 Version = 3;
/// The hash of the field lists' member names in order: the id in the shipped list's header (checked against the names by a static_assert)
inline constexpr u64 FieldListsId = 0x7d60d6113a600218ull;
/// The pipeline key version of the list's keys (the Classic Engine's key files, vk_pipeline_serialization.cpp); a key of another version
/// is counted as refused, as the Classic Engine's reader does
inline constexpr u64 KeyVersion = 5;
/// The key kinds (the second number of a key)
inline constexpr u32 KindGraphics = 0, KindCompute = 1, KindOther = 2;
/// The source kinds
inline constexpr u8 SourcePsarc = 1, SourceGameFile = 2;
/// The stage numbers of the list (the Classic Engine's Shader::SwStage and Shader::HwStage; Arico Engine's are the same numbers,
/// native_vkb_shader_list.cpp checks that)
namespace Sw {
inline constexpr u64 Fragment = 0, TessControl = 1, TessEval = 2, Vertex = 3, Geometry = 4, Compute = 5, Count = 6;
}
namespace Hw {
inline constexpr u64 Fragment = 0, Vertex = 1, Geometry = 2, Export = 3, Hull = 4, Local = 5, Compute = 6;
}
/// AmdGpu::ClipSpace::MinusWToW and AmdGpu::ProvokingVtxLast::Last (register values)
inline constexpr u64 ClipSpaceMinusWToW = 0, ProvokingLast = 1;

struct Source {
    u8 kind{};
    std::vector<u8> ident;
};

struct FetchAttribute {
    u8 semantic{}, dest_vgpr{}, num_elements{}, sgpr_base{}, dword_offset{}, instance_data{}, inst_offset{}, data_format{}, num_format{};
};

/// The vertex input layout in place of the fetch shader's code
struct Fetch {
    u32 size{};
    s8 vertex_offset_sgpr{}, instance_offset_sgpr{};
    std::vector<FetchAttribute> attributes;
};

struct Entry {
    u32 hw_stage{}, sw_stage{};
    u64 pgm_hash{}, perm_idx{}, pgm_base{};
    std::vector<u32> user_data, vs_copy, flat;
    /// The runtime info's and bindings' numbers in field list order (NamedFields names them)
    std::vector<u64> runtime, start;
    u32 source{};
    u64 offset{};
    u32 length{}, crc{};
    std::optional<Fetch> fetch;
    std::vector<std::pair<u64, std::vector<u8>>> regions; ///< descriptors the compiler reads
};

/// A graphics pipeline key of the list, member by member (the Classic Engine's GraphicsPipelineKey, as plain numbers; each checked to fit
/// its member there). The vertex input state the key file also holds is read and dropped: Arico Engine has dynamic vertex input.
struct GraphicsKey {
    std::array<u64, Sw::Count> stage_hashes{}; ///< StageHash(program hash, permutation) per software stage, 0: none
    u64 patch_control_points{}, num_color_attachments{};
    struct Color {
        u64 data_format{}, num_format{}, num_conversion{}, export_format{}, blend_self_scale{};
        std::array<u64, 4> swizzle{};
    };
    std::array<Color, 8> color_buffers{};
    struct Blend {
        u64 color_src_factor{}, color_func{}, color_dst_factor{}, alpha_src_factor{}, alpha_func{}, alpha_dst_factor{};
        u64 separate_alpha_blend{}, enable{}, disable_rop3{};
        /// The register word (CB_BLEND_CONTROL: the Classic Engine's AmdGpu::BlendControl bit for bit)
        [[nodiscard]] constexpr u32 Word() const {
            return static_cast<u32>(color_src_factor | color_func << 5 | color_dst_factor << 8 | alpha_src_factor << 16 | alpha_func << 21 |
                                    alpha_dst_factor << 24 | separate_alpha_blend << 29 | enable << 30 | disable_rop3 << 31);
        }
    };
    std::array<Blend, 8> blend{};
    std::array<u64, 8> write_masks{};
    u64 cb_shader_mask{}, logic_op{}, num_samples{}, depth_samples{};
    std::array<u64, 8> color_samples{};
    u64 mrt_mask{}, motion_vectors{}, z_format{}, stencil_format{}, depth_clamp_enable{}, prim_type{}, polygon_mode{}, clip_space{};
    u64 provoking_vtx_last{}, depth_clip_enable{};
};

struct List {
    std::vector<Source> sources;
    std::vector<Entry> entries;
    std::vector<GraphicsKey> keys; ///< the graphics keys
    u32 compute_keys = 0;          ///< compute keys (read, not kept: Arico Engine's compute pipelines are not keyed this way)
    u32 keys_refused = 0;          ///< keys of another key version
    std::string keys_refused_why;  ///< the reason of the last one
    std::vector<std::vector<u8>> other_keys; ///< keys of KindOther (Arico Engine's own form), as they are
};

/// Reads a list; nullopt with the reason in `error` when it is damaged, of another version or made with other field lists.
[[nodiscard]] std::optional<List> Read(const std::filesystem::path& path, std::string& error);

/// An entry's runtime info and bindings by member name, each name with its place among the members of that name ("in.param_index#3": the
/// fourth input's), as the Classic Engine's field lists name them; only the variants of the entry's stages.
[[nodiscard]] std::map<std::string, u64> NamedFields(const Entry& entry);

/// The kind of a key (its second LEB128 number); ~0u when it is too short.
[[nodiscard]] u32 KeyKind(std::span<const u8> key);

/// Writes a key the list lacks to the game log as one line, so players' logs can complete the list
/// (port/tools/shader-list/add_from_logs.py reads it):
///   Pipeline key (not in list): <name> <base64 of the zlib-packed key>
void LogKey(const std::string& name, std::span<const u8> key);

/// Reads programs out of the game folder: the ps4_shader_cache entries of trico_bootp.psarc and trico_boot.psarc (the update first, as the
/// game does) and files of the folder.
class GameFiles {
public:
    GameFiles(std::filesystem::path game_dir, const List& list);
    ~GameFiles();
    GameFiles(const GameFiles&) = delete;
    GameFiles& operator=(const GameFiles&) = delete;
    /// The program of `entry`, checked by length and CRC-32; nullopt when it is not there.
    [[nodiscard]] std::optional<std::vector<u8>> Program(const Entry& entry);

private:
    struct Archive;
    std::filesystem::path game_dir;
    const List& list;
    std::vector<std::unique_ptr<Archive>> archives;
    bool archives_open = false;
    std::map<u32, std::vector<std::vector<u8>>> source_data; ///< per source, every candidate
};

} // namespace Core::Vkb::ListFile
