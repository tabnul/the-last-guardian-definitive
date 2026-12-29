// SPDX-License-Identifier: GPL-2.0-or-later
// The shader list's graphics pipeline keys in plain numbers (native_vkb_pipeline_warm.h), from the list as Arico Engine's own reader
// reads it (native_vkb_list_file.h): no code of the Classic Engine.

#include <unordered_map>

#include "arico/vk/native_vkb_list_file.h"
#include "arico/vk/native_vkb_pipeline_warm.h"

namespace Core::Vkb::PipelineWarm {
namespace {

/// How the list file names a stage: its program's hash and the number of the permutation mixed together.
u64 StageHash(u64 program, u64 permutation) {
    return program ^ (permutation + 0x9e3779b9 + (program << 12) + (program >> 4));
}

} // namespace

std::vector<ListKey> ReadListKeys(const ListFile::List& list, std::map<std::string, u64>& left) {
    namespace Sw = ListFile::Sw;
    // the normal key's stage hash is StageHash(program hash, permutation)
    std::unordered_map<u64, size_t> entry_of;
    for (size_t i = 0; i < list.entries.size(); ++i) {
        const auto& e = list.entries[i];
        entry_of.emplace(StageHash(e.pgm_hash, e.perm_idx), i);
    }
    std::vector<ListKey> out;
    for (const auto& key : list.keys) { // graphics keys only: the reader counts compute keys apart (Arico Engine's compute pipelines are
                                        // not keyed this way) and refuses damaged ones
        if (key.motion_vectors != 0) {
            ++left["motion vectors (Arico Engine has no such attachment)"];
            continue;
        }
        bool other_stage = false;
        for (u64 s = 0; s < key.stage_hashes.size(); ++s) {
            if (s != Sw::Vertex && s != Sw::Fragment && key.stage_hashes[s] != 0) {
                other_stage = true;
            }
        }
        if (other_stage || key.patch_control_points != 0) {
            ++left["tessellation or geometry stage"];
            continue;
        }
        ListKey k;
        const auto stage = [&](u64 s, u64& program, s64& entry) {
            const u64 h = key.stage_hashes[s];
            if (h == 0) {
                return true;
            }
            const auto it = entry_of.find(h);
            if (it == entry_of.end()) {
                return false;
            }
            program = list.entries[it->second].pgm_hash;
            entry = static_cast<s64>(it->second);
            return true;
        };
        if (!stage(Sw::Vertex, k.vs, k.vs_entry) || !stage(Sw::Fragment, k.ps, k.ps_entry) || k.vs == 0) {
            ++left["a stage no entry of the list names"];
            continue;
        }
        // Every member fits its width (the reader checked each against the normal key's member), so these casts keep every value.
        k.z_format = static_cast<u32>(key.z_format);
        k.stencil_format = static_cast<u32>(key.stencil_format);
        k.depth_clamp = static_cast<u32>(key.depth_clamp_enable);
        k.depth_clip = static_cast<u32>(key.depth_clip_enable);
        k.clip_minus_w = key.clip_space == ListFile::ClipSpaceMinusWToW ? 1u : 0u;
        k.provoking_last = key.provoking_vtx_last == ListFile::ProvokingLast ? 1u : 0u;
        k.prim_type = static_cast<u32>(key.prim_type);
        k.polygon_mode = static_cast<u32>(key.polygon_mode);
        k.rop3 = static_cast<u32>(key.logic_op);
        k.depth_samples = static_cast<u32>(key.depth_samples);
        k.num_samples = static_cast<u32>(key.num_samples);
        k.cb_shader_mask = static_cast<u32>(key.cb_shader_mask);
        k.mrt_mask = static_cast<u32>(key.mrt_mask);
        k.num_color_attachments = static_cast<u32>(key.num_color_attachments);
        for (u32 cb = 0; cb < 8; ++cb) {
            const auto& c = key.color_buffers[cb];
            auto& o = k.color[cb];
            o.data_format = static_cast<u32>(c.data_format);
            o.num_format = static_cast<u32>(c.num_format);
            o.num_conversion = static_cast<u32>(c.num_conversion);
            o.export_format = static_cast<u32>(c.export_format);
            for (u32 i = 0; i < 4; ++i) {
                o.swizzle[i] = static_cast<u8>(c.swizzle[i]);
            }
            o.blend = key.blend[cb].Word();
            o.write_mask = static_cast<u32>(key.write_masks[cb]);
            o.samples = static_cast<u32>(key.color_samples[cb]);
        }
        out.push_back(k);
    }
    return out;
}

} // namespace Core::Vkb::PipelineWarm
