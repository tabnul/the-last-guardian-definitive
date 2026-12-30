// SPDX-FileCopyrightText: Copyright 2026 tlg_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// The shipped shader list as Arico Engine reads it (see the header). The format, the field lists and the game file reader follow the
// Classic Engine's shader list (video_core/renderer_vulkan/shader_list.cpp, shader_fields.h, by the tlg_pc contributors); nothing of
// that code is used here.

#include "arico/vk/native_vkb_list_file.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string_view>
#include <type_traits>
#include <fmt/format.h>
#include <miniz.h>

namespace Core::Vkb::ListFile {
namespace {

constexpr std::array<char, 8> Magic = {'T', 'L', 'G', 'S', 'L', 'I', 'S', 'T'};
constexpr size_t HeaderSize = Magic.size() + 4 + 4 + 8 + 8; // magic, version, (pad), payload size, field lists id
constexpr u64 MaxPayload = u64{256} << 20;
/// A count of a vector in a key (TLG_COUNT of the field lists: at most this many, or the vector's capacity)
constexpr u64 MaxCount = 0x100000;
/// The capacity of the Classic Engine's vertex input vectors (MaxVertexBufferCount)
constexpr u64 MaxVertexInputs = 32;

/// FNV-1a, as the field lists hash names
struct Hash {
    u64 value = 0xcbf29ce484222325ull;
    constexpr void Byte(u8 byte) {
        value = (value ^ byte) * 0x100000001b3ull;
    }
    constexpr void Number(u64 number) {
        for (int i = 0; i < 8; ++i) {
            Byte(static_cast<u8>(number >> (8 * i)));
        }
    }
    constexpr void Text(std::string_view text) {
        Number(text.size());
        for (const char c : text) {
            Byte(static_cast<u8>(c));
        }
    }
};

// ---- the field lists (the Classic Engine's shader_fields.h, by member name and order) ----
// A visitor has AllVariants (true: every variant of a union and one element of a vector, the names only), Field(name, bits) (one member
// that fits in `bits` bits; returns its value) and Count(name, cap) (the count of a vector that follows; returns it).

template <typename IO>
constexpr void RuntimeWalk(IO& io) {
    constexpr bool all = IO::AllVariants;
    const u64 sw = io.Field("r.sw_stage");
    const u64 hw = io.Field("r.hw_stage");
    for (const std::string_view name : {"r.props.fp_denorm_mode32", "r.props.fp_denorm_mode16_64", "r.props.fp_round_mode32",
                                        "r.props.fp_round_mode16_64", "r.props.num_user_data", "r.props.num_input_vgprs",
                                        "r.props.num_allocated_vgprs"}) {
        io.Field(name);
    }
    if (all || sw == Sw::Vertex) {
        for (const std::string_view name :
             {"vs.step_rate_0", "vs.step_rate_1", "vs.vertex_sgpr_offset", "vs.instance_sgpr_offset", "vs.tess_emulated_primitive"}) {
            io.Field(name);
        }
    }
    if (all || sw == Sw::TessControl) {
        for (const std::string_view name : {"tcs.hs_output_cp_stride", "tcs.num_input_control_points", "tcs.num_threads", "tcs.tess_type",
                                            "tcs.offchip_lds_enable", "tcs.ls_stride", "tcs.hs_output_base"}) {
            io.Field(name);
        }
    }
    if (all || sw == Sw::TessEval) {
        for (const std::string_view name : {"tes.hs_output_cp_stride", "tes.tess_type", "tes.tess_topology", "tes.tess_partitioning"}) {
            io.Field(name);
        }
    }
    if (all || hw == Hw::Local) {
        io.Field("r.hw.ls.ls_stride");
    }
    if (all || hw == Hw::Export) {
        io.Field("r.hw.es.vertex_data_size");
    }
    if (all || hw == Hw::Geometry) {
        io.Field("gs.num_outputs");
        for (int i = 0; i < 3 * 4; ++i) {
            io.Field("gs.outputs[i][j]");
        }
        for (const std::string_view name :
             {"gs.num_invocations", "gs.output_vertices", "gs.in_vertex_data_size", "gs.out_vertex_data_size", "gs.in_primitive"}) {
            io.Field(name);
        }
        for (int i = 0; i < 4; ++i) {
            io.Field("gs.out_primitive[i]");
        }
        io.Field("gs.mode");
        io.Field("gs.vs_copy_hash");
    }
    if (all || hw == Hw::Vertex) {
        io.Field("vs.num_outputs");
        for (int i = 0; i < 3 * 4; ++i) {
            io.Field("vs.outputs[i][j]");
        }
        for (const std::string_view name :
             {"vs.emulate_depth_negative_one_to_one", "vs.clip_disable", "vs.user_clip_plane_mask", "vs.motion_vectors"}) {
            io.Field(name);
        }
    }
    if (all || hw == Hw::Fragment) {
        for (int flags = 0; flags < 2; ++flags) { // en_flags, addr_flags
            for (const std::string_view name :
                 {"f.persp_sample_ena", "f.persp_center_ena", "f.persp_centroid_ena", "f.persp_pull_model_ena", "f.linear_sample_ena",
                  "f.linear_center_ena", "f.linear_centroid_ena", "f.line_stipple_tex_ena", "f.pos_x_float_ena", "f.pos_y_float_ena",
                  "f.pos_z_float_ena", "f.pos_w_float_ena", "f.front_face_ena", "f.ancillary_ena", "f.sample_coverage_ena",
                  "f.pos_fixed_pt_ena"}) {
                io.Field(name);
            }
        }
        io.Field("fs.num_inputs");
        for (int i = 0; i < 32; ++i) {
            for (const std::string_view name : {"in.param_index", "in.is_default", "in.is_flat", "in.default_value"}) {
                io.Field(name);
            }
        }
        for (int i = 0; i < 8; ++i) {
            for (const std::string_view name : {"c.data_format", "c.num_format", "c.num_conversion", "c.export_format", "c.blend_self_scale"}) {
                io.Field(name);
            }
            for (int j = 0; j < 4; ++j) {
                io.Field("c.swizzle.array[j]");
            }
        }
        for (const std::string_view name : {"fs.z_export_format", "fs.num_samples", "fs.mrtz_mask", "fs.front_face_all_bits",
                                            "fs.dual_source_blending", "fs.clip_distance_emulation", "fs.motion_vectors"}) {
            io.Field(name);
        }
    }
    if (all || hw == Hw::Compute) {
        io.Field("cs.shared_memory_size");
        for (int i = 0; i < 3; ++i) {
            io.Field("cs.workgroup_size[i]");
        }
        for (int i = 0; i < 3; ++i) {
            io.Field("cs.tgid_enable[i]");
        }
    }
}

template <typename IO>
constexpr void BindingsWalk(IO& io) {
    io.Field("b.unified");
    io.Field("b.buffer");
    io.Field("b.user_data");
}

/// A key: its version and kind, then (graphics) every member of the key and its vertex input and multisample state, or (compute) its value.
/// The bits are the widths of the Classic Engine's members (bit fields, u8, enums of u32); a value that does not fit refuses the key.
template <typename IO>
constexpr void KeyWalk(IO& io, u64& version, u64& kind, GraphicsKey& k, u64& compute) {
    constexpr bool all = IO::AllVariants;
    version = io.Field("version", 32);
    kind = io.Field("kind", 32);
    if (all || kind == KindGraphics) {
        for (auto& hash : k.stage_hashes) {
            hash = io.Field("k.stage_hashes[i]", 64);
        }
        for (u64 i = 0; i < MaxVertexInputs; ++i) {
            io.Field("k.vertex_buffer_formats[i]", 31); // vk::Format: an int
        }
        k.patch_control_points = io.Field("k.patch_control_points", 32);
        k.num_color_attachments = io.Field("k.num_color_attachments", 32);
        for (auto& c : k.color_buffers) {
            c.data_format = io.Field("c.data_format", 6);
            c.num_format = io.Field("c.num_format", 4);
            c.num_conversion = io.Field("c.num_conversion", 3);
            c.export_format = io.Field("c.export_format", 4);
            c.blend_self_scale = io.Field("c.blend_self_scale", 1);
            for (auto& s : c.swizzle) {
                s = io.Field("c.swizzle.array[j]", 8);
            }
        }
        for (auto& b : k.blend) {
            b.color_src_factor = io.Field("b.color_src_factor", 5);
            b.color_func = io.Field("b.color_func", 3);
            b.color_dst_factor = io.Field("b.color_dst_factor", 5);
            b.alpha_src_factor = io.Field("b.alpha_src_factor", 5);
            b.alpha_func = io.Field("b.alpha_func", 3);
            b.alpha_dst_factor = io.Field("b.alpha_dst_factor", 5);
            b.separate_alpha_blend = io.Field("b.separate_alpha_blend", 1);
            b.enable = io.Field("b.enable", 1);
            b.disable_rop3 = io.Field("b.disable_rop3", 1);
        }
        for (auto& mask : k.write_masks) {
            mask = io.Field("k.write_masks[i]", 32);
        }
        k.cb_shader_mask = io.Field("k.cb_shader_mask.raw", 32);
        k.logic_op = io.Field("k.logic_op", 32);
        k.num_samples = io.Field("k.num_samples", 8);
        k.depth_samples = io.Field("k.depth_samples", 8);
        for (auto& n : k.color_samples) {
            n = io.Field("k.color_samples[i]", 8);
        }
        k.mrt_mask = io.Field("k.mrt_mask", 32);
        k.motion_vectors = io.Field("k.motion_vectors", 32);
        k.z_format = io.Field("k.z_format", 2);
        k.stencil_format = io.Field("k.stencil_format", 1);
        k.depth_clamp_enable = io.Field("k.depth_clamp_enable", 1);
        k.prim_type = io.Field("k.prim_type", 5);
        k.polygon_mode = io.Field("k.polygon_mode", 2);
        k.clip_space = io.Field("k.clip_space", 1);
        k.provoking_vtx_last = io.Field("k.provoking_vtx_last", 1);
        k.depth_clip_enable = io.Field("k.depth_clip_enable", 1);
        // the vertex input and multisample state (GraphicsPipeline::SerializationSupport): read and dropped
        for (u64 i = 0, n = io.Count("s.vertex_attributes", MaxVertexInputs); i < n; ++i) {
            io.Field("a.location", 32);
            io.Field("a.binding", 32);
            io.Field("a.format", 31); // vk::Format: an int
            io.Field("a.offset", 32);
        }
        for (u64 i = 0, n = io.Count("s.vertex_bindings", MaxVertexInputs); i < n; ++i) {
            io.Field("b.binding", 32);
            io.Field("b.stride", 32);
            io.Field("b.inputRate", 31); // vk::VertexInputRate: an int
        }
        for (u64 i = 0, n = io.Count("s.divisors", MaxVertexInputs); i < n; ++i) {
            io.Field("d.binding", 32);
            io.Field("d.divisor", 32);
        }
        for (const std::string_view name : {"m.flags", "m.rasterizationSamples", "m.sampleShadingEnable", "m.minSampleShading",
                                            "m.alphaToCoverageEnable", "m.alphaToOneEnable"}) {
            io.Field(name, 32);
        }
        for (u64 i = 0, n = io.Count("s.tcs", MaxCount); i < n; ++i) {
            io.Field("s.tcs[i]", 32);
        }
        for (u64 i = 0, n = io.Count("s.tes", MaxCount); i < n; ++i) {
            io.Field("s.tes[i]", 32);
        }
    }
    if (all || kind == KindCompute) {
        compute = io.Field("compute", 64);
    }
}

/// The names in order: every variant, one element of each vector
struct Schema {
    static constexpr bool AllVariants = true;
    Hash hash;
    constexpr u64 Field(std::string_view name, u32 = 64) {
        hash.Text(name);
        return 0;
    }
    constexpr u64 Count(std::string_view name, u64) {
        hash.Text(name);
        return 1; // the element's fields are named once
    }
};

/// The field lists id of the names above (the Classic Engine's ComputePortableId)
constexpr u64 ComputeFieldListsId() {
    Hash hash;
    hash.Text("tlg shader list portable form 1");
    Schema fields;
    RuntimeWalk(fields);
    BindingsWalk(fields);
    hash.Number(fields.hash.value);
    Schema keys;
    u64 version = 0, kind = 0, compute = 0;
    GraphicsKey key{};
    KeyWalk(keys, version, kind, key, compute);
    hash.Number(keys.hash.value);
    return hash.value;
}

// The names above are the shipped list's: a member renamed, added, dropped or moved here (or a list made with other field lists) changes
// the id. Checked against port/shader-list/shaders.tlgsl.
static_assert(ComputeFieldListsId() == FieldListsId, "the field lists do not give the shipped list's id");
static_assert(GraphicsKey::Blend{.color_src_factor = 31, .color_func = 7, .color_dst_factor = 31, .alpha_src_factor = 31, .alpha_func = 7,
                                 .alpha_dst_factor = 31, .separate_alpha_blend = 1, .enable = 1, .disable_rop3 = 1}
                      .Word() == 0xffff1fffu);
static_assert(GraphicsKey::Blend{.color_dst_factor = 1, .alpha_src_factor = 2, .enable = 1}.Word() == 0x40020100u);

/// Reads the LEB128 numbers of a blob; `ok` turns false when the blob ends early, a number is too long or does not fit its member
struct NumberReader {
    static constexpr bool AllVariants = false;
    std::span<const u8> in;
    std::vector<u64>* values = nullptr; ///< every number read, in order (optional)
    size_t pos = 0;
    bool ok = true;
    u64 Field(std::string_view, u32 bits = 64) {
        u64 v = 0;
        for (int shift = 0;; shift += 7) {
            if (!ok || pos >= in.size() || shift > 63) {
                ok = false;
                return 0;
            }
            const u8 byte = in[pos++];
            v |= static_cast<u64>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) {
                break;
            }
        }
        if (bits < 64 && (v >> bits) != 0) {
            ok = false;
            return 0;
        }
        if (values != nullptr) {
            values->push_back(v);
        }
        return v;
    }
    u64 Count(std::string_view name, u64 cap) {
        const u64 v = Field(name);
        if (v > cap || v > MaxCount) {
            ok = false;
            return 0;
        }
        return v;
    }
    [[nodiscard]] bool Done() const {
        return ok && pos == in.size();
    }
};

/// A member's name with its place among the members of that name
struct Names {
    std::map<std::string, u32, std::less<>> seen;
    std::string Next(std::string_view name) {
        auto it = seen.try_emplace(std::string{name}, 0).first;
        return fmt::format("{}#{}", name, it->second++);
    }
};

/// Names the numbers an entry holds, walking the field lists again (the stages, the first two numbers, pick the same variants)
struct Replay {
    static constexpr bool AllVariants = false;
    std::span<const u64> values;
    size_t pos = 0;
    bool ok = true;
    Names names;
    std::map<std::string, u64> out;
    u64 Field(std::string_view name, u32 = 64) {
        if (!ok || pos >= values.size()) {
            ok = false;
            return 0;
        }
        const u64 v = values[pos++];
        out.emplace(names.Next(name), v);
        return v;
    }
    u64 Count(std::string_view name, u64) {
        return Field(name);
    }
};

std::vector<u8> ReadAll(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return {};
    }
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

/// Little-endian numbers and blobs of the payload; `ok` turns false at its end
struct PayloadReader {
    std::span<const u8> in;
    size_t pos = 0;
    bool ok = true;
    template <typename T>
    T Pod() {
        static_assert(std::is_trivially_copyable_v<T>);
        T value{};
        if (!ok || sizeof(T) > in.size() - pos) {
            ok = false;
            return value;
        }
        std::memcpy(&value, in.data() + pos, sizeof(T));
        pos += sizeof(T);
        return value;
    }
    std::vector<u8> Raw(size_t size) {
        if (!ok || size > in.size() - pos) {
            ok = false;
            return {};
        }
        std::vector<u8> bytes(in.begin() + static_cast<std::ptrdiff_t>(pos), in.begin() + static_cast<std::ptrdiff_t>(pos + size));
        pos += size;
        return bytes;
    }
    std::vector<u8> Blob() {
        return Raw(Pod<u32>());
    }
    std::vector<u32> Words() {
        const auto bytes = Blob();
        if (bytes.size() % sizeof(u32) != 0) {
            ok = false; // the list writes whole words only
            return {};
        }
        std::vector<u32> words(bytes.size() / sizeof(u32));
        if (!words.empty()) {
            std::memcpy(words.data(), bytes.data(), bytes.size());
        }
        return words;
    }
};

static_assert(std::endian::native == std::endian::little, "the list's numbers are little-endian");

/// The payload, unpacked; empty with the reason in `error` on any damage
std::vector<u8> Payload(const std::filesystem::path& path, std::string& error) {
    const auto file = ReadAll(path);
    if (file.size() < Magic.size() + 4 || std::memcmp(file.data(), Magic.data(), Magic.size()) != 0) {
        error = file.empty() ? "cannot be read" : "not a shader list";
        return {};
    }
    u32 version{};
    std::memcpy(&version, file.data() + Magic.size(), 4);
    if (version != Version) {
        error = version == 2 ? "list version 2 (raw structs of one build; this engine reads version 3)"
                             : fmt::format("list version {} (this engine reads {})", version, Version);
        return {};
    }
    if (file.size() < HeaderSize) {
        error = "damaged list";
        return {};
    }
    u64 size{}, id{};
    std::memcpy(&size, file.data() + Magic.size() + 8, 8);
    std::memcpy(&id, file.data() + Magic.size() + 16, 8);
    if (id != FieldListsId) {
        error = fmt::format("list made with other field lists (id {:#018x}, this engine {:#018x})", id, FieldListsId);
        return {};
    }
    const size_t packed = file.size() - HeaderSize;
    if (size == 0 || size > MaxPayload || packed > MaxPayload) {
        error = "damaged list";
        return {};
    }
    std::vector<u8> payload(static_cast<size_t>(size));
    mz_ulong length = static_cast<mz_ulong>(size);
    if (mz_uncompress(payload.data(), &length, file.data() + HeaderSize, static_cast<mz_ulong>(packed)) != MZ_OK || length != size) {
        error = "damaged list";
        return {};
    }
    return payload;
}

bool ReadFetch(PayloadReader& r, Entry& e) {
    if (r.Pod<u8>() == 0) {
        return r.ok;
    }
    auto& fetch = e.fetch.emplace();
    fetch.size = r.Pod<u32>();
    fetch.vertex_offset_sgpr = r.Pod<s8>();
    fetch.instance_offset_sgpr = r.Pod<s8>();
    const u8 count = r.Pod<u8>();
    for (u8 i = 0; r.ok && i < count; ++i) {
        auto& a = fetch.attributes.emplace_back();
        a.semantic = r.Pod<u8>();
        a.dest_vgpr = r.Pod<u8>();
        a.num_elements = r.Pod<u8>();
        a.sgpr_base = r.Pod<u8>();
        a.dword_offset = r.Pod<u8>();
        a.instance_data = r.Pod<u8>();
        a.inst_offset = r.Pod<u8>();
        a.data_format = r.Pod<u8>();
        a.num_format = r.Pod<u8>();
    }
    return r.ok;
}

/// An entry's runtime info and bindings: every number, read through the field lists (the blob must end with the last member)
bool ReadFields(PayloadReader& r, Entry& e) {
    const auto runtime = r.Blob();
    const auto start = r.Blob();
    if (!r.ok) {
        return false;
    }
    NumberReader rr{.in = runtime, .values = &e.runtime};
    RuntimeWalk(rr);
    NumberReader rb{.in = start, .values = &e.start};
    BindingsWalk(rb);
    if (!rr.Done() || !rb.Done()) {
        r.ok = false;
        return false;
    }
    return true;
}

std::string Base64(std::span<const u8> bytes) {
    static constexpr char Digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t at = 0; at < bytes.size(); at += 3) {
        const u32 n = static_cast<u32>(bytes[at]) << 16 | (at + 1 < bytes.size() ? static_cast<u32>(bytes[at + 1]) << 8 : 0u) |
                      (at + 2 < bytes.size() ? static_cast<u32>(bytes[at + 2]) : 0u);
        out += Digits[n >> 18 & 63];
        out += Digits[n >> 12 & 63];
        out += at + 1 < bytes.size() ? Digits[n >> 6 & 63] : '=';
        out += at + 2 < bytes.size() ? Digits[n & 63] : '=';
    }
    return out;
}

u32 Crc(std::span<const u8> bytes) {
    return static_cast<u32>(mz_crc32(MZ_CRC32_INIT, bytes.data(), bytes.size()));
}

} // namespace

std::optional<List> Read(const std::filesystem::path& path, std::string& error) {
    const auto payload = Payload(path, error);
    if (payload.empty()) {
        return std::nullopt;
    }
    PayloadReader r{payload};
    List list;
    const u32 sources = r.Pod<u32>();
    for (u32 i = 0; r.ok && i < sources; ++i) {
        auto& s = list.sources.emplace_back();
        s.kind = r.Pod<u8>();
        s.ident = r.Blob();
    }
    const u32 entries = r.Pod<u32>();
    for (u32 i = 0; r.ok && i < entries; ++i) {
        auto& e = list.entries.emplace_back();
        e.hw_stage = r.Pod<u32>();
        e.sw_stage = r.Pod<u32>();
        e.pgm_hash = r.Pod<u64>();
        e.perm_idx = r.Pod<u64>();
        e.pgm_base = r.Pod<u64>();
        e.user_data = r.Words();
        e.vs_copy = r.Words();
        e.flat = r.Words();
        if (!ReadFields(r, e)) {
            break;
        }
        e.source = r.Pod<u32>();
        e.offset = r.Pod<u64>();
        e.length = r.Pod<u32>();
        e.crc = r.Pod<u32>();
        if (!ReadFetch(r, e)) {
            break;
        }
        const u32 regions = r.Pod<u32>();
        for (u32 j = 0; r.ok && j < regions; ++j) {
            const auto address = r.Pod<u64>();
            e.regions.emplace_back(address, r.Blob());
        }
        if (e.source >= list.sources.size()) {
            r.ok = false;
        }
    }
    const u32 keys = r.Pod<u32>();
    for (u32 i = 0; r.ok && i < keys; ++i) {
        auto bytes = r.Blob();
        if (!r.ok) {
            break;
        }
        if (KeyKind(bytes) == KindOther) {
            list.other_keys.push_back(std::move(bytes)); // Arico Engine's own key form: read by native_vkb_pipeline_warm.cpp
            continue;
        }
        NumberReader kr{.in = bytes};
        u64 version = 0, kind = 0, compute = 0;
        GraphicsKey key{};
        KeyWalk(kr, version, kind, key, compute);
        // as the Classic Engine's reader: a key it cannot read is refused and counted, the list stays
        if (!kr.Done() || (kind != KindGraphics && kind != KindCompute)) {
            ++list.keys_refused;
            list.keys_refused_why = "is damaged";
            continue;
        }
        if (version != KeyVersion) {
            ++list.keys_refused;
            list.keys_refused_why = fmt::format("has key version {} (this engine reads {})", version, KeyVersion);
            continue;
        }
        if (kind == KindGraphics) {
            list.keys.push_back(key);
        } else {
            ++list.compute_keys;
        }
    }
    if (!r.ok || r.pos != payload.size()) {
        error = "damaged list";
        return std::nullopt;
    }
    return list;
}

std::map<std::string, u64> NamedFields(const Entry& entry) {
    Replay replay{.values = entry.runtime};
    RuntimeWalk(replay);
    const bool runtime_whole = replay.ok && replay.pos == entry.runtime.size();
    replay.values = entry.start;
    replay.pos = 0;
    BindingsWalk(replay);
    if (!runtime_whole || !replay.ok || replay.pos != entry.start.size()) {
        return {}; // not an entry Read made: no member has a value
    }
    return std::move(replay.out);
}

u32 KeyKind(std::span<const u8> key) {
    NumberReader r{.in = key};
    r.Field("version");
    const u64 kind = r.Field("kind");
    return r.ok && kind <= 0xffffffffull ? static_cast<u32>(kind) : ~0u;
}

void LogKey(const std::string& name, std::span<const u8> key) {
    mz_ulong packed_size = mz_compressBound(static_cast<mz_ulong>(key.size()));
    std::vector<u8> packed(packed_size);
    if (mz_compress2(packed.data(), &packed_size, key.data(), static_cast<mz_ulong>(key.size()), 9) != MZ_OK) {
        std::printf("Pipeline key (not in list): %s left out: it could not be packed\n", name.c_str());
        return;
    }
    packed.resize(packed_size);
    std::printf("Pipeline key (not in list): %s %s\n", name.c_str(), Base64(packed).c_str());
}

/// One PSARC archive (big-endian table of contents, zlib blocks): its entries by name MD5.
struct GameFiles::Archive {
    struct Item {
        std::array<u8, 16> md5{};
        u32 first_block{};
        u64 size{}, offset{};
    };
    std::ifstream file;
    u32 block = 0;
    std::vector<Item> items;
    std::vector<u32> block_sizes;

    static u64 Be(const u8* p, size_t n) {
        u64 v = 0;
        for (size_t i = 0; i < n; ++i) {
            v = v << 8 | p[i];
        }
        return v;
    }

    bool Open(const std::filesystem::path& path) {
        file.open(path, std::ios::binary);
        u8 head[32];
        if (!file.read(reinterpret_cast<char*>(head), sizeof(head)) || std::memcmp(head, "PSAR", 4) != 0 ||
            std::memcmp(head + 8, "zlib", 4) != 0) {
            return false;
        }
        const u64 toc_length = Be(head + 12, 4), entry_size = Be(head + 16, 4), count = Be(head + 20, 4);
        block = static_cast<u32>(Be(head + 24, 4));
        if (toc_length < 32 || entry_size < 30 || toc_length - 32 < count * entry_size || block == 0 || toc_length > (u64{64} << 20)) {
            return false;
        }
        std::vector<u8> toc(static_cast<size_t>(toc_length - 32));
        if (!file.read(reinterpret_cast<char*>(toc.data()), static_cast<std::streamsize>(toc.size()))) {
            return false;
        }
        for (u64 i = 0; i < count; ++i) {
            const u8* e = toc.data() + i * entry_size;
            Item item{};
            std::memcpy(item.md5.data(), e, 16);
            item.first_block = static_cast<u32>(Be(e + 16, 4));
            item.size = Be(e + 20, 5);
            item.offset = Be(e + 25, 5);
            items.push_back(item);
        }
        const size_t width = block <= 0x10000 ? 2 : block <= 0x1000000 ? 3 : 4;
        for (size_t at = static_cast<size_t>(count * entry_size); at + width <= toc.size(); at += width) {
            block_sizes.push_back(static_cast<u32>(Be(toc.data() + at, width)));
        }
        return true;
    }

    std::optional<std::vector<u8>> Read(std::span<const u8> md5) {
        const auto it = std::ranges::find_if(
            items, [&](const Item& item) { return md5.size() == 16 && std::memcmp(item.md5.data(), md5.data(), 16) == 0; });
        if (it == items.end() || it->size > (u64{64} << 20)) {
            return std::nullopt;
        }
        std::vector<u8> out;
        out.reserve(static_cast<size_t>(it->size));
        file.clear();
        file.seekg(static_cast<std::streamoff>(it->offset));
        std::vector<u8> packed;
        for (u64 got = 0, b = it->first_block; got < it->size; ++b) {
            if (b >= block_sizes.size()) {
                return std::nullopt;
            }
            const u64 want = std::min<u64>(block, it->size - got);
            const u64 stored = block_sizes[b] ? block_sizes[b] : block;
            packed.resize(static_cast<size_t>(stored));
            if (!file.read(reinterpret_cast<char*>(packed.data()), static_cast<std::streamsize>(stored))) {
                return std::nullopt;
            }
            if (block_sizes[b] == 0 || stored == want) {
                out.insert(out.end(), packed.begin(), packed.begin() + static_cast<std::ptrdiff_t>(want));
            } else {
                const size_t at = out.size();
                out.resize(at + static_cast<size_t>(want));
                mz_ulong length = static_cast<mz_ulong>(want);
                if (mz_uncompress(out.data() + at, &length, packed.data(), static_cast<mz_ulong>(stored)) != MZ_OK || length != want) {
                    return std::nullopt;
                }
            }
            got += want;
        }
        return out;
    }
};

GameFiles::GameFiles(std::filesystem::path game_dir_, const List& list_) : game_dir{std::move(game_dir_)}, list{list_} {}

GameFiles::~GameFiles() = default;

std::optional<std::vector<u8>> GameFiles::Program(const Entry& entry) {
    if (entry.source >= list.sources.size()) {
        return std::nullopt;
    }
    const auto& source = list.sources[entry.source];
    auto [it, fresh] = source_data.try_emplace(entry.source);
    if (fresh) {
        if (source.kind == SourcePsarc) {
            if (!std::exchange(archives_open, true)) {
                for (const char* name : {"trico_bootp.psarc", "trico_boot.psarc"}) {
                    auto archive = std::make_unique<Archive>();
                    if (archive->Open(game_dir / name)) {
                        archives.push_back(std::move(archive));
                    }
                }
            }
            for (auto& archive : archives) {
                if (auto data = archive->Read(source.ident)) {
                    it->second.push_back(std::move(*data));
                }
            }
        } else if (source.kind == SourceGameFile) {
            // A plain file name of the game folder only (eboot.bin).
            const std::string name{source.ident.begin(), source.ident.end()};
            if (!name.empty() && name.find_first_of("/\\:") == std::string::npos && name.find("..") == std::string::npos) {
                it->second.push_back(ReadAll(game_dir / std::filesystem::u8path(name)));
            }
        }
        // The permutations of a program follow each other, so the archive entry of the last program is kept; whole game files
        // (eboot.bin) stay, they serve several programs.
        for (auto old = source_data.begin(); old != source_data.end();) {
            old = old->first != entry.source && list.sources[old->first].kind == SourcePsarc ? source_data.erase(old) : std::next(old);
        }
    }
    for (const auto& data : source_data[entry.source]) {
        if (entry.offset <= data.size() && entry.length <= data.size() - entry.offset) {
            const std::span<const u8> bytes{data.data() + entry.offset, entry.length};
            if (Crc(bytes) == entry.crc) {
                return std::vector<u8>{bytes.begin(), bytes.end()};
            }
        }
    }
    return std::nullopt;
}

} // namespace Core::Vkb::ListFile
