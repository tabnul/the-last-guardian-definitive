// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Arico Engine's pipeline warm-up from the shipped shader list (owner decision 2026-11-26: "it has to do the same as the normal
// renderer"; way A: the Classic Engine's pipeline keys in shader-list/shaders.tlgsl are converted, no list of our own).
//
// Step 1 (this file): the check. Each pipeline key of the list is converted into Arico Engine's key (and the depth format its
// pipeline is made for); each pipeline Arico Engine makes while playing is looked up among them and counted as a hit or a miss.
// For a miss the closest converted key with the same two stages names the members that differ. Nothing is built from the list yet.
//
// Per member of Arico Engine's key (native_vkb_pipeline.h), from the normal key (video_core/renderer_vulkan/vk_graphics_pipeline.h):
// - copied: color targets (formats, export format, swizzle), write masks, samples, mrt mask, attachment count, depth clamp and clip,
//   primitive type (same numbers), depth and stencil format;
// - converted: stage hashes (the normal key holds StageHash(program hash, permutation): the list's entries give the program),
//   blend (enabled targets only; the normal key's alpha factors are the colour factors unless separate_alpha_blend; the factors and ops
//   through Core::Vk::Convert as the normal pipeline does), logic op (on when rop3 is not Copy), polygon mode, clip space (-w..w),
//   provoking vertex, alpha_not_exported (cb_shader_mask without A), blend_self_scale (Arico Engine's own rule, native_vkb_graphics.cpp);
// - zero: vertex_buffer_formats (Arico Engine needs dynamic vertex input), patch_control_points (no tessellation);
// - depth format: Core::Vk::Convert::DepthFormat of the depth and stencil format; without D32S8 the stencil format is Invalid
//   (our depth image has no stencil, as in Compile);
// - left out (counted): keys with motion vectors, tessellation or geometry stages, stages the list's entries do not name.

#include <array>
#include <chrono>
#include <map>
#include <shared_mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json_fwd.hpp>

#include "base/types.h"

typedef struct VkPipelineCache_T* VkPipelineCache;

namespace Core::Vkb::ListFile {
struct List;
}
namespace VkbVulkan::Vkb {
struct GraphicsPipelineKey;
}
namespace Core::Program {
struct RuntimeInfo;
struct Bindings;
}

namespace Core::Vkb::PipelineWarm {

/// One graphics pipeline key of the Classic Engine's list in plain numbers (read by native_vkb_pipeline_list.cpp, which alone sees the
/// Classic Engine's structs)
struct ListKey {
    u64 vs = 0, ps = 0; ///< program hashes of the vertex and pixel stage (0: none)
    s64 vs_entry = -1, ps_entry = -1; ///< the list entries of those stages (-1: none)
    u32 z_format = 0, stencil_format = 0, depth_clamp = 0, depth_clip = 0, clip_minus_w = 0, provoking_last = 0;
    u32 prim_type = 0, polygon_mode = 0, rop3 = 0, depth_samples = 0, num_samples = 0, cb_shader_mask = 0, mrt_mask = 0, num_color_attachments = 0;
    struct Color {
        u32 data_format = 0, num_format = 0, num_conversion = 0, export_format = 0;
        std::array<u8, 4> swizzle{};
        u32 blend = 0; ///< BlendControl as its register word
        u32 write_mask = 0, samples = 0;
    };
    std::array<Color, 8> color{};
};

/// The list's graphics keys; `left` counts the keys left out, by reason
std::vector<ListKey> ReadListKeys(const ListFile::List& list, std::map<std::string, u64>& left);

/// The stage pairs of the list's graphics keys (the converted normal keys and the list's own keys, as NoteList reads them): each pair of list
/// entries (vertex, pixel; -1: no pixel stage) once, sorted, each naming entries of `list`. The shader list build makes their record-mode stages
/// (native_vkb_shader_recipe.cpp). `left`: the keys that give no pair, by reason.
std::vector<std::pair<s64, s64>> ListPairs(const ListFile::List& list, std::map<std::string, u64>& left);

/// Converts the list's keys (the shader pre-build calls it once it has read the list)
void NoteList(const ListFile::List& list);

/// The inputs one stage of a pipeline was translated from (the store's inputs; null: no such stage)
struct StageInputs {
    const Core::Program::RuntimeInfo* runtime = nullptr;
    const Core::Program::Bindings* start = nullptr;
    u64 code = 0; ///< CodeHash of the stage's SPIR-V. The inputs alone do not name it: one program with the same state and bindings is translated again for other
                  ///< kinds of resources (the copy-depth pixel shader 4d34320c reads a float or an integer texture). Check does not use it
};
/// The hash StageInputs::code holds
[[nodiscard]] u64 CodeHash(std::span<const u32> spv);

/// A pipeline Arico Engine is about to make: counted as a hit or a miss (Compile, native_vkb_graphics.cpp). A miss whose stages are both
/// list entries is logged once as a key of the list's other kind (ListFile::KindOther), so players' logs alone add it:
///   Pipeline key (not in list): v_0x<hash>.vkey <base64 of the zlib-packed key>
/// The key holds the pipeline state field by field and each stage as its list entry (program hash and permutation), no game code; it is
/// logged only when it reads back into the same key. The next list (port/tools/shader-list/add_from_logs.py) carries it, and the warm-up
/// builds it like the converted keys.
void Check(const VkbVulkan::Vkb::GraphicsPipelineKey& key, u32 depth_format, const StageInputs& vs, const StageInputs& ps);

/// The warm-up's own pipeline for a pipeline Arico Engine is about to make (Compile), or 0: the same key and depth format, made from the
/// same stored stages (each stage's inputs and shader code equal), `record`: the record-mode twin. The store owns the returned VkPipeline handle (every variant of
/// one pipeline gets the same handle; never destroyed). 0: the game makes it and hands it in with Give, and the warm-up skips it. A driver without a working pipeline cache (AMD on Windows returns
/// an empty one) makes every pipeline twice without this.
[[nodiscard]] u64 Take(const VkbVulkan::Vkb::GraphicsPipelineKey& key, u32 depth_format, bool record, const StageInputs& vs, const StageInputs& ps);
/// The pipeline the game made itself after Take gave 0: true when the store took it (it then owns the handle: GraphicsPipeline::MarkShared)
[[nodiscard]] bool Give(const VkbVulkan::Vkb::GraphicsPipelineKey& key, u32 depth_format, bool record, const StageInputs& vs, const StageInputs& ps, u64 pipeline);

/// Step 2, the warm-up: once the shader pre-build is done (or found its build from before), a background thread makes each converted
/// pipeline once from the stored stages, through the shared pipeline cache below, and drops it again: the driver keeps the compiled
/// pipeline, so the game's own make of the same pipeline is a cache hit. "Building shaders NN%" shows its progress. TLG_VKB_PIPELINE_WARM=0: off.
/// It starts with the pipelines of all stored compute stages (Compute::Warm), which the game's dispatches then take.
/// After all plain pipelines it makes their record-mode twins (the pipelines the engine draws a pass's indexed draws with) from the list's
/// record-mode stages, with the record profile and the global set, and skips the twins the game refuses (Graphics::RecordEligibleStage).
void Start();
/// The warm-up is busy (from Start on, until its last pipeline)
[[nodiscard]] bool Running();
/// A stage load waits until the warm-up is done, at the latest until `until`; meanwhile the warm-up works on more threads. False: still busy
[[nodiscard]] bool WaitDone(std::chrono::steady_clock::time_point until);

/// The pipeline cache the warm-up and the game's pipelines share (made on first use; the device must be ready)
[[nodiscard]] VkPipelineCache Cache();
/// Held around each driver call that makes a pipeline in Cache(). Workaround for Intel's Windows driver, which can crash when the cache is read
/// for saving while another thread makes a pipeline in it (Vulkan allows that): there SaveCache waits for these, and they for its read.
/// Every other driver: an empty lock, nothing waits
[[nodiscard]] std::shared_lock<std::shared_mutex> MakingPipeline();
/// Writes the driver's pipeline cache to the user's cache folder (loaded again by Cache() at the next start). TLG_VKB_PIPELINE_CACHE_FILE=0: off
void SaveCache();
/// At a stage load: saves it again, in the background, when the game made pipelines itself since the last time (those the
/// shader list lacks)
void SaveCacheIfGrown();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::PipelineWarm
